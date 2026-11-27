// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Each command follows the RP2040 bootrom's USB bootloader
// (bootrom/usb_boot_device.c and async_task.c in raspberrypi/pico-bootrom):
// its checks, the order it makes them and the status each one fails with.

#include "rp2040.h"

#include <string.h>

#include "proto.h"

// The command packet, RP2040 datasheet 2.8.5.
#define PB_MAGIC 0x431FD10Bu
#define PKT_MAGIC 0u
#define PKT_TOKEN 4u
#define PKT_CMD_ID 8u
#define PKT_CMD_SIZE 9u
#define PKT_TRANSFER 12u
#define PKT_ARGS 16u

#define STATUS_TOKEN 0u
#define STATUS_CODE 4u
#define STATUS_CMD_ID 8u

// The bootloader looks a command up by its ID without the direction bit.
#define PB_ID_MASK 0x7Fu
#define PB_DIR_IN 0x80u
#define PB_EXCLUSIVE_ACCESS 0x01u
#define PB_REBOOT 0x02u
#define PB_FLASH_ERASE 0x03u
#define PB_READ 0x04u
#define PB_WRITE 0x05u
#define PB_EXIT_XIP 0x06u
#define PB_ENTER_XIP 0x07u
#define PB_EXEC 0x08u
#define PB_VECTORIZE_FLASH 0x09u
#define PB_COMMANDS 10u

typedef enum pb_status {
    PB_OK = 0,
    PB_UNKNOWN_CMD = 1,
    PB_INVALID_CMD_LENGTH = 2,
    PB_INVALID_TRANSFER_LENGTH = 3,
    PB_INVALID_ADDRESS = 4,
    PB_BAD_ALIGNMENT = 5,
} pb_status_t;

// Each command's bCmdSize, the bootloader's cmd_mapping.
static const uint8_t cmd_size[PB_COMMANDS] = {
    [PB_EXCLUSIVE_ACCESS] = 1, [PB_REBOOT] = 12,    [PB_FLASH_ERASE] = 8,
    [PB_READ] = 8,             [PB_WRITE] = 8,      [PB_EXIT_XIP] = 0,
    [PB_ENTER_XIP] = 0,        [PB_EXEC] = 4,       [PB_VECTORIZE_FLASH] = 4,
};

// The bootloader's is_address_ram(), is_address_rom() and is_address_flash().
// Its range checks test both ends, the end being the address after the last
// byte.
#define SRAM_BASE 0x20000000u
#define SRAM_END 0x20042000u
#define XIP_SRAM_BASE 0x15000000u
#define XIP_SRAM_END 0x15004000u
#define ROM_END 8192u
#define FLASH_BASE 0x10000000u
#define FLASH_PAGE 256u
#define FLASH_SECTOR 4096u
// flash_range_erase() erases a 64 KB block at a time where it can, so a
// FLASH_ERASE is split there and stops between blocks when the client has
// gone.
#define FLASH_BLOCK 0x10000u
#define FLASH_BLOCK_CMD 0xD8u
// The bootloader's flash reads send the low 24 bits of the offset.
#define FLASH_ADDR_MASK 0x00FFFFFFu

// VECTORIZE_FLASH's table, struct flash_funcs, is seven words.
#define FLASH_FUNCS_SIZE 28u

// Armv6-M ARM debug registers.
#define CM_DHCSR 0xE000EDF0u
#define DHCSR_KEY 0xA05F0000u
#define DHCSR_C_DEBUGEN (1u << 0)
#define DHCSR_C_HALT (1u << 1)
#define DHCSR_S_HALT (1u << 17)
#define DHCSR_S_RESET_ST (1u << 25)

