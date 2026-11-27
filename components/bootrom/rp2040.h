// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The RP2040 bootrom's PICOBOOT commands, served over SWD while the RP2040 is
// in its USB bootloader. Airfrog halts core 0 and calls the bootrom's own
// functions on it. It doesn't depend on ESP-IDF.

#ifndef AF_RP2040_H
#define AF_RP2040_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "bootrom.h"
#include "relay.h"
#include "swdhost.h"

// The work area for bootrom calls: SRAM4 and SRAM5.
#define AF_RP2040_WORK 0x20040000u
#define AF_RP2040_WORK_SIZE 0x2000u

// Bootrom functions, in the order af_rp2040_t.fn holds them.
typedef enum af_rp2040_fn {
    AF_RP2040_FN_CONNECT,
    AF_RP2040_FN_EXIT_XIP,
    AF_RP2040_FN_ERASE,
    AF_RP2040_FN_PROGRAM,
    AF_RP2040_FN_FLUSH,
    AF_RP2040_FN_ENTER_XIP,
    AF_RP2040_FN_COUNT,
} af_rp2040_fn_t;

// The flash's mode as Airfrog last set it.
typedef enum af_rp2040_flash {
    AF_RP2040_FLASH_UNKNOWN,
    AF_RP2040_FLASH_SERIAL,
    AF_RP2040_FLASH_XIP,
} af_rp2040_flash_t;

// The connection to core 0. The fields are private.
typedef struct af_rp2040 {
    swd_t swd;
    swd_ap_t core;
    bool connected;
    // Core 0 is halted and set up for bootrom calls.
    bool halted;
    af_rp2040_flash_t flash;
    swd_rp2040_bootrom_t rom;
    uint32_t buf;
    uint32_t fn[AF_RP2040_FN_COUNT];
} af_rp2040_t;

// Runs a PICOBOOT COMMAND operation's request after its timeout_ms: the command
// packet then any OUT data, as the bootrom's USB bootloader does. Connects to
// core 0 over port with swd_connect_multidrop() when not connected. Writes the
// reply payload, command status then any IN data, to reply, which holds
// AF_PICOBOOT_STATUS_LEN + AF_MAX_TRANSFER bytes.
//
// AF_RELAY_FAILED means SWD failed or a bootrom call didn't return, and the
// next command connects and halts core 0 again. *rebooting is set when a
// REBOOT has started a reset, and the caller then stops driving SWD.
af_relay_t af_rp2040_command(af_rp2040_t *b, const swd_port_t *port,
                             const uint8_t *req, uint8_t *reply,
                             size_t *reply_len, af_cancelled_t cancelled,
                             void *ctx, bool *rebooting);

// Forgets the connection. Call it when Airfrog stops driving SWD.
void af_rp2040_release(af_rp2040_t *b);

#endif
