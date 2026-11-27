// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Host tests of components/bootrom, through swdhost against its simulated
// RP2350.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bootrom.h"
#include "proto.h"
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
#define UNKNOWN_ERROR 8u
#define INVALID_STATE 9u
#define NOT_PERMITTED 10u
#define INVALID_ARG 11u
#define BUFFER_TOO_SMALL 12u
#define PRECONDITION_NOT_MET 13u
#define MODIFIED_DATA 14u
#define INVALID_DATA 15u
#define NOT_FOUND 16u
#define UNSUPPORTED_MODIFICATION 17u

#define FLASH 0x10000000u
#define RAM SIM_RAM_BASE

static af_bootrom_t b;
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

// A One ROM in its USB bootloader with erased flash, found by a probe.
static void start(void) {
    sim_reset();
    sim_boot(SIM_BOOT_BOOTSEL);
    memset(sim.flash, 0xFF, SIM_FLASH_SIZE);
    memset(&b, 0, sizeof(b));
    cancel_after = -1;
    // The first probe after the boot finds its reset.
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_RESET);
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_BOOTROM);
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
    return af_bootrom_command(&b, req, reply, &reply_len, cancelled, NULL,
                              &rebooting);
}

static uint32_t status(void) {
    return af_get32(reply + 4);
}

// Runs a command with up to four 32-bit arguments and returns its status.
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
    memcpy(req + AF_PICOBOOT_PACKET_LEN, bytes, len);
    const uint32_t args[2] = {addr, len};
    packet(0x05, 8, len, args, 2);
    memcpy(req + AF_PICOBOOT_PACKET_LEN, bytes, len);
    CHECK(send() == AF_RELAY_OK);
    return status();
}

static uint32_t erase(uint32_t addr, uint32_t len) {
    return cmd(0x03, 8, 0, addr, len);
}

static uint32_t otp(uint8_t id, uint16_t row, uint16_t count, bool ecc,
                    const void *bytes) {
    uint32_t transfer = count * (ecc ? 2u : 4u);
    memset(req, 0, sizeof(req));
    packet(id, 5, transfer, NULL, 0);
    af_put16(req + 16, row);
    af_put16(req + 18, count);
    req[20] = ecc;
    if (bytes) {
        memcpy(req + AF_PICOBOOT_PACKET_LEN, bytes, transfer);
    }
    CHECK(send() == AF_RELAY_OK);
    return status();
}

static uint32_t get_info(uint8_t type, uint32_t param, uint32_t transfer) {
    const uint32_t args[2] = {type, param};
    packet(0x8B, 16, transfer, args, 2);
    CHECK(send() == AF_RELAY_OK);
    return status();
}

static uint32_t reboot2(uint32_t flags, uint32_t delay, uint32_t p0) {
    const uint32_t args[4] = {flags, delay, p0, 0};
    packet(0x0A, 16, 0, args, 4);
    CHECK(send() == AF_RELAY_OK);
    return status();
}

static uint32_t word(unsigned i) {
    return af_get32(data + 4 * i);
}

// ---------------------------------------------------------------------------
// Detection
// ---------------------------------------------------------------------------

static void test_probe(void) {
    start();
    CHECK(!sim.core[0].halted);
    CHECK(b.connected);
    // A second probe reuses the connection.
    unsigned packets = sim.packets;
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_BOOTROM);
    CHECK(sim.packets - packets < 10);

    sim_boot(SIM_BOOT_FLASH);
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_RESET);
    CHECK(!b.connected);
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_OTHER);
    CHECK(!sim.core[0].halted);

    // A reset back into the bootloader.
    sim_boot(SIM_BOOT_BOOTSEL);
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_RESET);
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_BOOTROM);
    sim_boot(SIM_BOOT_FLASH);
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_RESET);

    sim.disconnected = true;
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_NONE);
    CHECK(!b.connected);
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_NONE);
    sim.disconnected = false;
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_OTHER);
}

static void test_probe_locked(void) {
    sim_reset();
    sim_boot(SIM_BOOT_BOOTSEL);
    memset(&b, 0, sizeof(b));
    sim.sdevice_en = false;
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_LOCKED);
    CHECK(!b.connected);
    sim.sdevice_en = true;
    sim.device_en = false;
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_LOCKED);
    sim.device_en = true;
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_RESET);
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_BOOTROM);
}