// The watchdog and PSM through their set and clear aliases, RP2040 datasheet
// 2.1.2, 2.13 and 4.7, written as pico-sdk's watchdog_reboot() writes them.
#define ALIAS_SET 0x2000u
#define ALIAS_CLR 0x3000u
#define WATCHDOG_CTRL 0x40058000u
#define WATCHDOG_LOAD 0x40058004u
#define WATCHDOG_SCRATCH4 0x4005801Cu
#define WATCHDOG_TRIGGER (1u << 31)
#define WATCHDOG_ENABLE (1u << 30)
#define WATCHDOG_PAUSE_ALL (7u << 24)
#define WATCHDOG_LOAD_MAX 0x00FFFFFFu
// The watchdog counts down twice per microsecond, RP2040-E1.
#define WATCHDOG_TICKS_PER_MS 2000u
#define REBOOT_MAGIC 0xB007C0D3u
#define PSM_WDSEL 0x40010008u
// Every block but the ring and crystal oscillators.
#define PSM_WDSEL_RESET 0x0001FFFCu

#define CHUNK_WORDS 64u

static const char fn_codes[AF_RP2040_FN_COUNT][2] = {
    [AF_RP2040_FN_CONNECT] = {'I', 'F'}, [AF_RP2040_FN_EXIT_XIP] = {'E', 'X'},
    [AF_RP2040_FN_ERASE] = {'R', 'E'},   [AF_RP2040_FN_PROGRAM] = {'R', 'P'},
    [AF_RP2040_FN_FLUSH] = {'F', 'C'},   [AF_RP2040_FN_ENTER_XIP] = {'C', 'X'},
};

// ---------------------------------------------------------------------------
// Target memory
// ---------------------------------------------------------------------------
//
// Only word accesses are made, as the RP2040's MEM-AP support for smaller
// ones is unchecked.

static void unpack(uint8_t *bytes, uint32_t word) {
    for (unsigned i = 0; i < 4; i++) {
        bytes[i] = (uint8_t)(word >> (8 * i));
    }
}

// Bytes past avail are 0xFF.
static uint32_t pack(const uint8_t *bytes, size_t avail) {
    uint32_t w = 0xFFFFFFFFu;
    for (unsigned i = 0; i < 4 && i < avail; i++) {
        w &= ~(0xFFu << (8 * i));
        w |= (uint32_t)bytes[i] << (8 * i);
    }
    return w;
}

