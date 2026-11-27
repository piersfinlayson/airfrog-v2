// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The RP2350 bootrom's PICOBOOT commands, served over SWD while the RP2350 is
// in its USB bootloader. Airfrog halts core 0 and calls the bootrom's own functions
// on it, as the bootrom's USB bootloader does. It doesn't depend on ESP-IDF.

#ifndef AF_BOOTROM_H
#define AF_BOOTROM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "relay.h"
#include "swdhost.h"

// The work area for bootrom calls: SRAM8 and SRAM9, RP2350 datasheet 2.2.3.
#define AF_BOOTROM_WORK 0x20080000u
#define AF_BOOTROM_WORK_SIZE 0x2000u

// The state af_bootrom_probe() finds on core 0.
typedef enum af_core0 {
    // SWD doesn't answer.
    AF_CORE0_NONE,
    // The core's AP can't make Secure accesses, so the bootrom's functions
    // can't be called.
    AF_CORE0_LOCKED,
    // The core runs the bootrom, or Airfrog has it halted there.
    AF_CORE0_BOOTROM,
    // The core runs code the bootrom launched.
    AF_CORE0_OTHER,
    // The core has reset since the last read of its DHCSR.
    AF_CORE0_RESET,
} af_core0_t;

// Bootrom functions, in the order af_bootrom_t.fn holds them.
typedef enum af_rom_fn {
    AF_FN_STATE_RESET,
    AF_FN_CONNECT,
    AF_FN_EXIT_XIP,
    AF_FN_FLASH_OP,
    AF_FN_OTP_ACCESS,
    AF_FN_SYS_INFO,
    AF_FN_REBOOT,
    AF_FN_LOAD_PT,
    AF_FN_PT_INFO,
    AF_FN_UF2_TARGET,
    AF_FN_COUNT,
} af_rom_fn_t;

// The connection to core 0. The fields are private.
typedef struct af_bootrom {
    swd_t swd;
    swd_ap_t core;
    bool connected;
    // Core 0 is halted and set up for bootrom calls.
    bool halted;
    // Flash has changed since the partition table was loaded.
    bool pt_stale;
    swd_rp2350_bootrom_t rom;
    uint32_t buf;
    uint32_t fn[AF_FN_COUNT];
} af_bootrom_t;

// Polled between bus operations. True stops the command.
typedef bool (*af_cancelled_t)(void *ctx);

// Connects over port if not connected, and finds what core 0 runs without
// halting it. Reading DHCSR clears its record of a reset.
af_core0_t af_bootrom_probe(af_bootrom_t *b, const swd_port_t *port);

// Forgets the connection. Call it when Airfrog stops driving SWD.
void af_bootrom_release(af_bootrom_t *b);

// Runs a PICOBOOT COMMAND operation's request after its timeout_ms: the command
// packet then any OUT data, as the bootrom's USB bootloader does. Writes the
// reply payload, command status then any IN data, to reply, which holds
// AF_PICOBOOT_STATUS_LEN + AF_MAX_TRANSFER bytes. Connect with
// af_bootrom_probe() first.
//
// AF_RELAY_FAILED means SWD failed or a bootrom call didn't return, and the
// next command halts core 0 again. *rebooting is set when a REBOOT2 has
// started a reset, and the caller then stops driving SWD.
af_relay_t af_bootrom_command(af_bootrom_t *b, const uint8_t *req,
                              uint8_t *reply, size_t *reply_len,
                              af_cancelled_t cancelled, void *ctx,
                              bool *rebooting);

#endif