// While Airfrog has core 0 halted, a probe reads DHCSR.
static void test_probe_halted(void) {
    start();
    CHECK(read_mem(0x10, 4) == OK);
    CHECK(sim.core[0].halted);
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_BOOTROM);
    CHECK(b.halted);

    // A reset into firmware.
    sim_boot(SIM_BOOT_FLASH);
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_RESET);
    CHECK(!b.connected && !b.halted);
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_OTHER);

    start();
    CHECK(read_mem(0x10, 4) == OK);
    sim.disconnected = true;
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_NONE);
    CHECK(!b.connected && !b.halted);

    // Reset and halted at the reset vector.
    start();
    CHECK(read_mem(0x10, 4) == OK);
    sim.core[0].s_reset_st = true;
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_RESET);
    CHECK(!b.connected && !b.halted);
    start();
    CHECK(read_mem(0x10, 4) == OK);
    sim.core[0].s_reset_st = true;
    unsigned lookups = calls_to(SIM_FN_LOOKUP);
    CHECK(read_mem(0x10, 4) == OK);
    CHECK(calls_to(SIM_FN_LOOKUP) == lookups + AF_FN_COUNT);

    // Resumed by someone else.
    start();
    CHECK(read_mem(0x10, 4) == OK);
    sim.core[0].halted = false;
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_BOOTROM);
    CHECK(!b.halted);
}

static void test_release(void) {
    start();
    CHECK(read_mem(0x10, 4) == OK);
    af_bootrom_release(&b);
    CHECK(!b.connected && !b.halted);
    unsigned resets = sim.state_reset_flags;
    sim.state_reset_flags = 0;
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_BOOTROM);
    CHECK(read_mem(0x10, 4) == OK);
    CHECK(sim.state_reset_flags == resets);
}

// ---------------------------------------------------------------------------
// Packet checks
// ---------------------------------------------------------------------------

static void test_reply_status(void) {
    start();
    memset(reply, 0xAA, sizeof(reply));
    CHECK(cmd(0x06, 0, 0, 0, 0) == OK);
    CHECK(reply_len == AF_PICOBOOT_STATUS_LEN);
    CHECK(af_get32(reply) == 0xC0DE0006u);
    CHECK(reply[8] == 0x06);
    for (unsigned i = 9; i < AF_PICOBOOT_STATUS_LEN; i++) {
        CHECK(reply[i] == 0);
    }
}

static void test_unknown_commands(void) {
    start();
    packet(0x06, 0, 0, NULL, 0);
    af_put32(req, MAGIC + 1);
    CHECK(send() == AF_RELAY_OK && status() == UNKNOWN_CMD);
    CHECK(cmd(0x00, 0, 0, 0, 0) == UNKNOWN_CMD);
    // EXEC2, which the A4 bootrom doesn't have.
    CHECK(cmd(0x0E, 16, 0, 0, 0) == UNKNOWN_CMD);
    CHECK(cmd(0x86, 0, 0, 0, 0) == UNKNOWN_CMD);
    CHECK(cmd(0x02, 12, 0, 0, 0) == UNKNOWN_CMD);
    CHECK(cmd(0x08, 4, 0, 0, 0) == UNKNOWN_CMD);
    CHECK(cmd(0x09, 4, 0, 0, 0) == UNKNOWN_CMD);
    CHECK(reply_len == AF_PICOBOOT_STATUS_LEN);
    // None of them halts core 0.
    CHECK(!sim.core[0].halted);
    CHECK(sim.ncalls == 0);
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
    CHECK(cmd(0x0A, 8, 0, 0, 0) == INVALID_CMD_LENGTH);
    CHECK(cmd(0x8B, 8, 16, 1, 1) == INVALID_CMD_LENGTH);
    CHECK(cmd(0x8C, 8, 2, 0, 0) == INVALID_CMD_LENGTH);
    CHECK(cmd(0x0D, 4, 2, 0, 0) == INVALID_CMD_LENGTH);
    CHECK(!sim.core[0].halted);
}

static void test_transfer_lengths(void) {
    start();
    CHECK(cmd(0x01, 1, 4, 1, 0) == INVALID_TRANSFER_LENGTH);
    CHECK(cmd(0x03, 8, 4, FLASH, 0x1000) == INVALID_TRANSFER_LENGTH);
    CHECK(cmd(0x84, 8, 8, 0x10, 4) == INVALID_TRANSFER_LENGTH);
    CHECK(cmd(0x05, 8, 4, RAM, 8) == INVALID_TRANSFER_LENGTH);
    CHECK(cmd(0x06, 0, 1, 0, 0) == INVALID_TRANSFER_LENGTH);
    CHECK(get_info(1, 1, 0) == INVALID_TRANSFER_LENGTH);
    CHECK(get_info(1, 1, 2) == INVALID_TRANSFER_LENGTH);
    CHECK(get_info(1, 1, 18) == INVALID_TRANSFER_LENGTH);
    CHECK(get_info(1, 1, 260) == INVALID_TRANSFER_LENGTH);
    packet(0x8C, 5, 6, NULL, 0);
    af_put16(req + 18, 2);
    req[20] = 1;
    CHECK(send() == AF_RELAY_OK && status() == INVALID_TRANSFER_LENGTH);
    packet(0x8C, 5, 4, NULL, 0);
    af_put16(req + 18, 2);
    CHECK(send() == AF_RELAY_OK && status() == INVALID_TRANSFER_LENGTH);
    CHECK(!sim.core[0].halted);
    // REBOOT2 runs whatever its transfer length.
    packet(0x0A, 16, 4, NULL, 0);
    CHECK(send() == AF_RELAY_OK && status() == OK);
    CHECK(rebooting);
}

