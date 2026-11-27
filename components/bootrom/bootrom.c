// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Each command follows the bootrom's USB bootloader, nsboot in the bootrom's
// source (src/nsboot/nsboot_usb_client.c and nsboot_async_task.c in
// raspberrypi/pico-bootrom-rp2350): its checks, the order it makes them and
// the status each one fails with.

#include "bootrom.h"

#include <string.h>

#include "proto.h"

// The command packet, RP2350 datasheet 5.6.4.
#define PB_MAGIC 0x431FD10Bu
#define PKT_MAGIC 0u
#define PKT_TOKEN 4u
#define PKT_CMD_ID 8u
#define PKT_CMD_SIZE 9u
#define PKT_TRANSFER 12u
#define PKT_ARGS 16u

// The command status, RP2350 datasheet 5.6.5.2.
#define STATUS_TOKEN 0u
#define STATUS_CODE 4u
#define STATUS_CMD_ID 8u

#define PB_EXCLUSIVE_ACCESS 0x01u
#define PB_REBOOT 0x02u
#define PB_FLASH_ERASE 0x03u
#define PB_READ 0x84u
#define PB_WRITE 0x05u
#define PB_EXIT_XIP 0x06u
#define PB_ENTER_XIP 0x07u
#define PB_EXEC 0x08u
#define PB_VECTORIZE_FLASH 0x09u
#define PB_REBOOT2 0x0Au
#define PB_GET_INFO 0x8Bu
#define PB_OTP_READ 0x8Cu
#define PB_OTP_WRITE 0x0Du
#define PB_DIR_IN 0x80u

typedef enum pb_status {
    PB_OK = 0,
    PB_UNKNOWN_CMD = 1,
    PB_INVALID_CMD_LENGTH = 2,
    PB_INVALID_TRANSFER_LENGTH = 3,
    PB_INVALID_ADDRESS = 4,
    PB_BAD_ALIGNMENT = 5,
    PB_UNKNOWN_ERROR = 8,
    PB_INVALID_STATE = 9,
    PB_NOT_PERMITTED = 10,
    PB_INVALID_ARG = 11,
    PB_BUFFER_TOO_SMALL = 12,
    PB_PRECONDITION_NOT_MET = 13,
    PB_MODIFIED_DATA = 14,
    PB_INVALID_DATA = 15,
    PB_NOT_FOUND = 16,
    PB_UNSUPPORTED_MODIFICATION = 17,
} pb_status_t;

// GET_INFO types, RP2350 datasheet 5.6.4.11.
#define INFO_SYS 1u
#define INFO_PARTITION 2u
#define INFO_UF2_TARGET_PARTITION 3u
#define INFO_UF2_STATUS 4u
// GET_INFO's reply holds at most 256 bytes, the count word included.
#define INFO_MAX 256u

// The memory nsboot reads and writes directly. ROM ends where the bootrom's
// Secure gateway region starts.
#define ROM_END 0x7E00u
#define SRAM_BASE 0x20000000u
#define SRAM_END 0x20082000u
#define XIP_SRAM_BASE 0x13FFC000u
#define XIP_SRAM_SHIFT 14u
#define FLASH_BASE 0x10000000u
#define FLASH_WINDOW (32u * 1024u * 1024u)
#define FLASH_PAGE 256u
#define FLASH_SECTOR 4096u
// flash_op() erases a 64 KB block at a time where it can, so a FLASH_ERASE
// is split there and stops between blocks when the client has gone.
#define FLASH_BLOCK 0x10000u

// The bootrom occupies 0x0 to 0x7FFF.
#define BOOTROM_END 0x8000u

// flash_op() flags, RP2350 datasheet 5.4.8.9.
#define CFLASH_BOOTLOADER (3u << 8)
#define CFLASH_ERASE (0u << 16)
#define CFLASH_PROGRAM (1u << 16)
#define CFLASH_READ (2u << 16)