static swd_err_t mem_read(af_rp2040_t *b, uint32_t addr, uint8_t *out,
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

// Writes len bytes to word-aligned addr, then 0xFF to padded bytes.
static swd_err_t mem_load(af_rp2040_t *b, uint32_t addr, const uint8_t *data,
                          size_t len, size_t padded) {
    uint32_t words[CHUNK_WORDS];
    for (size_t done = 0; done < padded;) {
        size_t n = (padded - done) / 4u;
        n = n < CHUNK_WORDS ? n : CHUNK_WORDS;
        for (size_t i = 0; i < n; i++) {
            size_t at = done + 4u * i;
            words[i] = at < len ? pack(data + at, len - at) : 0xFFFFFFFFu;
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

// Writes len bytes inside the word containing addr.
static swd_err_t patch(af_rp2040_t *b, uint32_t addr, const uint8_t *data,
                       size_t len) {
    uint8_t bytes[4];
    uint32_t word;
    swd_err_t err = swd_mem_read32(&b->core, addr & ~3u, &word);
    if (err != SWD_OK) {
        return err;
    }
    unpack(bytes, word);
    memcpy(bytes + (addr & 3u), data, len);
    return swd_mem_write32(&b->core, addr & ~3u, pack(bytes, 4));
}

// Writes len bytes at any alignment.
static swd_err_t mem_write(af_rp2040_t *b, uint32_t addr,
                           const uint8_t *data, size_t len) {
    swd_err_t err = SWD_OK;
    size_t head = (4u - (addr & 3u)) & 3u;
    head = head < len ? head : len;
    if (head) {
        err = patch(b, addr, data, head);
    }
    addr += (uint32_t)head;
    data += head;
    len -= head;
    size_t whole = len & ~(size_t)3u;
    if (err == SWD_OK && whole) {
        err = mem_load(b, addr, data, whole, whole);
    }
    if (err == SWD_OK && len > whole) {
        err = patch(b, addr + (uint32_t)whole, data + whole, len - whole);
    }
    return err;
}

static bool is_ram(uint32_t addr) {
    return (addr >= SRAM_BASE && addr <= SRAM_END) ||
           (addr >= XIP_SRAM_BASE && addr <= XIP_SRAM_END);
}

static bool is_flash(uint32_t addr) {
    return addr >= FLASH_BASE && addr <= SRAM_BASE;
}

static bool in_ram(uint32_t addr, uint32_t len) {
    return is_ram(addr) && is_ram(addr + len);
}

static bool in_rom(uint32_t addr, uint32_t len) {
    return addr < ROM_END && addr + len < ROM_END;
}

static bool in_flash(uint32_t addr, uint32_t len) {
    return is_flash(addr) && is_flash(addr + len);
}

// The work area runs to the end of SRAM, so only its start is checked.
_Static_assert(AF_RP2040_WORK + AF_RP2040_WORK_SIZE == SRAM_END,
               "the work area isn't at the end of SRAM");

static bool in_work_area(uint32_t addr, uint32_t len) {
    return (uint64_t)addr + len > AF_RP2040_WORK;
}

// The bootloader's _is_address_safe_for_vectoring(). The USB drive's block
// bitmaps fill XIP SRAM.
static bool vector_safe(uint32_t addr) {
    return is_ram(addr) && (addr < XIP_SRAM_BASE || addr > XIP_SRAM_END);
}

// ---------------------------------------------------------------------------
// Bootrom calls
// ---------------------------------------------------------------------------

static void disconnect(af_rp2040_t *b) {
    b->connected = false;
    b->halted = false;
}

static bool connect(af_rp2040_t *b, const swd_port_t *port) {
    if (b->connected) {
        return true;
    }
    b->halted = false;
    swd_err_t err =
        swd_connect_multidrop(&b->swd, port, SWD_RP2040_CORE0, NULL);
    if (err == SWD_OK) {
        err = swd_power_up(&b->swd);
    }
    if (err == SWD_OK) {
        err = swd_ap_init(&b->core, &b->swd, 0);
    }
    b->connected = err == SWD_OK;
    return b->connected;
}

// Calls a bootrom function. Returns false when SWD failed or the call didn't
// return, after which the connection is set up again.
static bool call(af_rp2040_t *b, uint32_t fn, const uint32_t *args,
                 unsigned nargs) {
    if (swd_rp2040_bootrom_call(&b->rom, fn, args, nargs, NULL) != SWD_OK) {
        disconnect(b);
        return false;
    }
    return true;
}

// Halts core 0 and sets it up for bootrom calls, unless Airfrog has it halted
// already and it hasn't reset since.
static bool setup(af_rp2040_t *b, const swd_port_t *port) {
    if (!connect(b, port)) {
        return false;
    }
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
    swd_err_t err = swd_rp2040_bootrom_init(&b->rom, &b->core, AF_RP2040_WORK,
                                            AF_RP2040_WORK_SIZE);
    for (unsigned i = 0; err == SWD_OK && i < AF_RP2040_FN_COUNT; i++) {
        err = swd_rp2040_bootrom_lookup(&b->rom, fn_codes[i][0],
                                        fn_codes[i][1], &b->fn[i]);
    }
    if (err != SWD_OK) {
        disconnect(b);
        return false;
    }
    // swdhost leaves a 5,888-byte buffer in the 8 KB work area, more than a
    // whole transfer.
    b->buf = swd_rp2040_bootrom_buffer(&b->rom, &buf_size);
    b->flash = AF_RP2040_FLASH_UNKNOWN;
    b->halted = true;
    return true;
}

// Puts the flash in serial command mode for erasing and programming, as the
// bootloader's EXIT_XIP does.
static bool to_serial(af_rp2040_t *b) {
    if (b->flash == AF_RP2040_FLASH_SERIAL) {
        return true;
    }
    if (!call(b, b->fn[AF_RP2040_FN_CONNECT], NULL, 0) ||
        !call(b, b->fn[AF_RP2040_FN_EXIT_XIP], NULL, 0)) {
        return false;
    }
    b->flash = AF_RP2040_FLASH_SERIAL;
    return true;
}

// Puts the flash in XIP mode for reading, with the XIP cache flushed. In the
// USB bootloader the flash isn't connected until serial mode is set up.
static bool to_xip(af_rp2040_t *b) {
    if (b->flash == AF_RP2040_FLASH_XIP) {
        return true;
    }
    if (!to_serial(b) || !call(b, b->fn[AF_RP2040_FN_FLUSH], NULL, 0) ||
        !call(b, b->fn[AF_RP2040_FN_ENTER_XIP], NULL, 0)) {
        return false;
    }
    b->flash = AF_RP2040_FLASH_XIP;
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

static af_relay_t result(af_rp2040_t *b, bool ok) {
    if (!ok) {
        disconnect(b);
        return AF_RELAY_FAILED;
    }
    return AF_RELAY_OK;
}

static af_relay_t flash_erase(af_rp2040_t *b, cmd_t *c,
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
    while (addr < end) {
        if (cancelled(ctx)) {
            return AF_RELAY_CANCELLED;
        }
        uint32_t n = FLASH_BLOCK - (addr & (FLASH_BLOCK - 1u));
        n = n < end - addr ? n : end - addr;
        const uint32_t args[4] = {addr - FLASH_BASE, n, FLASH_BLOCK,
                                  FLASH_BLOCK_CMD};
        if (!to_serial(b) ||
            !call(b, b->fn[AF_RP2040_FN_ERASE], args, 4)) {
            return AF_RELAY_FAILED;
        }
        addr += n;
    }
    return AF_RELAY_OK;
}

static af_relay_t cmd_read(af_rp2040_t *b, cmd_t *c) {
    uint32_t addr = af_get32(c->args);
    uint32_t len = c->transfer;
    if (in_ram(addr, len) || in_rom(addr, len)) {
        return result(b, mem_read(b, addr, c->in, len) == SWD_OK);
    }
    if (!in_flash(addr, len)) {
        c->status = PB_INVALID_ADDRESS;
        return AF_RELAY_OK;
    }
    if (addr & (FLASH_PAGE - 1u)) {
        c->status = PB_BAD_ALIGNMENT;
        return AF_RELAY_OK;
    }
    if (!to_xip(b)) {
        return AF_RELAY_FAILED;
    }
    uint32_t xip = FLASH_BASE + ((addr - FLASH_BASE) & FLASH_ADDR_MASK);
    return result(b, mem_read(b, xip, c->in, len) == SWD_OK);
}

static af_relay_t cmd_write(af_rp2040_t *b, cmd_t *c) {
    uint32_t addr = af_get32(c->args);
    uint32_t len = c->transfer;
    if (in_ram(addr, len)) {
        if (in_work_area(addr, len)) {
            c->status = PB_INVALID_ADDRESS;
            return AF_RELAY_OK;
        }
        return result(b, mem_write(b, addr, c->out, len) == SWD_OK);
    }
    if (!in_flash(addr, len)) {
        c->status = PB_INVALID_ADDRESS;
        return AF_RELAY_OK;
    }
    if (addr & (FLASH_PAGE - 1u)) {
        c->status = PB_BAD_ALIGNMENT;
        return AF_RELAY_OK;
    }
    // The last page is filled with 0xFF, which leaves its flash unchanged.
    uint32_t padded = (len + FLASH_PAGE - 1u) & ~(FLASH_PAGE - 1u);
    if (mem_load(b, b->buf, c->out, len, padded) != SWD_OK) {
        disconnect(b);
        return AF_RELAY_FAILED;
    }
    const uint32_t args[3] = {addr - FLASH_BASE, b->buf, padded};
    bool ok =
        to_serial(b) && call(b, b->fn[AF_RP2040_FN_PROGRAM], args, 3);
    return ok ? AF_RELAY_OK : AF_RELAY_FAILED;
}

// The function runs on core 0 as a bootrom call, and may leave the flash in
// either mode.
static af_relay_t exec(af_rp2040_t *b, cmd_t *c) {
    if (!call(b, af_get32(c->args) | 1u, NULL, 0)) {
        return AF_RELAY_FAILED;
    }
    b->flash = AF_RP2040_FLASH_UNKNOWN;
    return AF_RELAY_OK;
}

// The bootloader copies its table of flash functions to addr and uses the
// copy for later flash commands. That table and its functions are internal
// to the bootloader, so Airfrog makes the checks only.
static void vectorize_flash(cmd_t *c) {
    uint32_t addr = af_get32(c->args);
    if (addr & 1u) {
        c->status = PB_BAD_ALIGNMENT;
    } else if (!vector_safe(addr) || !vector_safe(addr + FLASH_FUNCS_SIZE)) {
        c->status = PB_INVALID_ADDRESS;
    }
}

static swd_err_t write_reg(af_rp2040_t *b, uint32_t addr, uint32_t v,
                           swd_err_t err) {
    return err == SWD_OK ? swd_mem_write32(&b->core, addr, v) : err;
}

// The bootloader reboots through pico-sdk's watchdog_reboot(): scratch 4 to 7
// for a jump to pc with sp, or a normal boot when pc is 0, after delay_ms.
static af_relay_t reboot(af_rp2040_t *b, const swd_port_t *port, cmd_t *c,
                         bool *rebooting) {
    uint32_t pc = af_get32(c->args);
    uint32_t sp = af_get32(c->args + 4);
    uint32_t delay = af_get32(c->args + 8);
    if (!connect(b, port)) {
        return AF_RELAY_FAILED;
    }
    // Debug off before the reset. C_DEBUGEN and C_MASKINTS survive it, and
    // C_MASKINTS may change only while core 0 is halted, so it is cleared
    // first.
    swd_err_t err = write_reg(b, CM_DHCSR,
                              DHCSR_KEY | DHCSR_C_DEBUGEN | DHCSR_C_HALT,
                              SWD_OK);
    err = write_reg(b, CM_DHCSR, DHCSR_KEY, err);
    err = write_reg(b, WATCHDOG_CTRL + ALIAS_CLR, WATCHDOG_ENABLE, err);
    if (pc) {
        pc |= 1u;
        err = write_reg(b, WATCHDOG_SCRATCH4, REBOOT_MAGIC, err);
        err = write_reg(b, WATCHDOG_SCRATCH4 + 4u, pc ^ -REBOOT_MAGIC, err);
        err = write_reg(b, WATCHDOG_SCRATCH4 + 8u, sp, err);
        err = write_reg(b, WATCHDOG_SCRATCH4 + 12u, pc, err);
    } else {
        err = write_reg(b, WATCHDOG_SCRATCH4, 0, err);
    }
    err = write_reg(b, PSM_WDSEL + ALIAS_SET, PSM_WDSEL_RESET, err);
    // The pause bits stop the watchdog while core 0 is halted and while SWD
    // accesses the bus.
    err = write_reg(b, WATCHDOG_CTRL + ALIAS_CLR, WATCHDOG_PAUSE_ALL, err);
    uint32_t load = delay * WATCHDOG_TICKS_PER_MS;
    if (delay) {
        load = load < WATCHDOG_LOAD_MAX ? load : WATCHDOG_LOAD_MAX;
        err = write_reg(b, WATCHDOG_LOAD, load, err);
    }
    if (err != SWD_OK) {
        disconnect(b);
        return AF_RELAY_FAILED;
    }
    // The write fails if the reset comes before its response.
    swd_mem_write32(&b->core, WATCHDOG_CTRL + ALIAS_SET,
                    delay ? WATCHDOG_ENABLE : WATCHDOG_TRIGGER);
    disconnect(b);
    *rebooting = true;
    return AF_RELAY_OK;
}

// Whether dTransferLength suits the command, as the bootloader checks it.
// Over USB a READ's or WRITE's data goes the command's way whatever bit 7 of
// bCmdId is. Here bit 7 decides whether the request has OUT data and the
// reply IN data, so the two must agree.
static bool transfer_ok(uint8_t raw_id, const uint8_t *args,
                        uint32_t transfer) {
    uint8_t id = raw_id & PB_ID_MASK;
    if (id == PB_READ || id == PB_WRITE) {
        bool in = (raw_id & PB_DIR_IN) != 0;
        return transfer == af_get32(args + 4) &&
               (transfer == 0 || in == (id == PB_READ));
    }
    // The bootloader fails REBOOT with bit 7 set here.
    return id != PB_REBOOT && transfer == 0;
}

static af_relay_t run(af_rp2040_t *b, const swd_port_t *port, uint8_t id,
                      cmd_t *c, af_cancelled_t cancelled, void *ctx) {
    switch (id) {
    case PB_EXCLUSIVE_ACCESS:
        // Against the USB drive, which stops when Airfrog halts the
        // bootloader.
        return AF_RELAY_OK;
    case PB_VECTORIZE_FLASH:
        vectorize_flash(c);
        return AF_RELAY_OK;
    default:
        break;
    }
    if (!setup(b, port)) {
        return AF_RELAY_FAILED;
    }
    switch (id) {
    case PB_FLASH_ERASE:
        return flash_erase(b, c, cancelled, ctx);
    case PB_READ:
        return cmd_read(b, c);
    case PB_WRITE:
        return cmd_write(b, c);
    case PB_EXIT_XIP:
        b->flash = AF_RP2040_FLASH_UNKNOWN;
        return to_serial(b) ? AF_RELAY_OK : AF_RELAY_FAILED;
    case PB_ENTER_XIP:
        return to_xip(b) ? AF_RELAY_OK : AF_RELAY_FAILED;
    default:
        return exec(b, c);
    }
}

af_relay_t af_rp2040_command(af_rp2040_t *b, const swd_port_t *port,
                             const uint8_t *req, uint8_t *reply,
                             size_t *reply_len, af_cancelled_t cancelled,
                             void *ctx, bool *rebooting) {
    uint8_t raw_id = req[PKT_CMD_ID];
    uint8_t id = raw_id & PB_ID_MASK;
    cmd_t c = {
        .args = req + PKT_ARGS,
        .transfer = af_get32(req + PKT_TRANSFER),
        .out = req + AF_PICOBOOT_PACKET_LEN,
        .in = reply + AF_PICOBOOT_STATUS_LEN,
        .status = PB_UNKNOWN_CMD,
    };
    *rebooting = false;

    if (af_get32(req + PKT_MAGIC) == PB_MAGIC && id != 0 &&
        id < PB_COMMANDS) {
        af_relay_t r = AF_RELAY_OK;
        if (req[PKT_CMD_SIZE] != cmd_size[id]) {
            c.status = PB_INVALID_CMD_LENGTH;
        } else if (raw_id == PB_REBOOT) {
            // The bootloader reboots whatever the transfer length.
            c.status = PB_OK;
            r = reboot(b, port, &c, rebooting);
        } else if (!transfer_ok(raw_id, c.args, c.transfer)) {
            c.status = PB_INVALID_TRANSFER_LENGTH;
        } else {
            c.status = PB_OK;
            r = run(b, port, id, &c, cancelled, ctx);
        }
        if (r != AF_RELAY_OK) {
            return r;
        }
    }

    memset(reply, 0, AF_PICOBOOT_STATUS_LEN);
    memcpy(reply + STATUS_TOKEN, req + PKT_TOKEN, 4);
    af_put32(reply + STATUS_CODE, c.status);
    reply[STATUS_CMD_ID] = raw_id;
    *reply_len = AF_PICOBOOT_STATUS_LEN;
    if (c.status == PB_OK && (raw_id & PB_DIR_IN)) {
        *reply_len += c.transfer;
    }
    return AF_RELAY_OK;
}

void af_rp2040_release(af_rp2040_t *b) {
    disconnect(b);
}
