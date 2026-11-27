// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// A model of One ROM's I2C registers, from One ROM's I2C-PROTOCOL.md. Its
// PICOBOOT commands act on a small memory: READ, WRITE and FLASH_ERASE.
// REBOOT2 succeeds without effect.

#ifndef MODEL_H
#define MODEL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "relay.h"

#define MODEL_MEM 8192u

#define PB_READ 0x84u
#define PB_WRITE 0x05u
#define PB_FLASH_ERASE 0x03u
#define PB_REBOOT2 0x0Au
#define PB_OK 0u
#define PB_UNKNOWN_CMD 1u
#define PB_INVALID_ADDRESS 4u

typedef struct model {
    bool present;
    // Transactions from fail_from on fail, fail_count of them or every one
    // when fail_count is -1. fail_from is -1 for none.
    int fail_from;
    int fail_count;
    // From transaction hold_from, One ROM holds the bus. Every transaction
    // then fails after hold_ms until Airfrog recovers the bus. -1 for none.
    int hold_from;
    bool held;
    int64_t hold_ms;
    unsigned recoveries;
    // Status polls before a command without data completes, and RBCP header
    // polls before an RBCP command completes.
    int busy_polls;

    // The identity block at 0xF0.
    uint8_t identity[16];

    uint8_t ptr;
    unsigned transactions;
    unsigned resets;
    size_t longest_data;

    uint8_t hdr[8];
    unsigned rbcp_frames;
    // Frames to discard, as One ROM does while it processes the last.
    int discard_frames;
    // Added to the token as a frame arrives, as when frames from elsewhere
    // arrive in between.
    uint16_t token_skip;
    int rbcp_polls_left;
    bool rbcp_ok;

    uint8_t status[16];
    uint8_t cmd[32];
    uint32_t xfer_left;
    bool xfer_in;
    uint32_t addr;
    int polls_left;
    uint8_t mem[MODEL_MEM];

    // The fake clock and the client's state.
    int64_t now;
    bool cancel_at_poll;
    bool cancelled;
} model_t;

void model_init(model_t *m);

// A bus to the model. With swapped set the model never answers, as One ROM
// doesn't with SDA and SCL the wrong way round.
void model_bus(model_t *m, af_bus_t *bus, bool swapped);

// Builds a command packet.
void model_packet(uint8_t *p, uint32_t token, uint8_t cmd, uint32_t addr,
                  uint32_t transfer_len, uint32_t arg2);

#endif