// otp_access() flags, RP2350 datasheet 5.4.8.21.
#define OTP_IS_WRITE (1u << 16)
#define OTP_IS_ECC (1u << 17)

// reboot() flags, RP2350 datasheet 5.4.8.24.
#define REBOOT_TYPE_MASK 0xFu
#define REBOOT_TYPE_PC_SP 0xDu
#define REBOOT_TO_RISCV 0x20u
#define REBOOT_NO_RETURN_ON_SUCCESS 0x100u

// bootrom_state_reset() flags, RP2350 datasheet 5.4.8.1.
#define STATE_RESET_CURRENT_CORE 0x1u
#define STATE_RESET_GLOBAL_STATE 0x4u

#define BOOTROM_ERROR_NOT_FOUND (-17)

// The work area load_partition_table() and get_uf2_target_partition()
// require, RP2350 datasheet 5.4.8.20. get_uf2_target_partition()'s
// partition goes at the start of the buffer and its work area after it.
#define PT_WORKAREA 3064u
#define UF2_PARTITION_WORDS 2u
#define UF2_WORKAREA_OFFSET 256u

// The buffer holds a whole transfer, and the partition and work area of
// get_uf2_target_partition().
#define BUF_MIN AF_MAX_TRANSFER
_Static_assert(UF2_WORKAREA_OFFSET + PT_WORKAREA <= BUF_MIN,
               "get_uf2_target_partition() doesn't fit the buffer");

// Armv8-M ARM D1.2.
#define CM_VTOR_S 0xE000ED08u
#define CM_DHCSR 0xE000EDF0u
#define DHCSR_KEY 0xA05F0000u
#define DHCSR_C_DEBUGEN (1u << 0)
#define DHCSR_C_HALT (1u << 1)
#define DHCSR_S_HALT (1u << 17)
#define DHCSR_S_RESET_ST (1u << 25)

// The watchdog's CTRL through its clear alias, RP2350 datasheet 2.1.3 and
// 12.9.
#define WATCHDOG_CTRL_CLEAR (0x400D8000u + 0x3000u)
#define WATCHDOG_PAUSE_ALL (7u << 24)

#define CHUNK_WORDS 64u

static const char fn_codes[AF_FN_COUNT][2] = {
    [AF_FN_STATE_RESET] = {'S', 'R'}, [AF_FN_CONNECT] = {'I', 'F'},
    [AF_FN_EXIT_XIP] = {'E', 'X'},    [AF_FN_FLASH_OP] = {'F', 'O'},
    [AF_FN_OTP_ACCESS] = {'O', 'A'},  [AF_FN_SYS_INFO] = {'G', 'S'},
    [AF_FN_REBOOT] = {'R', 'B'},      [AF_FN_LOAD_PT] = {'L', 'P'},
    [AF_FN_PT_INFO] = {'G', 'P'},     [AF_FN_UF2_TARGET] = {'G', 'U'},
};

// Each command and its bCmdSize, nsboot's picoboot_cmd_mapping.
static const struct {
    uint8_t id;
    uint8_t size;
} commands[] = {
    {PB_EXCLUSIVE_ACCESS, 1}, {PB_REBOOT, 12},         {PB_FLASH_ERASE, 8},
    {PB_READ, 8},             {PB_WRITE, 8},           {PB_EXIT_XIP, 0},
    {PB_ENTER_XIP, 0},        {PB_EXEC, 4},            {PB_VECTORIZE_FLASH, 4},
    {PB_REBOOT2, 16},         {PB_GET_INFO, 16},       {PB_OTP_READ, 5},
    {PB_OTP_WRITE, 5},
};

