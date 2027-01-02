// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Host tests of components/protocol's I2C relay, against test/model.c.

#include <string.h>

#include "check.h"
#include "model.h"
#include "proto.h"
#include "relay.h"

static model_t m;
static af_bus_t bus, swapped_bus;
static uint8_t reply[AF_PICOBOOT_STATUS_LEN + AF_MAX_TRANSFER];
static uint8_t req[32 + AF_MAX_TRANSFER];

// r is the response length, 2 bytes, then the frame.
static af_relay_t rbcp(const uint8_t *r, size_t len, size_t *n) {
    return af_relay_rbcp(&bus, r + 2, len - 2, af_get16(r), reply, n);
}

static void relay_init(void) {
    model_init(&m);
    model_bus(&m, &bus, false);
    model_bus(&m, &swapped_bus, true);
}

static void test_identify_and_find(void) {
    relay_init();
    CHECK(af_identify(&bus));
    CHECK(!af_identify(&swapped_bus));
    const af_bus_t *ab[2] = {&bus, &swapped_bus};
    const af_bus_t *ba[2] = {&swapped_bus, &bus};
    CHECK(af_find(ab, 2, 0) == 0);
    CHECK(af_find(ab, 2, 1) == 0);
    CHECK(af_find(ba, 2, 0) == 1);
    CHECK(af_find(ba, 2, 1) == 1);
    m.present = false;
    CHECK(af_find(ab, 2, 0) == -1);
}

static void test_identity(void) {
    relay_init();
    CHECK(af_identity(&bus) == AF_IDENTITY_MATCH);
    CHECK(af_identity(&swapped_bus) == AF_IDENTITY_NONE);
    m.identity[5] = 2;
    CHECK(af_identity(&bus) == AF_IDENTITY_OTHER);
    CHECK(!af_identify(&bus));
}

static void test_picoboot_read(void) {
    relay_init();
    model_packet(req, 7, PB_READ, 100, 1000, 0);
    size_t n;
    CHECK(af_relay_picoboot(&bus, req, 32, reply, &n) == AF_RELAY_OK);
    CHECK(n == 16 + 1000);
    CHECK(af_get32(reply) == 7 && af_get32(reply + 4) == PB_OK);
    CHECK(reply[8] == PB_READ && reply[9] == 0);
    CHECK(memcmp(reply + 16, m.mem + 100, 1000) == 0);
    CHECK(m.longest_data == AF_DATA_CHUNK);
    CHECK(m.resets == 0);
}

static void test_picoboot_write(void) {
    relay_init();
    model_packet(req, 8, PB_WRITE, 4096, AF_MAX_TRANSFER, 0);
    for (size_t i = 0; i < AF_MAX_TRANSFER; i++) {
        req[32 + i] = (uint8_t)(i * 7);
    }
    size_t n;
    // OUT data isn't written to the reply.
    uint8_t status[AF_PICOBOOT_STATUS_LEN];
    CHECK(af_relay_picoboot(&bus, req, 32 + AF_MAX_TRANSFER, status, &n) ==
          AF_RELAY_OK);
    CHECK(n == 16);
    CHECK(af_get32(status + 4) == PB_OK);
    CHECK(memcmp(m.mem + 4096, req + 32, 4096) == 0);
}

static void test_picoboot_busy_command(void) {
    relay_init();
    m.busy_polls = 50;
    model_packet(req, 9, PB_FLASH_ERASE, 0, 0, 4096);
    size_t n;
    CHECK(af_relay_picoboot(&bus, req, 32, reply, &n) == AF_RELAY_OK);
    CHECK(n == 16 && af_get32(reply + 4) == PB_OK && reply[9] == 0);
    CHECK(m.mem[0] == 0xFF && m.mem[4095] == 0xFF);
    CHECK(m.now == 50);
}

static void test_picoboot_failed_command(void) {
    relay_init();
    model_packet(req, 10, PB_READ, MODEL_MEM - 4, 16, 0);
    size_t n;
    CHECK(af_relay_picoboot(&bus, req, 32, reply, &n) == AF_RELAY_OK);
    CHECK(n == 16);
    CHECK(af_get32(reply + 4) == PB_INVALID_ADDRESS);

    model_packet(req, 11, 0x0B, 0, 0, 0);
    CHECK(af_relay_picoboot(&bus, req, 32, reply, &n) == AF_RELAY_OK);
    CHECK(n == 16 && af_get32(reply + 4) == PB_UNKNOWN_CMD);
}