static void test_no_ops(void) {
    start();
    CHECK(cmd(0x01, 1, 0, 2, 0) == OK);
    CHECK(cmd(0x06, 0, 0, 0, 0) == OK);
    CHECK(cmd(0x07, 0, 0, 0, 0) == OK);
    CHECK(!sim.core[0].halted);
    CHECK(sim.ncalls == 0);
}

// ---------------------------------------------------------------------------
// Halting the bootloader
// ---------------------------------------------------------------------------

static void test_halt_sequence(void) {
    start();
    CHECK(read_mem(0x10, 4) == OK);
    CHECK(sim.core[0].halted);
    CHECK(sim.core[0].sau_ctrl == 0);
    CHECK(calls_to(SIM_FN_LOOKUP) == AF_FN_COUNT);
    CHECK(sim.state_reset_flags == 0x5);
    CHECK(sim.flash_serial);
    CHECK(sim.pt_loads == 1);
    CHECK(b.halted);
    // The breakpoint is in SRAM8.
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
    sim.core[0].never_halt = false;

    start();
    sim.missing_code = 'G' | ('U' << 8);
    packet(0x84, 8, 4, (const uint32_t[]){0x10, 4}, 2);
    CHECK(send() == AF_RELAY_FAILED);
    CHECK(!b.halted);

    start();
    sim.core[0].call_crash = true;
    packet(0x84, 8, 4, (const uint32_t[]){0x10, 4}, 2);
    CHECK(send() == AF_RELAY_FAILED);
}

// After a reset the next command halts core 0 again.
static void test_halt_again_after_reset(void) {
    start();
    CHECK(read_mem(0x10, 4) == OK);
    sim_boot(SIM_BOOT_BOOTSEL);
    unsigned lookups = calls_to(SIM_FN_LOOKUP);
    CHECK(read_mem(0x10, 4) == OK);
    CHECK(calls_to(SIM_FN_LOOKUP) == lookups + AF_FN_COUNT);

    // DHCSR can't be read.
    CHECK(read_mem(0x10, 4) == OK);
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
    CHECK(memcmp(data, "Mu\x02\x02", 4) == 0);
    CHECK(read_mem(0x11, 3) == OK);
    CHECK(memcmp(data, "u\x02\x02", 3) == 0);
    sim.rom[0x7DFF] = 0x5A;
    CHECK(read_mem(0x7DFC, 4) == OK);
    CHECK(data[3] == 0x5A);
    CHECK(read_mem(0x7DFD, 4) == INVALID_ADDRESS);
    CHECK(reply_len == AF_PICOBOOT_STATUS_LEN);
    CHECK(read_mem(0x7E00, 0) == OK);
    CHECK(read_mem(0x7E01, 0) == INVALID_ADDRESS);
}

static void test_read_long(void) {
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
}

