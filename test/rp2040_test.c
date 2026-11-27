// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Host tests of components/bootrom's RP2040 commands, through swdhost against
// its simulated RP2040.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "proto.h"
#include "rp2040.h"
#include "sim.h"

static int failures;
static int checks;
static const char *current;

#define CHECK(cond)                                                          \
    do {                                                                     \
        checks++;                                                            \
        if (!(cond)) {                                                       \
            failures++;                                                      \
            printf("FAIL %s:%d %s: %s\n", __FILE__, __LINE__, current, #cond); \
        }                                                                    \
    } while (0)

#define RUN(fn)        \
    do {               \
        current = #fn; \
        fn();          \
    } while (0)

#define MAGIC 0x431FD10Bu

#define OK 0u
#define UNKNOWN_CMD 1u
#define INVALID_CMD_LENGTH 2u
#define INVALID_TRANSFER_LENGTH 3u
#define INVALID_ADDRESS 4u
#define BAD_ALIGNMENT 5u

#define FLASH 0x10000000u
#define RAM SIM_RAM_BASE
#define WORK AF_RP2040_WORK

#define WD_CTRL SIM_RP2040_WATCHDOG_CTRL

static af_rp2040_t b;
static uint8_t req[AF_PICOBOOT_PACKET_LEN + AF_MAX_TRANSFER];
static uint8_t reply[AF_PICOBOOT_STATUS_LEN + AF_MAX_TRANSFER];
static uint8_t *data = reply + AF_PICOBOOT_STATUS_LEN;
static size_t reply_len;
static bool rebooting;
static int cancel_after;

static bool cancelled(void *ctx) {
    (void)ctx;
    return cancel_after >= 0 && cancel_after-- == 0;
}

static unsigned calls_to(uint32_t fn) {
    unsigned n = 0;
    for (unsigned i = 0; i < sim.ncalls; i++) {
        n += sim.calls[i].fn == fn;
    }
    return n;
}

// An RP2040 in its USB bootloader with erased flash, not yet connected.
static void start(void) {
    sim_reset_rp2040();
    sim_boot(SIM_BOOT_BOOTSEL);
    memset(sim.flash, 0xFF, SIM_FLASH_SIZE);
    memset(&b, 0, sizeof(b));
    cancel_after = -1;
    rebooting = false;
}

static void packet(uint8_t id, uint8_t size, uint32_t transfer,
                   const uint32_t *args, unsigned nargs) {
    memset(req, 0, AF_PICOBOOT_PACKET_LEN);
    af_put32(req, MAGIC);
    af_put32(req + 4, 0xC0DE0000u | id);
    req[8] = id;
    req[9] = size;
    af_put32(req + 12, transfer);
    for (unsigned i = 0; i < nargs; i++) {
        af_put32(req + 16 + 4 * i, args[i]);
    }
}

static af_relay_t send(void) {
    return af_rp2040_command(&b, &sim.port, req, reply, &reply_len, cancelled,
                             NULL, &rebooting);
}

static uint32_t status(void) {
    return af_get32(reply + 4);
}

static uint32_t cmd(uint8_t id, uint8_t size, uint32_t transfer, uint32_t a0,
                    uint32_t a1) {
    const uint32_t args[2] = {a0, a1};
    packet(id, size, transfer, args, 2);
    CHECK(send() == AF_RELAY_OK);
    return status();
}

static uint32_t read_mem(uint32_t addr, uint32_t len) {
    return cmd(0x84, 8, len, addr, len);
}

static uint32_t write_mem(uint32_t addr, const void *bytes, uint32_t len) {
    const uint32_t args[2] = {addr, len};
    packet(0x05, 8, len, args, 2);
    memcpy(req + AF_PICOBOOT_PACKET_LEN, bytes, len);
    CHECK(send() == AF_RELAY_OK);
    return status();
}

static uint32_t erase(uint32_t addr, uint32_t len) {
    return cmd(0x03, 8, 0, addr, len);
}

static uint32_t reboot(uint32_t pc, uint32_t sp, uint32_t delay) {
    const uint32_t args[3] = {pc, sp, delay};
    packet(0x02, 12, 0, args, 3);
    CHECK(send() == AF_RELAY_OK);
    return status();
}

// Writes boot2 with a good CRC, which the bootrom boots.
static void flash_boot2(void) {
    memset(sim.flash, 0x5A, 252);
    uint32_t crc = sim_rp2040_boot2_crc(sim.flash);
    af_put32(&sim.flash[252], crc);
}

// ---------------------------------------------------------------------------
// Connection and packet checks
// ---------------------------------------------------------------------------

static void test_connect(void) {
    start();
    CHECK(read_mem(0x10, 4) == OK);
    CHECK(b.connected && b.halted);
    CHECK(sim.selected == 0);
    CHECK(sim.core[0].halted && !sim.core[1].halted);
    unsigned packets = sim.packets;
    CHECK(read_mem(0x10, 4) == OK);
    CHECK(sim.packets - packets < 100);

    start();
    sim.disconnected = true;
    packet(0x84, 8, 4, (const uint32_t[]){0x10, 4}, 2);
    CHECK(send() == AF_RELAY_FAILED);
    CHECK(!b.connected);
    sim.disconnected = false;
    CHECK(read_mem(0x10, 4) == OK);
}

static void test_release(void) {
    start();
    CHECK(read_mem(0x10, 4) == OK);
    af_rp2040_release(&b);
    CHECK(!b.connected && !b.halted);
    unsigned lookups = calls_to(SIM_RP2040_FN_LOOKUP);
    CHECK(read_mem(0x10, 4) == OK);
    CHECK(calls_to(SIM_RP2040_FN_LOOKUP) == lookups + AF_RP2040_FN_COUNT);
}

static void test_reply_status(void) {
    start();
    memset(reply, 0xAA, sizeof(reply));
    CHECK(cmd(0x01, 1, 0, 1, 0) == OK);
    CHECK(reply_len == AF_PICOBOOT_STATUS_LEN);
    CHECK(af_get32(reply) == 0xC0DE0001u);
    CHECK(reply[8] == 0x01);
    for (unsigned i = 9; i < AF_PICOBOOT_STATUS_LEN; i++) {
        CHECK(reply[i] == 0);
    }
}

// Neither these nor the length checks use SWD.
static void test_unknown_commands(void) {
    start();
    packet(0x06, 0, 0, NULL, 0);
    af_put32(req, MAGIC + 1);
    CHECK(send() == AF_RELAY_OK && status() == UNKNOWN_CMD);
    CHECK(cmd(0x00, 0, 0, 0, 0) == UNKNOWN_CMD);
    CHECK(cmd(0x80, 0, 0, 0, 0) == UNKNOWN_CMD);
    // The RP2350's REBOOT2, GET_INFO, OTP_READ and OTP_WRITE.
    CHECK(cmd(0x0A, 16, 0, 0, 0) == UNKNOWN_CMD);
    CHECK(cmd(0x8B, 16, 16, 1, 0) == UNKNOWN_CMD);
    CHECK(cmd(0x8C, 5, 4, 0, 0) == UNKNOWN_CMD);
    CHECK(cmd(0x0D, 5, 0, 0, 0) == UNKNOWN_CMD);
    CHECK(cmd(0x7F, 0, 0, 0, 0) == UNKNOWN_CMD);
    CHECK(reply_len == AF_PICOBOOT_STATUS_LEN);
    CHECK(sim.packets == 0);
}

static void test_command_lengths(void) {
    start();
    CHECK(cmd(0x01, 0, 0, 1, 0) == INVALID_CMD_LENGTH);
    CHECK(cmd(0x02, 16, 0, 0, 0) == INVALID_CMD_LENGTH);
    CHECK(cmd(0x03, 4, 0, FLASH, 0x1000) == INVALID_CMD_LENGTH);
    CHECK(cmd(0x84, 16, 4, 0x10, 4) == INVALID_CMD_LENGTH);
    CHECK(cmd(0x05, 0, 4, RAM, 4) == INVALID_CMD_LENGTH);
    CHECK(cmd(0x06, 1, 0, 0, 0) == INVALID_CMD_LENGTH);
    CHECK(cmd(0x07, 8, 0, 0, 0) == INVALID_CMD_LENGTH);
    CHECK(cmd(0x08, 8, 0, RAM, 0) == INVALID_CMD_LENGTH);
    CHECK(cmd(0x09, 0, 0, RAM, 0) == INVALID_CMD_LENGTH);
    CHECK(sim.packets == 0);
}

static void test_transfer_lengths(void) {
    start();
    CHECK(cmd(0x01, 1, 4, 1, 0) == INVALID_TRANSFER_LENGTH);
    CHECK(cmd(0x03, 8, 4, FLASH, 0x1000) == INVALID_TRANSFER_LENGTH);
    CHECK(cmd(0x84, 8, 8, 0x10, 4) == INVALID_TRANSFER_LENGTH);
    CHECK(cmd(0x05, 8, 4, RAM, 8) == INVALID_TRANSFER_LENGTH);
    CHECK(cmd(0x06, 0, 1, 0, 0) == INVALID_TRANSFER_LENGTH);
    CHECK(cmd(0x08, 4, 4, RAM, 0) == INVALID_TRANSFER_LENGTH);
    // REBOOT with bit 7 set doesn't reboot.
    CHECK(cmd(0x82, 12, 0, 0, 0) == INVALID_TRANSFER_LENGTH);
    // A READ or WRITE whose bit 7 doesn't match its data's direction.
    CHECK(cmd(0x04, 8, 4, 0x10, 4) == INVALID_TRANSFER_LENGTH);
    CHECK(cmd(0x85, 8, 4, RAM, 4) == INVALID_TRANSFER_LENGTH);
    CHECK(sim.packets == 0);
    // Without data the direction doesn't matter.
    CHECK(cmd(0x04, 8, 0, 0x10, 0) == OK);
    CHECK(reply_len == AF_PICOBOOT_STATUS_LEN);
    CHECK(cmd(0x85, 8, 0, RAM, 0) == OK);
    CHECK(reply_len == AF_PICOBOOT_STATUS_LEN);
    // REBOOT runs whatever its transfer length.
    packet(0x02, 12, 4, NULL, 0);
    CHECK(send() == AF_RELAY_OK && status() == OK);
    CHECK(rebooting);
}

// The bootloader looks commands up without bit 7.
static void test_ids_without_direction(void) {
    start();
    CHECK(cmd(0x81, 1, 0, 1, 0) == OK);
    CHECK(reply[8] == 0x81);
    CHECK(reply_len == AF_PICOBOOT_STATUS_LEN);
    CHECK(cmd(0x86, 0, 0, 0, 0) == OK);
    CHECK(sim.flash_serial);
}

static void test_exclusive_access(void) {
    start();
    CHECK(cmd(0x01, 1, 0, 2, 0) == OK);
    CHECK(sim.packets == 0);
}

// ---------------------------------------------------------------------------
// Halting the bootloader
// ---------------------------------------------------------------------------

static void test_halt_sequence(void) {
    start();
    CHECK(read_mem(0x10, 4) == OK);
    CHECK(sim.core[0].halted);
    CHECK(calls_to(SIM_RP2040_FN_LOOKUP) == AF_RP2040_FN_COUNT);
    CHECK(sim.calls[0].r[0] == SIM_RP2040_FUNC_TABLE);
    // The breakpoint is in SRAM4.
    CHECK(sim.scratch[0] == 0x00 && sim.scratch[1] == 0xBE);
    unsigned calls = sim.ncalls;
    CHECK(read_mem(0x10, 4) == OK);
    CHECK(sim.ncalls == calls);
}

static void test_halt_fails(void) {
    start();
    sim.core[0].never_halt = true;
    packet(0x84, 8, 4, (const uint32_t[]){0x10, 4}, 2);
    CHECK(send() == AF_RELAY_FAILED);
    CHECK(!b.connected);

    start();
    sim.missing_code = 'C' | ('X' << 8);
    packet(0x84, 8, 4, (const uint32_t[]){0x10, 4}, 2);
    CHECK(send() == AF_RELAY_FAILED);
    CHECK(!b.halted);

    // The RP2350's bootrom magic.
    start();
    sim.rom[0x12] = 2;
    packet(0x84, 8, 4, (const uint32_t[]){0x10, 4}, 2);
    CHECK(send() == AF_RELAY_FAILED);
}

// After a reset the next command halts core 0 again.
static void test_halt_again_after_reset(void) {
    start();
    CHECK(read_mem(0x10, 4) == OK);
    sim_boot(SIM_BOOT_BOOTSEL);
    unsigned lookups = calls_to(SIM_RP2040_FN_LOOKUP);
    CHECK(read_mem(0x10, 4) == OK);
    CHECK(calls_to(SIM_RP2040_FN_LOOKUP) == lookups + AF_RP2040_FN_COUNT);

    // Resumed by someone else.
    sim.core[0].halted = false;
    CHECK(read_mem(0x10, 4) == OK);
    CHECK(calls_to(SIM_RP2040_FN_LOOKUP) == lookups + 2 * AF_RP2040_FN_COUNT);

    // DHCSR can't be read.
    sim.disconnected = true;
    packet(0x84, 8, 4, (const uint32_t[]){0x10, 4}, 2);
    CHECK(send() == AF_RELAY_FAILED);
    CHECK(!b.connected);
}

// ---------------------------------------------------------------------------
// READ and WRITE
// ---------------------------------------------------------------------------

static void test_read_rom(void) {
    start();
    CHECK(read_mem(0x10, 4) == OK);
    CHECK(reply_len == AF_PICOBOOT_STATUS_LEN + 4);
    CHECK(memcmp(data, "Mu\x01\x03", 4) == 0);
    CHECK(read_mem(0x11, 3) == OK);
    CHECK(memcmp(data, "u\x01\x03", 3) == 0);
    // The bootloader reads ROM only below 8 KB, and its end check is
    // exclusive.
    sim.rom[0x1FFE] = 0x5A;
    CHECK(read_mem(0x1FFC, 3) == OK);
    CHECK(data[2] == 0x5A);
    CHECK(read_mem(0x1FFC, 4) == INVALID_ADDRESS);
    CHECK(reply_len == AF_PICOBOOT_STATUS_LEN);
    CHECK(read_mem(0x2000, 0) == INVALID_ADDRESS);
}

static void test_read_ram(void) {
    start();
    for (unsigned i = 0; i < AF_MAX_TRANSFER; i++) {
        sim.ram[i + 1] = (uint8_t)(i * 7);
    }
    CHECK(read_mem(RAM + 1, AF_MAX_TRANSFER) == OK);
    bool same = true;
    for (unsigned i = 0; i < AF_MAX_TRANSFER; i++) {
        same &= data[i] == (uint8_t)(i * 7);
    }
    CHECK(same);
    // The work area can be read, and the end of SRAM is inclusive.
    sim.scratch[0x1FFF] = 0x42;
    CHECK(read_mem(0x20041FFC, 4) == OK);
    CHECK(data[3] == 0x42);
    CHECK(read_mem(0x20042000, 0) == OK);
    CHECK(read_mem(0x20042000, 4) == INVALID_ADDRESS);
    CHECK(read_mem(0x20041FFE, 4) == INVALID_ADDRESS);
    // Up to 0x20000000 is flash to the bootloader.
    CHECK(read_mem(0x1FFFFFFC, 4) == BAD_ALIGNMENT);
}

// SRAM the simulated target doesn't have faults, as a failed access would.
static void test_ram_fault(void) {
    start();
    packet(0x84, 8, 4, (const uint32_t[]){0x15000000, 4}, 2);
    CHECK(send() == AF_RELAY_FAILED);
    CHECK(!b.connected);
    start();
    packet(0x05, 8, 4, (const uint32_t[]){0x20020000, 4}, 2);
    CHECK(send() == AF_RELAY_FAILED);
    // A write that ends where the work area starts is allowed.
    start();
    packet(0x05, 8, 4, (const uint32_t[]){WORK - 4, 4}, 2);
    CHECK(send() == AF_RELAY_FAILED);
    // Each part of an unaligned write.
    start();
    packet(0x05, 8, 3, (const uint32_t[]){0x20020001, 3}, 2);
    CHECK(send() == AF_RELAY_FAILED);
    start();
    packet(0x05, 8, 6, (const uint32_t[]){RAM + SIM_RAM_SIZE - 2, 6}, 2);
    CHECK(send() == AF_RELAY_FAILED);
    start();
    sim.fault_addr = RAM + 0x104;
    packet(0x05, 8, 6, (const uint32_t[]){RAM + 0x100, 6}, 2);
    CHECK(send() == AF_RELAY_FAILED);
}

static void test_write_ram(void) {
    start();
    const uint8_t bytes[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
    memset(sim.ram, 0xEE, 32);
    CHECK(write_mem(RAM + 3, bytes, sizeof(bytes)) == OK);
    CHECK(reply_len == AF_PICOBOOT_STATUS_LEN);
    CHECK(memcmp(&sim.ram[3], bytes, sizeof(bytes)) == 0);
    CHECK(sim.ram[2] == 0xEE && sim.ram[14] == 0xEE);
    CHECK(write_mem(RAM + 0x21, bytes, 2) == OK);
    CHECK(sim.ram[0x20] == 0 && sim.ram[0x21] == 1 && sim.ram[0x23] == 0);
    CHECK(write_mem(RAM + 0x100, bytes, 8) == OK);
    CHECK(memcmp(&sim.ram[0x100], bytes, 8) == 0);
    CHECK(write_mem(RAM + 0x201, bytes, 0) == OK);
    CHECK(read_mem(RAM + 3, sizeof(bytes)) == OK);
    CHECK(memcmp(data, bytes, sizeof(bytes)) == 0);
}

static void test_ram_addresses(void) {
    start();
    const uint8_t bytes[4] = {0};
    // Airfrog's work area, SRAM4 and SRAM5.
    CHECK(write_mem(WORK, bytes, 4) == INVALID_ADDRESS);
    CHECK(write_mem(WORK - 2, bytes, 4) == INVALID_ADDRESS);
    CHECK(write_mem(WORK + AF_RP2040_WORK_SIZE - 1, bytes, 1) ==
          INVALID_ADDRESS);
    // ROM and peripherals can't be written.
    CHECK(write_mem(0x00000100, bytes, 4) == INVALID_ADDRESS);
    CHECK(write_mem(0x40000000, bytes, 4) == INVALID_ADDRESS);
    CHECK(read_mem(0x40000000, 4) == INVALID_ADDRESS);
}

// ---------------------------------------------------------------------------
// Flash
// ---------------------------------------------------------------------------

static void test_flash_erase(void) {
    start();
    memset(sim.flash, 0, SIM_FLASH_SIZE);
    CHECK(erase(FLASH + 0xE000, 0x12000) == OK);
    CHECK(calls_to(SIM_RP2040_FN_CONNECT) == 1);
    CHECK(calls_to(SIM_RP2040_FN_EXIT_XIP) == 1);
    CHECK(calls_to(SIM_RP2040_FN_ERASE) == 2);
    unsigned last = sim.ncalls - 1;
    CHECK(sim.calls[last - 1].r[0] == 0xE000);
    CHECK(sim.calls[last - 1].r[1] == 0x2000);
    CHECK(sim.calls[last - 1].r[2] == 0x10000);
    CHECK(sim.calls[last - 1].r[3] == 0xD8);
    CHECK(sim.calls[last].r[0] == 0x10000);
    CHECK(sim.calls[last].r[1] == 0x10000);
    CHECK(sim.flash[0xDFFF] == 0 && sim.flash[0xE000] == 0xFF);
    CHECK(sim.flash[0x1FFFF] == 0xFF && sim.flash[0x20000] == 0);
    CHECK(erase(FLASH, 0) == OK);
}

static void test_flash_erase_checks(void) {
    start();
    CHECK(erase(FLASH + 0x800, 0x1000) == BAD_ALIGNMENT);
    CHECK(erase(FLASH, 0x800) == BAD_ALIGNMENT);
    CHECK(erase(FLASH - 0x1000, 0x1000) == INVALID_ADDRESS);
    CHECK(erase(0x1FFFF000, 0x2000) == INVALID_ADDRESS);
    CHECK(erase(RAM, 0x1000) == INVALID_ADDRESS);
    CHECK(calls_to(SIM_RP2040_FN_ERASE) == 0);
    // The bootloader's flash runs to 0x20000000, past the simulated flash.
    CHECK(erase(0x1FFFF000, 0x1000) == OK);
    CHECK(calls_to(SIM_RP2040_FN_ERASE) == 1);
}

static void test_flash_erase_cancelled(void) {
    start();
    memset(sim.flash, 0, SIM_FLASH_SIZE);
    cancel_after = 1;
    packet(0x03, 8, 0, (const uint32_t[]){FLASH, 0x30000}, 2);
    CHECK(send() == AF_RELAY_CANCELLED);
    CHECK(sim.flash[0xFFFF] == 0xFF && sim.flash[0x10000] == 0);
}

static void test_flash_erase_fails(void) {
    start();
    CHECK(erase(FLASH, 0x1000) == OK);
    sim.core[0].call_crash = true;
    packet(0x03, 8, 0, (const uint32_t[]){FLASH, 0x1000}, 2);
    CHECK(send() == AF_RELAY_FAILED);
    CHECK(!b.connected);
    // Putting the flash in serial mode fails.
    start();
    sim.crash_fn = SIM_RP2040_FN_EXIT_XIP;
    packet(0x03, 8, 0, (const uint32_t[]){FLASH, 0x1000}, 2);
    CHECK(send() == AF_RELAY_FAILED);
}

static void test_flash_write_and_read(void) {
    static uint8_t bytes[300];
    start();
    for (unsigned i = 0; i < sizeof(bytes); i++) {
        bytes[i] = (uint8_t)(i + 1);
    }
    CHECK(write_mem(FLASH + 0x100, bytes, sizeof(bytes)) == OK);
    unsigned last = sim.ncalls - 1;
    CHECK(sim.calls[last].fn == SIM_RP2040_FN_PROGRAM);
    CHECK(sim.calls[last].r[0] == 0x100);
    CHECK(sim.calls[last].r[1] == WORK + 8);
    CHECK(sim.calls[last].r[2] == 512);
    CHECK(memcmp(&sim.flash[0x100], bytes, sizeof(bytes)) == 0);
    // The rest of the last page is left erased.
    CHECK(sim.flash[0x100 + 300] == 0xFF && sim.flash[0x2FF] == 0xFF);

    // A read flushes the XIP cache and reads through XIP.
    CHECK(read_mem(FLASH + 0x100, sizeof(bytes)) == OK);
    CHECK(calls_to(SIM_RP2040_FN_FLUSH) == 1);
    CHECK(calls_to(SIM_RP2040_FN_ENTER_XIP) == 1);
    CHECK(reply_len == AF_PICOBOOT_STATUS_LEN + sizeof(bytes));
    CHECK(memcmp(data, bytes, sizeof(bytes)) == 0);
    CHECK(read_mem(FLASH + 0x100, 4) == OK);
    CHECK(calls_to(SIM_RP2040_FN_ENTER_XIP) == 1);

    // Each change of mode is made once.
    CHECK(write_mem(FLASH + 0x400, bytes, 4) == OK);
    CHECK(calls_to(SIM_RP2040_FN_EXIT_XIP) == 2);
    CHECK(read_mem(FLASH + 0x400, 4) == OK);
    CHECK(memcmp(data, bytes, 4) == 0);
    CHECK(calls_to(SIM_RP2040_FN_FLUSH) == 2);
    CHECK(read_mem(FLASH, 0) == OK);
}

// The bootloader's flash reads send a 24-bit address.
static void test_flash_read_wraps(void) {
    start();
    sim.flash[0x100] = 0x77;
    CHECK(read_mem(FLASH + 0x01000100, 4) == OK);
    CHECK(data[0] == 0x77);
    CHECK(read_mem(0x1F000100, 4) == OK);
    CHECK(data[0] == 0x77);
}

static void test_flash_checks(void) {
    static uint8_t bytes[4];
    start();
    CHECK(write_mem(FLASH + 0x80, bytes, 4) == BAD_ALIGNMENT);
    CHECK(read_mem(FLASH + 0x80, 4) == BAD_ALIGNMENT);
    CHECK(write_mem(0x0FFFFF00, bytes, 4) == INVALID_ADDRESS);
    CHECK(calls_to(SIM_RP2040_FN_PROGRAM) == 0);
    // A read past the simulated flash faults.
    packet(0x84, 8, 256, (const uint32_t[]){FLASH + SIM_FLASH_SIZE, 256}, 2);
    CHECK(send() == AF_RELAY_FAILED);
    CHECK(!b.connected);
}

static void test_flash_write_fails(void) {
    static uint8_t bytes[4];
    start();
    sim.fault_addr = WORK + 8;
    packet(0x05, 8, 4, (const uint32_t[]){FLASH, 4}, 2);
    memcpy(req + AF_PICOBOOT_PACKET_LEN, bytes, 4);
    CHECK(send() == AF_RELAY_FAILED);
    CHECK(!b.connected);
    start();
    sim.crash_fn = SIM_RP2040_FN_PROGRAM;
    packet(0x05, 8, 4, (const uint32_t[]){FLASH, 4}, 2);
    CHECK(send() == AF_RELAY_FAILED);
    start();
    sim.crash_fn = SIM_RP2040_FN_ENTER_XIP;
    packet(0x84, 8, 4, (const uint32_t[]){FLASH, 4}, 2);
    CHECK(send() == AF_RELAY_FAILED);
}

static void test_exit_enter_xip(void) {
    start();
    CHECK(cmd(0x06, 0, 0, 0, 0) == OK);
    CHECK(sim.flash_serial && !sim.xip_ready);
    CHECK(calls_to(SIM_RP2040_FN_CONNECT) == 1);
    // EXIT_XIP calls both functions every time, as the bootloader does.
    CHECK(cmd(0x06, 0, 0, 0, 0) == OK);
    CHECK(calls_to(SIM_RP2040_FN_EXIT_XIP) == 2);
    CHECK(cmd(0x07, 0, 0, 0, 0) == OK);
    CHECK(sim.xip_ready && !sim.flash_serial);
    CHECK(cmd(0x07, 0, 0, 0, 0) == OK);
    CHECK(calls_to(SIM_RP2040_FN_ENTER_XIP) == 1);

    start();
    sim.crash_fn = SIM_RP2040_FN_CONNECT;
    packet(0x06, 0, 0, NULL, 0);
    CHECK(send() == AF_RELAY_FAILED);
    start();
    sim.crash_fn = SIM_RP2040_FN_FLUSH;
    packet(0x07, 0, 0, NULL, 0);
    CHECK(send() == AF_RELAY_FAILED);
}

// ---------------------------------------------------------------------------
// EXEC and VECTORIZE_FLASH
// ---------------------------------------------------------------------------

static void test_exec(void) {
    start();
    CHECK(read_mem(FLASH, 4) == OK);
    unsigned flushes = sim.cache_flushes;
    CHECK(cmd(0x08, 4, 0, SIM_RP2040_FN_FLUSH, 0) == OK);
    CHECK(sim.cache_flushes == flushes + 1);
    CHECK(sim.calls[sim.ncalls - 1].fn == SIM_RP2040_FN_FLUSH);
    CHECK(sim.core[0].halted);
    // The function may have changed the flash's mode.
    CHECK(read_mem(FLASH, 4) == OK);
    CHECK(calls_to(SIM_RP2040_FN_ENTER_XIP) == 2);

    sim.core[0].call_crash = true;
    packet(0x08, 4, 0, (const uint32_t[]){SIM_RP2040_FN_FLUSH}, 1);
    CHECK(send() == AF_RELAY_FAILED);
    CHECK(!b.connected);
}

static void test_exec_timeout(void) {
    start();
    CHECK(read_mem(0x10, 4) == OK);
    sim.core[0].call_hang = true;
    packet(0x08, 4, 0, (const uint32_t[]){SIM_RP2040_FN_FLUSH}, 1);
    CHECK(send() == AF_RELAY_FAILED);
    CHECK(sim.core[0].halted);
}

static void test_vectorize_flash(void) {
    start();
    CHECK(cmd(0x09, 4, 0, RAM + 1, 0) == BAD_ALIGNMENT);
    CHECK(cmd(0x09, 4, 0, RAM, 0) == OK);
    CHECK(cmd(0x09, 4, 0, 0x20041FE4, 0) == OK);
    CHECK(cmd(0x09, 4, 0, 0x20041FE8, 0) == INVALID_ADDRESS);
    CHECK(cmd(0x09, 4, 0, FLASH, 0) == INVALID_ADDRESS);
    // The USB drive's block bitmaps in XIP SRAM.
    CHECK(cmd(0x09, 4, 0, 0x15000000, 0) == INVALID_ADDRESS);
    CHECK(cmd(0x09, 4, 0, 0x14FFFFF0, 0) == INVALID_ADDRESS);
    CHECK(cmd(0x09, 4, 0, 0x15004000, 0) == INVALID_ADDRESS);
    CHECK(sim.packets == 0);
}

// ---------------------------------------------------------------------------
// REBOOT
// ---------------------------------------------------------------------------

static void test_reboot_normal(void) {
    start();
    flash_boot2();
    CHECK(reboot(0, 0, 10) == OK);
    CHECK(rebooting);
    CHECK(reply_len == AF_PICOBOOT_STATUS_LEN);
    CHECK(sim.reboots == 1);
    CHECK(sim.boot == SIM_BOOT_FLASH);
    CHECK(sim.wd_load == 20000);
    CHECK(sim.wd_scratch[0] == 0);
    CHECK(sim.psm_wdsel == 0x1FFFC);
    CHECK(!b.connected && !b.halted);
    CHECK((sim.core[0].c & 0x9u) == 0);
    CHECK(sim.core[0].violations == 0);
}

// Without boot2 a normal reboot falls back to the bootloader.
static void test_reboot_erased(void) {
    start();
    CHECK(read_mem(0x10, 4) == OK);
    CHECK(reboot(0, 0, 1) == OK);
    CHECK(rebooting);
    CHECK(sim.boot == SIM_BOOT_BOOTSEL);
    CHECK((sim.core[0].c & 0x9u) == 0);
    CHECK(sim.core[0].violations == 0);
    // The next command connects again.
    CHECK(read_mem(0x10, 4) == OK);
}

// A delay of 0 triggers the reset at once.
static void test_reboot_pc_sp(void) {
    start();
    CHECK(reboot(0x20000100, 0x20001000, 0) == OK);
    CHECK(sim.reboots == 1);
    CHECK(sim.boot == SIM_BOOT_PC_SP);
    CHECK(sim.core[0].r[15] == 0x20000100);
    CHECK(sim.core[0].r[13] == 0x20001000);
    CHECK(sim.wd_scratch[3] == 0x20000101);
    CHECK(sim.wd_scratch[1] == (0x20000101u ^ -SIM_RP2040_REBOOT_MAGIC));
    CHECK(sim.wd_load == 0);
}

static void test_reboot_long_delay(void) {
    start();
    CHECK(reboot(0, 0, 100000) == OK);
    CHECK(sim.wd_load == 0xFFFFFF);
}

static void test_reboot_fails(void) {
    start();
    sim.disconnected = true;
    packet(0x02, 12, 0, (const uint32_t[]){0, 0, 10}, 3);
    CHECK(send() == AF_RELAY_FAILED);
    CHECK(!rebooting);
    start();
    sim.fault_addr = SIM_RP2040_WATCHDOG_SCRATCH4;
    packet(0x02, 12, 0, (const uint32_t[]){0, 0, 10}, 3);
    CHECK(send() == AF_RELAY_FAILED);
    CHECK(!rebooting && !b.connected);
    CHECK(sim.reboots == 0);
}

int main(void) {
    RUN(test_connect);
    RUN(test_release);
    RUN(test_reply_status);
    RUN(test_unknown_commands);
    RUN(test_command_lengths);
    RUN(test_transfer_lengths);
    RUN(test_ids_without_direction);
    RUN(test_exclusive_access);
    RUN(test_halt_sequence);
    RUN(test_halt_fails);
    RUN(test_halt_again_after_reset);
    RUN(test_read_rom);
    RUN(test_read_ram);
    RUN(test_ram_fault);
    RUN(test_write_ram);
    RUN(test_ram_addresses);
    RUN(test_flash_erase);
    RUN(test_flash_erase_checks);
    RUN(test_flash_erase_cancelled);
    RUN(test_flash_erase_fails);
    RUN(test_flash_write_and_read);
    RUN(test_flash_read_wraps);
    RUN(test_flash_checks);
    RUN(test_flash_write_fails);
    RUN(test_exit_enter_xip);
    RUN(test_exec);
    RUN(test_exec_timeout);
    RUN(test_vectorize_flash);
    RUN(test_reboot_normal);
    RUN(test_reboot_erased);
    RUN(test_reboot_pc_sp);
    RUN(test_reboot_long_delay);
    RUN(test_reboot_fails);
    printf("%d checks, %d failed\n", checks, failures);
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