// A command may stay in progress for any time while One ROM answers.
static void test_picoboot_long_command(void) {
    relay_init();
    m.busy_polls = 10 * 60 * 1000;
    model_packet(req, 12, PB_FLASH_ERASE, 0, 0, 16);
    size_t n;
    CHECK(af_relay_picoboot(&bus, req, 32, reply, &n) == AF_RELAY_OK);
    CHECK(n == 16 && af_get32(reply + 4) == PB_OK);
    CHECK(m.now == 10 * 60 * 1000 && m.resets == 0);
}

// One ROM holds the bus while Airfrog polls the command status. Airfrog
// recovers the bus, resets the PICOBOOT interface and continues.
static void test_picoboot_bus_held(void) {
    relay_init();
    m.hold_from = 1;
    model_packet(req, 21, PB_FLASH_ERASE, 0, 0, 16);
    size_t n;
    CHECK(af_relay_picoboot(&bus, req, 32, reply, &n) == AF_RELAY_FAILED);
    CHECK(m.now == m.hold_ms);
    CHECK(m.recoveries == 1 && m.resets == 1);
    model_packet(req, 22, PB_READ, 0, 8, 0);
    CHECK(af_relay_picoboot(&bus, req, 32, reply, &n) == AF_RELAY_OK);
    CHECK(n == 24 && af_get32(reply) == 22);

    // Held at the command packet. The reset after it requires the bus
    // recovered.
    relay_init();
    m.hold_from = 0;
    model_packet(req, 24, PB_FLASH_ERASE, 0, 0, 16);
    CHECK(af_relay_picoboot(&bus, req, 32, reply, &n) == AF_RELAY_FAILED);
    CHECK(m.recoveries == 1 && m.resets == 1);

    // Held during data.
    relay_init();
    m.hold_from = 2;
    model_packet(req, 23, PB_READ, 0, 1024, 0);
    CHECK(af_relay_picoboot(&bus, req, 32, reply, &n) == AF_RELAY_FAILED);
    CHECK(m.recoveries == 1 && m.resets == 1);

    // A failed identity read recovers the bus too.
    relay_init();
    m.hold_from = 0;
    CHECK(!af_identify(&bus));
    CHECK(m.recoveries == 1 && af_identify(&bus));
}

static void test_picoboot_transfer_fails(void) {
    relay_init();
    // The packet and two data chunks, then everything fails. Data isn't
    // read again.
    m.fail_from = 3;
    model_packet(req, 13, PB_READ, 0, 1024, 0);
    size_t n;
    CHECK(af_relay_picoboot(&bus, req, 32, reply, &n) == AF_RELAY_FAILED);
    CHECK(m.transactions == 5);
    CHECK(m.ptr == AF_PTR_PB_DATA);

    // The reset after a failure reaches One ROM when the bus recovers.
    relay_init();
    m.fail_from = 1;
    model_packet(req, 14, PB_WRITE, 0, 16, 0);
    CHECK(af_relay_picoboot(&bus, req, 48, reply, &n) == AF_RELAY_FAILED);
    m.fail_from = -1;
    CHECK(af_relay_picoboot_reset(&bus) == AF_RELAY_OK);
    CHECK(m.resets == 1);
}

// Status reads that fail for under AF_SILENT_MS are read again.
static void test_picoboot_status_silent(void) {
    // 3 s, from the protocol document.
    relay_init();
    m.fail_from = 1;
    m.fail_count = 2999;
    model_packet(req, 19, PB_FLASH_ERASE, 0, 0, 16);
    size_t n;
    CHECK(af_relay_picoboot(&bus, req, 32, reply, &n) == AF_RELAY_OK);
    CHECK(n == 16 && af_get32(reply) == 19 && m.resets == 0);
    CHECK(m.now == 2999);
    CHECK(m.recoveries == 2999);

    // AF_SILENT_MS without an answer fails.
    relay_init();
    m.fail_from = 1;
    m.fail_count = AF_SILENT_MS + 1;
    CHECK(af_relay_picoboot(&bus, req, 32, reply, &n) == AF_RELAY_FAILED);
    CHECK(m.now == AF_SILENT_MS);

    // The time counts from the last answer, not the command's start.
    relay_init();
    m.busy_polls = 2000;
    m.fail_from = 1500;
    m.fail_count = AF_SILENT_MS - 100;
    CHECK(af_relay_picoboot(&bus, req, 32, reply, &n) == AF_RELAY_OK);
    CHECK(m.now > AF_SILENT_MS);
}