static void test_write_ram(void) {
    start();
    const uint8_t bytes[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
    CHECK(write_mem(RAM + 3, bytes, sizeof(bytes)) == OK);
    CHECK(reply_len == AF_PICOBOOT_STATUS_LEN);
    CHECK(memcmp(&sim.ram[3], bytes, sizeof(bytes)) == 0);
    CHECK(sim.ram[2] == 0 && sim.ram[14] == 0);
    CHECK(write_mem(RAM + 0x100, bytes, 8) == OK);
    CHECK(write_mem(RAM + 0x201, bytes, 0) == OK);
    CHECK(memcmp(&sim.ram[0x100], bytes, 8) == 0);
    CHECK(read_mem(RAM + 3, sizeof(bytes)) == OK);
    CHECK(memcmp(data, bytes, sizeof(bytes)) == 0);
}

static void test_ram_addresses(void) {
    start();
    const uint8_t bytes[4] = {0};
    // Airfrog's work area, SRAM8 and SRAM9.
    CHECK(write_mem(AF_BOOTROM_WORK, bytes, 4) == INVALID_ADDRESS);
    CHECK(write_mem(AF_BOOTROM_WORK - 2, bytes, 4) == INVALID_ADDRESS);
    CHECK(write_mem(AF_BOOTROM_WORK + AF_BOOTROM_WORK_SIZE - 1, bytes, 1) ==
          INVALID_ADDRESS);
    CHECK(read_mem(AF_BOOTROM_WORK, 4) == OK);
    // The end of SRAM.
    CHECK(read_mem(0x20081FFC, 4) == OK);
    CHECK(read_mem(0x20082000, 1) == INVALID_ADDRESS);
    CHECK(read_mem(0x20081FFE, 4) == INVALID_ADDRESS);
    CHECK(read_mem(0x20082000, 4) == INVALID_ADDRESS);
    CHECK(read_mem(0x1FFFFFFC, 4) == INVALID_ADDRESS);
    // Peripherals aren't memory.
    CHECK(write_mem(0x40000000, bytes, 4) == INVALID_ADDRESS);
    CHECK(write_mem(0x00000100, bytes, 4) == INVALID_ADDRESS);
}

// SRAM the simulated target doesn't have faults, as a failed access would.
static void test_ram_fault(void) {
    start();
    const uint8_t bytes[4] = {0};
    packet(0x84, 8, 4, (const uint32_t[]){0x13FFC000, 4}, 2);
    CHECK(send() == AF_RELAY_FAILED);
    CHECK(!b.connected);
    start();
    memcpy(req + AF_PICOBOOT_PACKET_LEN, bytes, 4);
    packet(0x05, 8, 4, (const uint32_t[]){0x20040000, 4}, 2);
    CHECK(send() == AF_RELAY_FAILED);
    start();
    packet(0x05, 8, 3, (const uint32_t[]){0x20040001, 3}, 2);
    CHECK(send() == AF_RELAY_FAILED);
    start();
    packet(0x05, 8, 2, (const uint32_t[]){0x2003FFFC, 2}, 2);
    CHECK(send() == AF_RELAY_FAILED);
    // A write that ends where the work area starts is allowed.
    start();
    packet(0x05, 8, 4, (const uint32_t[]){AF_BOOTROM_WORK - 4, 4}, 2);
    CHECK(send() == AF_RELAY_FAILED);
}

// ---------------------------------------------------------------------------
// Flash
// ---------------------------------------------------------------------------

static void test_flash_erase(void) {
    start();
    memset(sim.flash, 0, SIM_FLASH_SIZE);
    CHECK(erase(FLASH + 0xE000, 0x12000) == OK);
    CHECK(calls_to(SIM_FN_FLASH_OP) == 2);
    unsigned last = sim.ncalls - 1;
    CHECK(sim.calls[last].r[1] == FLASH + 0x10000);
    CHECK(sim.calls[last].r[2] == 0x10000);
    CHECK(sim.calls[last - 1].r[2] == 0x2000);
    // Bootloader permissions, erase.
    CHECK(sim.flash_op_flags == 0x300);
    CHECK(sim.flash[0xDFFF] == 0 && sim.flash[0xE000] == 0xFF);
    CHECK(sim.flash[0x1FFFF] == 0xFF && sim.flash[0x20000] == 0);
    CHECK(erase(FLASH, 0) == OK);
}

static void test_flash_erase_checks(void) {
    start();
    CHECK(erase(FLASH + 0x800, 0x1000) == BAD_ALIGNMENT);
    CHECK(erase(FLASH, 0x800) == BAD_ALIGNMENT);
    CHECK(erase(FLASH - 0x1000, 0x1000) == INVALID_ADDRESS);
    CHECK(erase(FLASH + 0x1FFF000, 0x2000) == INVALID_ADDRESS);
    CHECK(calls_to(SIM_FN_FLASH_OP) == 0);
    // The window ends at 32 MB, past the simulated flash.
    CHECK(erase(FLASH + 0x1FFF000, 0x1000) == INVALID_ADDRESS);
    CHECK(calls_to(SIM_FN_FLASH_OP) == 1);
    // A block part way fails and the rest isn't erased.
    memset(sim.flash, 0, SIM_FLASH_SIZE);
    sim.flash_protect = 0x10000;
    unsigned calls = calls_to(SIM_FN_FLASH_OP);
    CHECK(erase(FLASH + 0xF000, 0x12000) == NOT_PERMITTED);
    CHECK(calls_to(SIM_FN_FLASH_OP) == calls + 2);
    CHECK(sim.flash[0xF000] == 0xFF && sim.flash[0x10000] == 0);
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
}

static void test_flash_write_and_read(void) {
    static uint8_t bytes[300];
    start();
    for (unsigned i = 0; i < sizeof(bytes); i++) {
        bytes[i] = (uint8_t)(i + 1);
    }
    CHECK(write_mem(FLASH + 0x100, bytes, sizeof(bytes)) == OK);
    CHECK(sim.flash_op_flags == 0x10300);
    CHECK(sim.calls[sim.ncalls - 1].r[2] == 512);
    CHECK(memcmp(&sim.flash[0x100], bytes, sizeof(bytes)) == 0);
    // The rest of the last page is zero-filled.
    CHECK(sim.flash[0x100 + 300] == 0 && sim.flash[0x2FF] == 0);
    CHECK(sim.flash[0x300] == 0xFF);
    CHECK(read_mem(FLASH + 0x100, sizeof(bytes)) == OK);
    CHECK(sim.flash_op_flags == 0x20300);
    CHECK(reply_len == AF_PICOBOOT_STATUS_LEN + sizeof(bytes));
    CHECK(memcmp(data, bytes, sizeof(bytes)) == 0);
    CHECK(read_mem(FLASH, 0) == OK);
}

static void test_flash_checks(void) {
    static uint8_t bytes[4];
    start();
    CHECK(write_mem(FLASH + 0x80, bytes, 4) == BAD_ALIGNMENT);
    CHECK(read_mem(FLASH + 0x80, 4) == BAD_ALIGNMENT);
    CHECK(read_mem(FLASH + 0x2000000, 4) == INVALID_ADDRESS);
    CHECK(calls_to(SIM_FN_FLASH_OP) == 0);
    sim.flash_protect = 0;
    CHECK(write_mem(FLASH, bytes, 4) == NOT_PERMITTED);
    CHECK(read_mem(FLASH + SIM_FLASH_SIZE, 4) == INVALID_ADDRESS);
}

static void test_flash_write_fails(void) {
    static uint8_t bytes[4];
    start();
    CHECK(read_mem(0x10, 4) == OK);
    sim.disconnected = true;
    packet(0x05, 8, 4, (const uint32_t[]){FLASH, 4}, 2);
    memcpy(req + AF_PICOBOOT_PACKET_LEN, bytes, 4);
    sim.core[0].halted = true;
    CHECK(send() == AF_RELAY_FAILED);
    start();
    CHECK(read_mem(0x10, 4) == OK);
    sim.core[0].call_crash = true;
    packet(0x84, 8, 4, (const uint32_t[]){FLASH, 4}, 2);
    CHECK(send() == AF_RELAY_FAILED);
}

// The read back of the flash data faults.
static void test_flash_read_fault(void) {
    start();
    sim.fault_addr = AF_BOOTROM_WORK + 8;
    packet(0x84, 8, 1024, (const uint32_t[]){FLASH, 1024}, 2);
    CHECK(send() == AF_RELAY_FAILED);
    CHECK(!b.connected);
}

// Loading the data to program faults.
static void test_flash_load_fault(void) {
    static uint8_t bytes[4];
    start();
    sim.fault_addr = AF_BOOTROM_WORK + 8;
    packet(0x05, 8, 4, (const uint32_t[]){FLASH, 4}, 2);
    memcpy(req + AF_PICOBOOT_PACKET_LEN, bytes, 4);
    CHECK(send() == AF_RELAY_FAILED);
    CHECK(!b.connected);
}

// ---------------------------------------------------------------------------
// OTP
// ---------------------------------------------------------------------------

static void test_otp(void) {
    start();
    const uint8_t ecc[6] = {0x34, 0x12, 0x78, 0x56, 0xBC, 0x9A};
    CHECK(otp(0x0D, 0x10, 3, true, ecc) == OK);
    CHECK(reply_len == AF_PICOBOOT_STATUS_LEN);
    CHECK(sim.otp[0x10] == 0x1234 && sim.otp[0x12] == 0x9ABC);
    CHECK(otp(0x8C, 0x10, 3, true, NULL) == OK);
    CHECK(reply_len == AF_PICOBOOT_STATUS_LEN + 6);
    CHECK(memcmp(data, ecc, 6) == 0);
    const uint8_t raw[8] = {0x01, 0x02, 0x83, 0x00, 0xFF, 0xFF, 0xFF, 0x00};
    CHECK(otp(0x0D, 0x20, 2, false, raw) == OK);
    CHECK(sim.otp[0x20] == 0x830201 && sim.otp[0x21] == 0xFFFFFF);
    CHECK(otp(0x8C, 0x20, 2, false, NULL) == OK);
    CHECK(memcmp(data, raw, 8) == 0);
    CHECK(otp(0x8C, 0x10, 1, true, NULL) == OK);
    CHECK(reply_len == AF_PICOBOOT_STATUS_LEN + 2);
}

static void test_otp_errors(void) {
    start();
    const uint8_t clear[2] = {0, 0};
    sim.otp[5] = 1;
    CHECK(otp(0x0D, 5, 1, true, clear) == UNSUPPORTED_MODIFICATION);
    CHECK(otp(0x8C, 4095, 2, false, NULL) == INVALID_ARG);
    sim.otp_locked_row = 0x100;
    CHECK(otp(0x8C, 0xFF, 2, true, NULL) == NOT_PERMITTED);
    CHECK(reply_len == AF_PICOBOOT_STATUS_LEN);
    sim.core[0].call_crash = true;
    packet(0x8C, 5, 2, NULL, 0);
    af_put16(req + 18, 1);
    req[20] = 1;
    CHECK(send() == AF_RELAY_FAILED);
    CHECK(!b.connected);
}

// Loading the rows to write, and reading back the rows read, fault.
static void test_otp_fault(void) {
    const uint8_t ecc[2] = {1, 0};
    start();
    sim.fault_addr = AF_BOOTROM_WORK + 8;
    memset(req, 0, sizeof(req));
    packet(0x0D, 5, 2, NULL, 0);
    af_put16(req + 16, 0x100);
    af_put16(req + 18, 1);
    req[20] = 1;
    memcpy(req + AF_PICOBOOT_PACKET_LEN, ecc, 2);
    CHECK(send() == AF_RELAY_FAILED);
    CHECK(sim.otp[0x100] == 0);

    start();
    sim.fault_addr = AF_BOOTROM_WORK + 8;
    packet(0x8C, 5, 2, NULL, 0);
    af_put16(req + 18, 1);
    req[20] = 1;
    CHECK(send() == AF_RELAY_FAILED);
    CHECK(calls_to(SIM_FN_OTP_ACCESS) == 1);
}

// ---------------------------------------------------------------------------
// GET_INFO
// ---------------------------------------------------------------------------

static void test_info_sys(void) {
    start();
    memset(data, 0xAA, 64);
    CHECK(get_info(1, 0x1, 32) == OK);
    CHECK(reply_len == AF_PICOBOOT_STATUS_LEN + 32);
    CHECK(word(0) == 4 && word(1) == 1);
    CHECK(word(2) == sim.chip_info[0] && word(3) == sim.chip_info[1]);
    CHECK(word(4) == sim.chip_info[2]);
    CHECK(word(5) == 0 && word(7) == 0);
    CHECK(sim.calls[sim.ncalls - 1].r[1] == 7);
    // Only the words the transfer holds.
    CHECK(get_info(1, 0x41, 256) == OK);
    CHECK(word(0) == 8 && word(1) == 0x41);
    CHECK(word(5) == sim.boot_info[0]);
    CHECK(get_info(1, 0x1, 8) == BUFFER_TOO_SMALL);
    CHECK(reply_len == AF_PICOBOOT_STATUS_LEN);
    // A count past the transfer reads only what fits.
    sim.pt_info_error = 100;
    memset(&sim.scratch[8], 0x77, 64);
    CHECK(get_info(2, 1, 12) == OK);
    CHECK(word(0) == 100 && word(1) == 0x77777777u && word(2) == 0x77777777u);
    CHECK(reply_len == AF_PICOBOOT_STATUS_LEN + 12);
}

static void test_info_partition(void) {
    start();
    CHECK(get_info(2, 0x1, 32) == OK);
    CHECK(word(0) == 4 && word(1) == 1 && word(2) == 0);
    CHECK(word(3) == sim.pt_unpartitioned[0]);
    CHECK(word(4) == sim.pt_unpartitioned[1]);
    sim.pt_loaded = false;
    CHECK(get_info(2, 0x1, 32) == PRECONDITION_NOT_MET);
}

// A changed flash reloads the partition table before PARTITION and
// UF2_TARGET_PARTITION.
static void test_info_reload(void) {
    start();
    unsigned loads = sim.pt_loads;
    CHECK(get_info(2, 0x1, 32) == OK);
    CHECK(sim.pt_loads == loads + 1);
    CHECK(erase(FLASH, 0x1000) == OK);
    CHECK(get_info(1, 0x1, 32) == OK);
    CHECK(sim.pt_loads == loads + 1);
    CHECK(get_info(3, 0xE48BFF59, 16) == OK);
    CHECK(sim.pt_loads == loads + 2);
    CHECK(get_info(2, 0x1, 32) == OK);
    CHECK(sim.pt_loads == loads + 2);
    const uint8_t bytes[4] = {0};
    CHECK(write_mem(FLASH, bytes, 4) == OK);
    CHECK(get_info(2, 0x1, 32) == OK);
    CHECK(sim.pt_loads == loads + 3);

    CHECK(erase(FLASH, 0x1000) == OK);
    sim.core[0].call_crash = true;
    packet(0x8B, 16, 32, (const uint32_t[]){2, 1}, 2);
    CHECK(send() == AF_RELAY_FAILED);
}

static void test_info_uf2(void) {
    start();
    memset(data, 0xAA, 64);
    CHECK(get_info(3, 0xE48BFF59, 32) == OK);
    CHECK(word(0) == 3 && word(1) == 0xFFFFFFFFu);
    CHECK(word(2) == 0 && word(3) == 0 && word(7) == 0);
    unsigned last = sim.ncalls - 1;
    CHECK(sim.calls[last].r[2] == 0xE48BFF59);
    CHECK(sim.calls[last].r[1] == 3064);
    sim.uf2_target = 2;
    sim.uf2_partition[0] = 0x1111;
    sim.uf2_partition[1] = 0x2222;
    CHECK(get_info(3, 0, 16) == OK);
    CHECK(word(0) == 3 && word(1) == 2);
    CHECK(word(2) == 0x1111 && word(3) == 0x2222);
    CHECK(get_info(3, 0, 4) == OK);
    CHECK(reply_len == AF_PICOBOOT_STATUS_LEN + 4);
    sim.uf2_target = -12;
    CHECK(get_info(3, 0, 16) == INVALID_STATE);
    sim.pt_loaded = false;
    CHECK(get_info(3, 0, 16) == PRECONDITION_NOT_MET);
}

static void test_info_other(void) {
    start();
    memset(data, 0xAA, 64);
    CHECK(get_info(4, 0, 20) == OK);
    CHECK(word(0) == 4 && word(1) == 0 && word(4) == 0);
    CHECK(get_info(5, 0, 20) == INVALID_ARG);
    CHECK(get_info(0, 0, 20) == INVALID_ARG);
}

static void test_info_fault(void) {
    start();
    CHECK(read_mem(0x10, 4) == OK);
    sim.core[0].call_crash = true;
    packet(0x8B, 16, 32, (const uint32_t[]){1, 1}, 2);
    CHECK(send() == AF_RELAY_FAILED);
    start();
    CHECK(read_mem(0x10, 4) == OK);
    sim.core[0].call_crash = true;
    packet(0x8B, 16, 32, (const uint32_t[]){3, 0}, 2);
    CHECK(send() == AF_RELAY_FAILED);
}

// The read back of the info words faults.
static void test_info_read_fault(void) {
    start();
    sim.fault_addr = AF_BOOTROM_WORK + 8;
    packet(0x8B, 16, 32, (const uint32_t[]){1, 1}, 2);
    CHECK(send() == AF_RELAY_FAILED);
    CHECK(calls_to(SIM_FN_SYS_INFO) == 1);
    start();
    sim.uf2_target = 1;
    sim.fault_addr = AF_BOOTROM_WORK + 8;
    packet(0x8B, 16, 16, (const uint32_t[]){3, 0}, 2);
    CHECK(send() == AF_RELAY_FAILED);
}

// ---------------------------------------------------------------------------
// REBOOT2
// ---------------------------------------------------------------------------

// Writes an image's block where the bootrom looks for one.
static void flash_image(void) {
    static const uint8_t block[] = {0xD3, 0xDE, 0xFF, 0xFF, 0x42, 0x01, 0x01, 0x00,
                                    0x79, 0x35, 0x12, 0xAB};
    memcpy(&sim.flash[0x1C0], block, sizeof(block));
}

static void test_reboot_normal(void) {
    start();
    flash_image();
    CHECK(reboot2(0x100, 10, 0) == OK);
    CHECK(rebooting);
    CHECK(sim.reboot_args[0] == 0);
    CHECK(sim.reboot_args[1] == 10);
    CHECK(sim.reboots == 1);
    CHECK(sim.boot == SIM_BOOT_FLASH);
    CHECK(!b.connected && !b.halted);
    // DHCSR's C_DEBUGEN and C_MASKINTS are clear after the reset.
    CHECK((sim.core[0].c & 0x9u) == 0);
    CHECK(sim.core[0].violations == 0);
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_RESET);
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_OTHER);
}