// A bootrom return code as a status, nsboot's bootrom_error_to_picoboot_error.
static pb_status_t status_of(int32_t ret) {
    switch (ret) {
    case 0:
        return PB_OK;
    case -4:
        return PB_NOT_PERMITTED;
    case -5:
        return PB_INVALID_ARG;
    case -10:
        return PB_INVALID_ADDRESS;
    case -11:
        return PB_BAD_ALIGNMENT;
    case -12:
    case -19:
        return PB_INVALID_STATE;
    case -13:
        return PB_BUFFER_TOO_SMALL;
    case -14:
        return PB_PRECONDITION_NOT_MET;
    case -15:
        return PB_MODIFIED_DATA;
    case -16:
        return PB_INVALID_DATA;
    case -17:
        return PB_NOT_FOUND;
    case -18:
        return PB_UNSUPPORTED_MODIFICATION;
    default:
        return PB_UNKNOWN_ERROR;
    }
}

// ---------------------------------------------------------------------------
// Target memory
// ---------------------------------------------------------------------------

static void unpack(uint8_t *bytes, uint32_t word) {
    for (unsigned i = 0; i < 4; i++) {
        bytes[i] = (uint8_t)(word >> (8 * i));
    }
}

static uint32_t pack(const uint8_t *bytes, size_t avail) {
    uint32_t w = 0;
    for (unsigned i = 0; i < 4 && i < avail; i++) {
        w |= (uint32_t)bytes[i] << (8 * i);
    }
    return w;
}

static swd_err_t mem_read(af_bootrom_t *b, uint32_t addr, uint8_t *out,
                          size_t len) {
    uint32_t words[CHUNK_WORDS];
    uint32_t a = addr & ~3u;
    size_t skip = addr & 3u;
    while (len) {
        size_t n = (skip + len + 3u) / 4u;
        n = n < CHUNK_WORDS ? n : CHUNK_WORDS;
        swd_err_t err = swd_mem_read_block(&b->core, a, words, n);
        if (err != SWD_OK) {
            return err;
        }
        uint8_t bytes[CHUNK_WORDS * 4u];
        for (size_t i = 0; i < n; i++) {
            unpack(bytes + 4u * i, words[i]);
        }
        size_t take = n * 4u - skip;
        take = take < len ? take : len;
        memcpy(out, bytes + skip, take);
        out += take;
        len -= take;
        a += (uint32_t)(n * 4u);
        skip = 0;
    }
    return SWD_OK;
}

// Writes len bytes to word-aligned addr, then zeros to padded bytes.
static swd_err_t mem_load(af_bootrom_t *b, uint32_t addr, const uint8_t *data,
                          size_t len, size_t padded) {
    uint32_t words[CHUNK_WORDS];
    for (size_t done = 0; done < padded;) {
        size_t n = (padded - done) / 4u;
        n = n < CHUNK_WORDS ? n : CHUNK_WORDS;
        for (size_t i = 0; i < n; i++) {
            size_t at = done + 4u * i;
            words[i] = at < len ? pack(data + at, len - at) : 0;
        }
        swd_err_t err =
            swd_mem_write_block(&b->core, addr + (uint32_t)done, words, n);
        if (err != SWD_OK) {
            return err;
        }
        done += 4u * n;
    }
    return SWD_OK;
}

// Writes len bytes at any alignment.
static swd_err_t mem_write(af_bootrom_t *b, uint32_t addr,
                           const uint8_t *data, size_t len) {
    swd_err_t err = SWD_OK;
    while (err == SWD_OK && len && (addr & 3u)) {
        err = swd_mem_write8(&b->core, addr++, *data++);
        len--;
    }
    size_t whole = len & ~(size_t)3u;
    if (err == SWD_OK && whole) {
        err = mem_load(b, addr, data, whole, whole);
    }
    addr += (uint32_t)whole;
    data += whole;
    len -= whole;
    while (err == SWD_OK && len) {
        err = swd_mem_write8(&b->core, addr++, *data++);
        len--;
    }
    return err;
}

static bool is_ram(uint32_t addr) {
    return (addr >= SRAM_BASE && addr < SRAM_END) ||
           addr >> XIP_SRAM_SHIFT == XIP_SRAM_BASE >> XIP_SRAM_SHIFT;
}