// One ROM discards a packet while a command is in progress.
static void test_picoboot_packet_discarded(void) {
    relay_init();
    m.status[9] = 1;
    af_put32(m.status, 5);
    model_packet(req, 25, PB_FLASH_ERASE, 0, 0, 16);
    size_t n;
    CHECK(af_relay_picoboot(&bus, req, 32, reply, &n) == AF_RELAY_FAILED);
    CHECK(m.resets == 1 && m.now == 0);
    CHECK(af_relay_picoboot(&bus, req, 32, reply, &n) == AF_RELAY_OK);
}

// A command packet that fails isn't written again.
static void test_picoboot_packet_fails(void) {
    relay_init();
    m.fail_from = 0;
    m.fail_count = 1;
    model_packet(req, 20, PB_FLASH_ERASE, 0, 0, 16);
    size_t n;
    CHECK(af_relay_picoboot(&bus, req, 32, reply, &n) == AF_RELAY_FAILED);
    CHECK(m.transactions == 2 && m.resets == 1);
}

static void test_picoboot_cancelled(void) {
    relay_init();
    m.busy_polls = 1000;
    m.cancel_at_poll = true;
    model_packet(req, 15, PB_FLASH_ERASE, 0, 0, 16);
    size_t n;
    CHECK(af_relay_picoboot(&bus, req, 32, reply, &n) == AF_RELAY_CANCELLED);
    CHECK(m.resets == 1 && m.ptr == AF_PTR_PB_RESET);

    // Cancelled before the data.
    relay_init();
    m.cancelled = true;
    model_packet(req, 16, PB_READ, 0, 64, 0);
    CHECK(af_relay_picoboot(&bus, req, 32, reply, &n) == AF_RELAY_CANCELLED);
    CHECK(m.resets == 1);
}

static void test_picoboot_reset(void) {
    relay_init();
    CHECK(af_relay_picoboot_reset(&bus) == AF_RELAY_OK);
    CHECK(m.resets == 1);
    m.present = false;
    CHECK(af_relay_picoboot_reset(&bus) == AF_RELAY_FAILED);
}

// A command after a reset in the middle of the last one's data.
static void test_picoboot_after_reset(void) {
    relay_init();
    m.fail_from = 2;
    model_packet(req, 17, PB_READ, 0, 1024, 0);
    size_t n;
    CHECK(af_relay_picoboot(&bus, req, 32, reply, &n) == AF_RELAY_FAILED);
    m.fail_from = -1;
    af_relay_picoboot_reset(&bus);
    model_packet(req, 18, PB_READ, 8, 8, 0);
    CHECK(af_relay_picoboot(&bus, req, 32, reply, &n) == AF_RELAY_OK);
    CHECK(n == 24 && af_get32(reply) == 18 && memcmp(reply + 16, m.mem + 8, 8) == 0);
}

static void test_rbcp_nop(void) {
    relay_init();
    m.busy_polls = 3;
    uint8_t r[] = {16, 0, 0x00, 0x00};
    size_t n;
    CHECK(rbcp(r, sizeof(r), &n) == AF_RELAY_OK);
    CHECK(n == 8 + 16);
    CHECK(reply[2] == 1 && reply[4] == 0x01 && reply[5] == 0x01);
    CHECK(reply[8] == 0xA8 && reply[23] == 0xB7);
    CHECK(m.rbcp_frames == 1);
}

static void test_rbcp_failed_and_long(void) {
    relay_init();
    uint8_t r[] = {0, 1, 0x01, 0x02, 0x03};
    af_put16(r, 100);
    size_t n;
    CHECK(rbcp(r, sizeof(r), &n) == AF_RELAY_OK);
    CHECK(n == 108);
    CHECK(reply[0] == 0x01 && reply[1] == 0x02 && reply[5] == 0xFE);
    // Past One ROM's 64-byte region.
    CHECK(reply[63] == 0xDF && reply[64] == 0 && reply[107] == 0);
}

static void test_rbcp_waits_for_last(void) {
    relay_init();
    // A frame from before Airfrog started is still processing.
    m.hdr[4] = 0xFE;
    m.rbcp_ok = true;
    m.rbcp_polls_left = 5;
    uint8_t r[] = {0, 0, 0x00, 0x00};
    size_t n;
    CHECK(rbcp(r, sizeof(r), &n) == AF_RELAY_OK);
    CHECK(m.rbcp_frames == 1 && reply[2] == 1);
}