// Without an image a normal reboot falls back to the bootloader.
static void test_reboot_erased(void) {
    start();
    CHECK(reboot2(0, 10, 0) == OK);
    CHECK(rebooting);
    CHECK(sim.boot == SIM_BOOT_BOOTSEL);
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_RESET);
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_BOOTROM);
}

static void test_reboot_bootsel(void) {
    start();
    CHECK(reboot2(0x2, 0, 0x1) == OK);
    CHECK(rebooting);
    // A delay of 0 becomes 1 ms.
    CHECK(sim.reboot_args[1] == 1);
    CHECK(sim.reboot_args[2] == 0x1);
    CHECK(sim.boot == SIM_BOOT_BOOTSEL);
    CHECK((sim.core[0].c & 0x9u) == 0);
    CHECK(sim.core[0].violations == 0);
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_RESET);
    CHECK(af_bootrom_probe(&b, &sim.port) == AF_CORE0_BOOTROM);
}

static void test_reboot_refused(void) {
    start();
    CHECK(reboot2(0xD, 10, 0x20000001) == NOT_PERMITTED);
    CHECK(!rebooting);
    CHECK(reboot2(0x22, 10, 0) == NOT_PERMITTED);
    CHECK(!sim.core[0].halted);
    // The bootrom fails an unknown type, which nsboot reports as
    // NOT_PERMITTED.
    CHECK(reboot2(0x7, 10, 0) == NOT_PERMITTED);
    CHECK(!rebooting);
    CHECK(sim.reboots == 0);
}