static bool is_flash(uint32_t addr) {
    return addr >= FLASH_BASE && addr <= FLASH_BASE + FLASH_WINDOW;
}

static bool in_ram(uint32_t addr, uint32_t len) {
    return is_ram(addr) && is_ram(addr + len - 1u);
}

static bool in_rom(uint32_t addr, uint32_t len) {
    return addr <= ROM_END && addr + len <= ROM_END;
}

static bool in_flash(uint32_t addr, uint32_t len) {
    return is_flash(addr) && is_flash(addr + len);
}

// The work area runs to the end of SRAM, so only its start is checked.
_Static_assert(AF_BOOTROM_WORK + AF_BOOTROM_WORK_SIZE == SRAM_END,
               "the work area isn't at the end of SRAM");

static bool in_work_area(uint32_t addr, uint32_t len) {
    return (uint64_t)addr + len > AF_BOOTROM_WORK;
}

// ---------------------------------------------------------------------------
// Bootrom calls
// ---------------------------------------------------------------------------

static void disconnect(af_bootrom_t *b) {
    b->connected = false;
    b->halted = false;
}

// Calls a bootrom function. Returns false when SWD failed, after which the
// connection is set up again.
static bool call(af_bootrom_t *b, af_rom_fn_t fn, const uint32_t *args,
                 unsigned nargs, int32_t *ret) {
    uint32_t r0 = 0;
    if (swd_rp2350_bootrom_call(&b->rom, b->fn[fn], args, nargs, &r0) !=
        SWD_OK) {
        disconnect(b);
        return false;
    }
    *ret = (int32_t)r0;
    return true;
}

static bool load_pt(af_bootrom_t *b) {
    const uint32_t args[3] = {b->buf, BUF_MIN, 1};
    int32_t ret;
    if (!call(b, AF_FN_LOAD_PT, args, 3, &ret)) {
        return false;
    }
    b->pt_stale = false;
    return true;
}