// One ROM discards the frame. The header keeps the last command's token.
static void test_rbcp_discarded(void) {
    relay_init();
    m.discard_frames = 1;
    m.busy_polls = 2;
    uint8_t r[] = {8, 0, 0x00, 0x00};
    size_t n;
    CHECK(rbcp(r, sizeof(r), &n) == AF_RELAY_FAILED);
    CHECK(n == 0 && m.now == 0 && m.rbcp_frames == 1);
    CHECK(rbcp(r, sizeof(r), &n) == AF_RELAY_OK);
    CHECK(reply[2] == 1 && reply[3] == 0);

    // A token one past the one Airfrog accepts.
    relay_init();
    m.token_skip = 1;
    CHECK(rbcp(r, sizeof(r), &n) == AF_RELAY_FAILED);
}

static void test_rbcp_silent(void) {
    uint8_t r[] = {8, 0, 0x00, 0x00};
    size_t n;
    // Header reads after the frame fail for under AF_SILENT_MS.
    relay_init();
    m.busy_polls = 3;
    m.fail_from = 2;
    m.fail_count = 500;
    CHECK(rbcp(r, sizeof(r), &n) == AF_RELAY_OK);
    CHECK(n == 16 && reply[2] == 1 && m.rbcp_frames == 1);

    // For AF_SILENT_MS.
    relay_init();
    m.fail_from = 2;
    CHECK(rbcp(r, sizeof(r), &n) == AF_RELAY_FAILED);
    CHECK(m.now == AF_SILENT_MS);

    // One ROM holds the bus after the frame. The next request works.
    relay_init();
    m.hold_from = 2;
    CHECK(rbcp(r, sizeof(r), &n) == AF_RELAY_FAILED);
    CHECK(m.recoveries == 1 && m.now == m.hold_ms);
    CHECK(rbcp(r, sizeof(r), &n) == AF_RELAY_OK);
    CHECK(reply[2] == 2);

    // A frame that fails isn't written again.
    relay_init();
    m.fail_from = 1;
    m.fail_count = 1;
    CHECK(rbcp(r, sizeof(r), &n) == AF_RELAY_FAILED);
    CHECK(m.transactions == 2);
}

static void test_rbcp_token_wraps(void) {
    relay_init();
    m.hdr[2] = 0xFF;
    m.hdr[3] = 0x12;
    uint8_t r[] = {0, 0, 0x00, 0x00};
    size_t n;
    CHECK(rbcp(r, sizeof(r), &n) == AF_RELAY_OK);
    CHECK(reply[2] == 0 && reply[3] == 0x13);

    // From 0xFFFF to 0.
    relay_init();
    m.hdr[2] = 0xFF;
    m.hdr[3] = 0xFF;
    CHECK(rbcp(r, sizeof(r), &n) == AF_RELAY_OK);
    CHECK(reply[2] == 0 && reply[3] == 0);
}

static void test_rbcp_long_and_absent(void) {
    relay_init();
    m.busy_polls = 10 * 60 * 1000;
    uint8_t r[] = {0, 0, 0x00, 0x00};
    size_t n;
    CHECK(rbcp(r, sizeof(r), &n) == AF_RELAY_OK);
    CHECK(m.now == 10 * 60 * 1000 && reply[4] == 0x01);

    relay_init();
    m.present = false;
    CHECK(rbcp(r, sizeof(r), &n) == AF_RELAY_FAILED);
    CHECK(m.now == AF_SILENT_MS);

    relay_init();
    m.busy_polls = 1000;
    m.cancelled = false;
    m.rbcp_ok = true;
    m.hdr[4] = 0xFE;
    m.rbcp_polls_left = 1000;
    m.cancelled = true;
    CHECK(rbcp(r, sizeof(r), &n) == AF_RELAY_CANCELLED);
}


void relay_tests(void) {
    RUN(test_identify_and_find);
    RUN(test_identity);
    RUN(test_picoboot_read);
    RUN(test_picoboot_write);
    RUN(test_picoboot_busy_command);
    RUN(test_picoboot_failed_command);
    RUN(test_picoboot_long_command);
    RUN(test_picoboot_bus_held);
    RUN(test_picoboot_transfer_fails);
    RUN(test_picoboot_status_silent);
    RUN(test_picoboot_packet_discarded);
    RUN(test_picoboot_packet_fails);
    RUN(test_picoboot_cancelled);
    RUN(test_picoboot_reset);
    RUN(test_picoboot_after_reset);
    RUN(test_rbcp_nop);
    RUN(test_rbcp_failed_and_long);
    RUN(test_rbcp_waits_for_last);
    RUN(test_rbcp_discarded);
    RUN(test_rbcp_silent);
    RUN(test_rbcp_token_wraps);
    RUN(test_rbcp_long_and_absent);
}