static void test_reboot_fails(void) {
    start();
    sim.core[0].never_halt = true;
    packet(0x0A, 16, 0, (const uint32_t[]){0, 10, 0, 0}, 4);
    CHECK(send() == AF_RELAY_FAILED);
    CHECK(!rebooting);
    start();
    CHECK(read_mem(0x10, 4) == OK);
    sim.core[0].call_crash = true;
    packet(0x0A, 16, 0, (const uint32_t[]){0, 10, 0, 0}, 4);
    CHECK(send() == AF_RELAY_FAILED);
}

// A status for each bootrom return code.
static void test_status_mapping(void) {
    static const struct {
        int32_t ret;
        uint32_t status;
    } map[] = {
        {-1, UNKNOWN_ERROR},
        {-3, UNKNOWN_ERROR},
        {-4, NOT_PERMITTED},
        {-5, INVALID_ARG},
        {-6, UNKNOWN_ERROR},
        {-9, UNKNOWN_ERROR},
        {-10, INVALID_ADDRESS},
        {-11, BAD_ALIGNMENT},
        {-12, INVALID_STATE},
        {-13, BUFFER_TOO_SMALL},
        {-14, PRECONDITION_NOT_MET},
        {-15, MODIFIED_DATA},
        {-16, INVALID_DATA},
        {-17, NOT_FOUND},
        {-18, UNSUPPORTED_MODIFICATION},
        {-19, INVALID_STATE},
        {-20, UNKNOWN_ERROR},
    };
    start();
    for (unsigned i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        sim.pt_info_error = map[i].ret;
        CHECK(get_info(2, 1, 32) == map[i].status);
        CHECK(reply_len == AF_PICOBOOT_STATUS_LEN);
    }
}

