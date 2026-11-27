// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The recovery firmware's ORICP device in Normal mode, without hardware
// (docs/recovery-protocol.md, "The I2C device"). Every RBCP command fails.
// The picoboot(x) device runs READ of the request header and image, and WRITE
// of the result. Every other command fails with UNKNOWN_CMD.

#ifndef ORICP_H
#define ORICP_H

#include <stdbool.h>
#include <stdint.h>

// The functions the I2C interrupt calls. The firmware places them in RAM, so
// the interrupt runs while the firmware writes its flash.
#ifndef ORICP_RAM
#define ORICP_RAM
#endif

#define ORICP_REGION 64u
#define ORICP_STATUS_LEN 16u
#define ORICP_PACKET_LEN 32u
// A command waiting for data is abandoned after this long without a
// transaction.
#define ORICP_ABANDON_MS 1000u
// How long One ROM waits for Airfrog: to acknowledge the pattern after One
// ROM starts, to send the first command once the device starts, and between
// transactions after that.
#define ORICP_ACK_WAIT_MS 15000u
#define ORICP_START_WAIT_MS 15000u
#define ORICP_SILENT_MS 30000u

typedef struct oricp_ops {
    void *ctx;
    // The byte at a PICOBOOT address.
    uint8_t (*read)(void *ctx, uint32_t addr);
    // Writes the result and ends the request. False when the flash write
    // fails.
    bool (*result)(void *ctx, uint32_t result);
    // In RAM, as the I2C events call it.
    uint32_t (*now_ms)(void *ctx);
} oricp_ops_t;

typedef struct oricp {
    const oricp_ops_t *ops;
    // The register pointer, and the bytes written and read since it.
    uint8_t ptr;
    bool have_ptr;
    uint8_t pos;
    uint8_t buf[ORICP_PACKET_LEN];
    uint8_t len;
    bool overflow;
    uint8_t identity[16];
    uint8_t rbcp[ORICP_REGION];
    uint8_t status[ORICP_STATUS_LEN];
    uint8_t read_status[ORICP_STATUS_LEN];
    bool in;
    uint32_t addr;
    uint32_t left;
    uint8_t out[4];
    uint8_t out_len;
    // A result waiting for oricp_poll() to write it.
    volatile bool result_ready;
    // The result is written and its status read, or Airfrog stopped after
    // the result was written.
    volatile bool done;
    // A command packet has arrived.
    volatile bool started;
    volatile bool result_written;
    volatile uint32_t last_ms;
} oricp_t;

void oricp_init(oricp_t *d, const oricp_ops_t *ops);

#define ORICP_PAGE 256u

// The bits to program in the header's page, which holds page_was, for a
// result: the result at AF_RECOVERY_RESULT_ADDR, the header's result byte
// and its magic zeroed. Programming only clears bits, so the result byte and the
// result address must read erased before.
void oricp_result_page(const uint8_t *page_was, uint32_t result, uint8_t *page);

// I2C events: a byte the host wrote, a byte the host reads, and a stop or
// repeated start.
ORICP_RAM void oricp_receive(oricp_t *d, uint8_t byte);
ORICP_RAM uint8_t oricp_request(oricp_t *d);
ORICP_RAM void oricp_finish(oricp_t *d);

// Runs what can't run in the I2C events: the result's flash write and the
// abandoned command's timeout. The I2C events may run during it, and the
// command status then reads in progress. Returns true once the result is
// written and the host has read its status, or ORICP_SILENT_MS after the
// result is written without a transaction.
bool oricp_poll(oricp_t *d);

// One ROM's own result when Airfrog has stopped before a result, or 0.
// device_ms is when the device started.
uint32_t oricp_quiet(oricp_t *d, uint32_t device_ms);

#endif