// Halts core 0 and sets it up for bootrom calls, unless Airfrog has it halted
// already and it hasn't reset since.
static bool setup(af_bootrom_t *b) {
    if (b->halted) {
        uint32_t dhcsr;
        if (swd_mem_read32(&b->core, CM_DHCSR, &dhcsr) != SWD_OK) {
            disconnect(b);
            return false;
        }
        if ((dhcsr & DHCSR_S_HALT) && !(dhcsr & DHCSR_S_RESET_ST)) {
            return true;
        }
        b->halted = false;
    }
    uint32_t buf_size;
    swd_err_t err = swd_rp2350_bootrom_init(&b->rom, &b->core,
                                            AF_BOOTROM_WORK,
                                            AF_BOOTROM_WORK_SIZE);
    for (unsigned i = 0; err == SWD_OK && i < AF_FN_COUNT; i++) {
        err = swd_rp2350_bootrom_lookup(&b->rom, fn_codes[i][0],
                                        fn_codes[i][1], &b->fn[i]);
    }
    if (err != SWD_OK) {
        disconnect(b);
        return false;
    }
    b->buf = swd_rp2350_bootrom_buffer(&b->rom, &buf_size);
    const uint32_t reset_flags =
        STATE_RESET_CURRENT_CORE | STATE_RESET_GLOBAL_STATE;
    int32_t ret;
    // swdhost leaves a 5,888-byte buffer in the 8 KB work area, more than
    // BUF_MIN. The partition table is reloaded because the bootrom read it
    // while BOOTSEL held the flash's chip select low. A bad table is reported
    // by GET_INFO.
    if (!call(b, AF_FN_STATE_RESET, &reset_flags, 1, &ret) ||
        !call(b, AF_FN_CONNECT, NULL, 0, &ret) ||
        !call(b, AF_FN_EXIT_XIP, NULL, 0, &ret) || !load_pt(b)) {
        disconnect(b);
        return false;
    }
    b->halted = true;
    return true;
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------

typedef struct cmd {
    const uint8_t *args;
    uint32_t transfer;
    const uint8_t *out;
    uint8_t *in;
    pb_status_t status;
} cmd_t;

static af_relay_t flash_op(af_bootrom_t *b, cmd_t *c, uint32_t op,
                           uint32_t addr, uint32_t len) {
    const uint32_t args[4] = {op | CFLASH_BOOTLOADER, addr, len, b->buf};
    int32_t ret;
    if (!call(b, AF_FN_FLASH_OP, args, 4, &ret)) {
        return AF_RELAY_FAILED;
    }
    c->status = status_of(ret);
    return AF_RELAY_OK;
}

static af_relay_t flash_erase(af_bootrom_t *b, cmd_t *c,
                              af_cancelled_t cancelled, void *ctx) {
    uint32_t addr = af_get32(c->args);
    uint32_t len = af_get32(c->args + 4);
    if ((addr | len) & (FLASH_SECTOR - 1u)) {
        c->status = PB_BAD_ALIGNMENT;
        return AF_RELAY_OK;
    }
    if (!in_flash(addr, len)) {
        c->status = PB_INVALID_ADDRESS;
        return AF_RELAY_OK;
    }
    uint32_t end = addr + len;
    while (addr < end && c->status == PB_OK) {
        if (cancelled(ctx)) {
            return AF_RELAY_CANCELLED;
        }
        uint32_t n = FLASH_BLOCK - (addr & (FLASH_BLOCK - 1u));
        n = n < end - addr ? n : end - addr;
        b->pt_stale = true;
        if (flash_op(b, c, CFLASH_ERASE, addr, n) != AF_RELAY_OK) {
            return AF_RELAY_FAILED;
        }
        addr += n;
    }
    return AF_RELAY_OK;
}

static af_relay_t mem_result(af_bootrom_t *b, swd_err_t err) {
    if (err != SWD_OK) {
        disconnect(b);
        return AF_RELAY_FAILED;
    }
    return AF_RELAY_OK;
}

static af_relay_t cmd_read(af_bootrom_t *b, cmd_t *c) {
    uint32_t addr = af_get32(c->args);
    uint32_t len = c->transfer;
    if (in_ram(addr, len) || in_rom(addr, len)) {
        return mem_result(b, mem_read(b, addr, c->in, len));
    }
    if (!in_flash(addr, len)) {
        c->status = PB_INVALID_ADDRESS;
        return AF_RELAY_OK;
    }
    if (addr & (FLASH_PAGE - 1u)) {
        c->status = PB_BAD_ALIGNMENT;
        return AF_RELAY_OK;
    }
    af_relay_t r = flash_op(b, c, CFLASH_READ, addr, len);
    if (r != AF_RELAY_OK || c->status != PB_OK) {
        return r;
    }
    return mem_result(b, mem_read(b, b->buf, c->in, len));
}

static af_relay_t cmd_write(af_bootrom_t *b, cmd_t *c) {
    uint32_t addr = af_get32(c->args);
    uint32_t len = c->transfer;
    if (in_ram(addr, len)) {
        if (in_work_area(addr, len)) {
            c->status = PB_INVALID_ADDRESS;
            return AF_RELAY_OK;
        }
        return mem_result(b, mem_write(b, addr, c->out, len));
    }
    if (!in_flash(addr, len)) {
        c->status = PB_INVALID_ADDRESS;
        return AF_RELAY_OK;
    }
    if (addr & (FLASH_PAGE - 1u)) {
        c->status = PB_BAD_ALIGNMENT;
        return AF_RELAY_OK;
    }
    // The last page is zero-filled, RP2350 datasheet 5.6.4.5.
    uint32_t padded = (len + FLASH_PAGE - 1u) & ~(FLASH_PAGE - 1u);
    if (mem_load(b, b->buf, c->out, len, padded) != SWD_OK) {
        disconnect(b);
        return AF_RELAY_FAILED;
    }
    b->pt_stale = true;
    return flash_op(b, c, CFLASH_PROGRAM, addr, padded);
}

static af_relay_t reboot2(af_bootrom_t *b, cmd_t *c, bool *rebooting) {
    uint32_t args[4];
    for (unsigned i = 0; i < 4; i++) {
        args[i] = af_get32(c->args + 4u * i);
    }
    args[0] &= ~REBOOT_NO_RETURN_ON_SUCCESS;
    // The bootloader's Non-secure reboot fails PC_SP, and Airfrog can't serve
    // a RISC-V bootrom.
    if ((args[0] & REBOOT_TYPE_MASK) == REBOOT_TYPE_PC_SP ||
        (args[0] & REBOOT_TO_RISCV)) {
        c->status = PB_NOT_PERMITTED;
        return AF_RELAY_OK;
    }
    // The watchdog's debug pause bits stop the countdown once reboot() has
    // returned to the breakpoint. A delay of 0 could reset the chip before
    // then, so the shortest delay is 1 ms.
    if (args[1] == 0) {
        args[1] = 1;
    }
    int32_t ret;
    if (!setup(b) || !call(b, AF_FN_REBOOT, args, 4, &ret)) {
        return AF_RELAY_FAILED;
    }
    if (ret != 0) {
        c->status = PB_NOT_PERMITTED;
        return AF_RELAY_OK;
    }
    // Debug off before the reset. C_DEBUGEN and C_MASKINTS survive it, and
    // with them set the next USB bootloader doesn't start USB.
    // C_MASKINTS may change only while core 0 is halted, so it is cleared
    // first.
    swd_mem_write32(&b->core, CM_DHCSR,
                    DHCSR_KEY | DHCSR_C_DEBUGEN | DHCSR_C_HALT);
    swd_mem_write32(&b->core, CM_DHCSR, DHCSR_KEY);
    // The pause bits stop the watchdog while core 0 is halted and while SWD
    // accesses the bus. The write fails if the reset has come already.
    swd_mem_write32(&b->core, WATCHDOG_CTRL_CLEAR, WATCHDOG_PAUSE_ALL);
    disconnect(b);
    *rebooting = true;
    return AF_RELAY_OK;
}

static af_relay_t get_info(af_bootrom_t *b, cmd_t *c) {
    uint8_t type = c->args[0];
    uint32_t param = af_get32(c->args + 4);
    // Words after the count word.
    uint32_t count = c->transfer / 4u - 1u;
    uint32_t head[2] = {0};
    unsigned head_words = 1;
    // Words of the bootrom's answer, from the buffer.
    uint32_t got = 0;
    int32_t ret = 0;

    if (b->pt_stale &&
        (type == INFO_PARTITION || type == INFO_UF2_TARGET_PARTITION) &&
        !load_pt(b)) {
        return AF_RELAY_FAILED;
    }
    switch (type) {
    case INFO_SYS:
    case INFO_PARTITION: {
        af_rom_fn_t fn = type == INFO_SYS ? AF_FN_SYS_INFO : AF_FN_PT_INFO;
        const uint32_t args[3] = {b->buf, count, param};
        if (!call(b, fn, args, 3, &ret)) {
            return AF_RELAY_FAILED;
        }
        head[0] = (uint32_t)ret;
        got = ret < 0 ? 0 : (uint32_t)ret;
        got = got < count ? got : count;
        break;
    }
    case INFO_UF2_TARGET_PARTITION: {
        const uint32_t args[4] = {b->buf + UF2_WORKAREA_OFFSET, PT_WORKAREA,
                                  param, b->buf};
        if (!call(b, AF_FN_UF2_TARGET, args, 4, &ret)) {
            return AF_RELAY_FAILED;
        }
        if (ret < 0 && ret != BOOTROM_ERROR_NOT_FOUND) {
            break;
        }
        // The partition number, or all ones for NOT_FOUND, then the
        // partition.
        head[0] = 1u + UF2_PARTITION_WORDS;
        head[1] = ret < 0 ? 0xFFFFFFFFu : (uint32_t)ret;
        head_words = 2;
        got = ret < 0 ? 0 : UF2_PARTITION_WORDS;
        ret = 0;
        break;
    }
    case INFO_UF2_STATUS:
        // The status of downloads through the USB drive, which stopped when
        // Airfrog halted the bootloader. The count word and four zero words.
        head[0] = 4;
        break;
    default:
        c->status = PB_INVALID_ARG;
        return AF_RELAY_OK;
    }
    if (ret < 0) {
        c->status = status_of(ret);
        return AF_RELAY_OK;
    }
    uint8_t info[INFO_MAX] = {0};
    for (unsigned i = 0; i < head_words; i++) {
        unpack(info + 4u * i, head[i]);
    }
    if (got &&
        mem_read(b, b->buf, info + 4u * head_words, 4u * got) != SWD_OK) {
        disconnect(b);
        return AF_RELAY_FAILED;
    }
    memcpy(c->in, info, c->transfer);
    return AF_RELAY_OK;
}

static af_relay_t otp(af_bootrom_t *b, cmd_t *c, bool is_write) {
    uint32_t flags = af_get16(c->args) | (c->args[4] ? OTP_IS_ECC : 0) |
                     (is_write ? OTP_IS_WRITE : 0);
    if (is_write && mem_load(b, b->buf, c->out, c->transfer,
                          (c->transfer + 3u) & ~3u) != SWD_OK) {
        disconnect(b);
        return AF_RELAY_FAILED;
    }
    const uint32_t args[3] = {b->buf, c->transfer, flags};
    int32_t ret;
    if (!call(b, AF_FN_OTP_ACCESS, args, 3, &ret)) {
        return AF_RELAY_FAILED;
    }
    c->status = status_of(ret);
    if (is_write || c->status != PB_OK) {
        return AF_RELAY_OK;
    }
    return mem_result(b, mem_read(b, b->buf, c->in, c->transfer));
}

// Whether dTransferLength suits the command, as nsboot checks it.
static bool transfer_ok(uint8_t id, const uint8_t *args, uint32_t transfer) {
    switch (id) {
    case PB_READ:
    case PB_WRITE:
        return transfer == af_get32(args + 4);
    case PB_GET_INFO:
        // The datasheet requires a multiple of 4 and the count word.
        return transfer >= 4u && transfer <= INFO_MAX && transfer % 4u == 0;
    case PB_OTP_READ:
    case PB_OTP_WRITE:
        return transfer == (uint32_t)af_get16(args + 2) * (args[4] ? 2u : 4u);
    case PB_REBOOT2:
        // nsboot runs REBOOT2 whatever its transfer length.
        return true;
    default:
        return transfer == 0;
    }
}

static af_relay_t run(af_bootrom_t *b, uint8_t id, cmd_t *c,
                      af_cancelled_t cancelled, void *ctx, bool *rebooting) {
    switch (id) {
    case PB_EXCLUSIVE_ACCESS:
    case PB_EXIT_XIP:
    case PB_ENTER_XIP:
        // EXCLUSIVE_ACCESS is against the USB drive, which stopped when
        // Airfrog halted the bootloader. EXIT_XIP and ENTER_XIP are no-ops
        // on the RP2350, RP2350 datasheet 5.6.4.6.
        return AF_RELAY_OK;
    case PB_REBOOT:
    case PB_EXEC:
    case PB_VECTORIZE_FLASH:
        c->status = PB_UNKNOWN_CMD;
        return AF_RELAY_OK;
    case PB_REBOOT2:
        return reboot2(b, c, rebooting);
    default:
        break;
    }
    if (!setup(b)) {
        return AF_RELAY_FAILED;
    }
    switch (id) {
    case PB_FLASH_ERASE:
        return flash_erase(b, c, cancelled, ctx);
    case PB_READ:
        return cmd_read(b, c);
    case PB_WRITE:
        return cmd_write(b, c);
    case PB_GET_INFO:
        return get_info(b, c);
    case PB_OTP_READ:
        return otp(b, c, false);
    default:
        return otp(b, c, true);
    }
}

af_relay_t af_bootrom_command(af_bootrom_t *b, const uint8_t *req,
                              uint8_t *reply, size_t *reply_len,
                              af_cancelled_t cancelled, void *ctx,
                              bool *rebooting) {
    uint8_t id = req[PKT_CMD_ID];
    cmd_t c = {
        .args = req + PKT_ARGS,
        .transfer = af_get32(req + PKT_TRANSFER),
        .out = req + AF_PICOBOOT_PACKET_LEN,
        .in = reply + AF_PICOBOOT_STATUS_LEN,
        .status = PB_UNKNOWN_CMD,
    };
    *rebooting = false;

    int known = -1;
    for (unsigned i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
        if (commands[i].id == id) {
            known = (int)i;
        }
    }
    if (af_get32(req + PKT_MAGIC) == PB_MAGIC && known >= 0) {
        if (req[PKT_CMD_SIZE] != commands[known].size) {
            c.status = PB_INVALID_CMD_LENGTH;
        } else if (!transfer_ok(id, c.args, c.transfer)) {
            c.status = PB_INVALID_TRANSFER_LENGTH;
        } else {
            c.status = PB_OK;
            af_relay_t r = run(b, id, &c, cancelled, ctx, rebooting);
            if (r != AF_RELAY_OK) {
                return r;
            }
        }
    }

    memset(reply, 0, AF_PICOBOOT_STATUS_LEN);
    memcpy(reply + STATUS_TOKEN, req + PKT_TOKEN, 4);
    af_put32(reply + STATUS_CODE, c.status);
    reply[STATUS_CMD_ID] = id;
    *reply_len = AF_PICOBOOT_STATUS_LEN;
    if (c.status == PB_OK && (id & PB_DIR_IN)) {
        *reply_len += c.transfer;
    }
    return AF_RELAY_OK;
}

// ---------------------------------------------------------------------------
// Detection
// ---------------------------------------------------------------------------

void af_bootrom_release(af_bootrom_t *b) {
    disconnect(b);
}

af_core0_t af_bootrom_probe(af_bootrom_t *b, const swd_port_t *port) {
    if (!b->connected) {
        bool device_en = false;
        bool sdevice_en = false;
        b->halted = false;
        swd_err_t err = swd_connect(&b->swd, port, NULL);
        if (err == SWD_OK) {
            err = swd_power_up(&b->swd);
        }
        if (err == SWD_OK) {
            err = swd_ap_init(&b->core, &b->swd, SWD_RP2350_CORE0_AP);
        }
        if (err == SWD_OK) {
            err = swd_ap_enabled(&b->core, &device_en, &sdevice_en);
        }
        if (err != SWD_OK) {
            return AF_CORE0_NONE;
        }
        if (!device_en || !sdevice_en) {
            return AF_CORE0_LOCKED;
        }
        b->connected = true;
    }
    uint32_t dhcsr;
    if (swd_mem_read32(&b->core, CM_DHCSR, &dhcsr) != SWD_OK) {
        disconnect(b);
        return AF_CORE0_NONE;
    }
    if (dhcsr & DHCSR_S_RESET_ST) {
        disconnect(b);
        return AF_CORE0_RESET;
    }
    if (b->halted) {
        if (dhcsr & DHCSR_S_HALT) {
            return AF_CORE0_BOOTROM;
        }
        b->halted = false;
    }
    uint32_t vtor = 0;
    if (swd_mem_read32(&b->core, CM_VTOR_S, &vtor) != SWD_OK) {
        disconnect(b);
        return AF_CORE0_NONE;
    }
    return vtor < BOOTROM_END ? AF_CORE0_BOOTROM : AF_CORE0_OTHER;
}