// Each call of the halt sequence fails.
static void test_setup_calls_fail(void) {
    static const uint32_t fns[] = {SIM_FN_STATE_RESET, SIM_FN_CONNECT,
                                   SIM_FN_EXIT_XIP, SIM_FN_LOAD_PT};
    for (unsigned i = 0; i < sizeof(fns) / sizeof(fns[0]); i++) {
        start();
        sim.crash_fn = fns[i];
        packet(0x84, 8, 4, (const uint32_t[]){0x10, 4}, 2);
        CHECK(send() == AF_RELAY_FAILED);
        CHECK(!b.halted && !b.connected);
    }
}

int main(void) {
    RUN(test_probe);
    RUN(test_probe_locked);
    RUN(test_probe_halted);
    RUN(test_release);
    RUN(test_reply_status);
    RUN(test_unknown_commands);
    RUN(test_command_lengths);
    RUN(test_transfer_lengths);
    RUN(test_no_ops);
    RUN(test_halt_sequence);
    RUN(test_halt_fails);
    RUN(test_halt_again_after_reset);
    RUN(test_read_rom);
    RUN(test_read_long);
    RUN(test_write_ram);
    RUN(test_ram_addresses);
    RUN(test_ram_fault);
    RUN(test_flash_erase);
    RUN(test_flash_erase_checks);
    RUN(test_flash_erase_cancelled);
    RUN(test_flash_erase_fails);
    RUN(test_flash_write_and_read);
    RUN(test_flash_checks);
    RUN(test_flash_write_fails);
    RUN(test_flash_read_fault);
    RUN(test_flash_load_fault);
    RUN(test_otp);
    RUN(test_otp_errors);
    RUN(test_otp_fault);
    RUN(test_info_sys);
    RUN(test_info_partition);
    RUN(test_info_reload);
    RUN(test_info_uf2);
    RUN(test_info_other);
    RUN(test_info_fault);
    RUN(test_info_read_fault);
    RUN(test_reboot_normal);
    RUN(test_reboot_erased);
    RUN(test_reboot_bootsel);
    RUN(test_reboot_refused);
    RUN(test_reboot_fails);
    RUN(test_status_mapping);
    RUN(test_setup_calls_fail);
    printf("%d checks, %d failed\n", checks, failures);
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
