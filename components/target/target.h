// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The target, the board Airfrog is fitted to: identification, TARGET, change
// checks, the boot window, IDENTIFY and the services' operations.
// It doesn't depend on ESP-IDF. One task owns an
// af_target_t and calls every function except af_target_active_board().

#ifndef AF_TARGET_H
#define AF_TARGET_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "bootrom.h"
#include "command.h"
#include "connector.h"
#include "proto.h"
#include "relay.h"
#include "rp2040.h"
#include "rules.h"
#include "swdhost.h"

// The most services TARGET lists.
#define AF_SERVICES_MAX 12u
#define AF_TARGET_LEN_MAX \
    (AF_TARGET_HEAD + 2u + AF_SERVICE_ENTRY_LEN * AF_SERVICES_MAX)

// Airfrog's GPIOs and buses, and the clock.
typedef struct af_io {
    void *ctx;
    // Starts driving SWCLK and SWDIO and returns the port, or NULL when they
    // can't be driven.
    const swd_port_t *(*swd_start)(void *ctx);
    // Stops driving SWCLK and SWDIO.
    void (*swd_stop)(void *ctx);
    // The I2C bus with SDA on sda and SCL on the other of J1-8 and J1-10.
    const af_bus_t *(*i2c)(void *ctx, af_line_t sda);
    // Stops using J1-8 and J1-10 for I2C.
    void (*i2c_stop)(void *ctx);
    // Sets a line to a level it supports.
    void (*line_set)(void *ctx, af_line_t line, af_pin_level_t level);
    // Reads a readable line, released.
    af_pin_level_t (*line_get)(void *ctx, af_line_t line);
    // Connects J2-7 and J2-8 to Airfrog's console, or disconnects them.
    void (*console)(void *ctx, bool on);
    int64_t (*now_ms)(void *ctx);
    void (*sleep_ms)(void *ctx, uint32_t ms);
    // TARGET's contents have changed.
    void (*changed)(void *ctx);
} af_io_t;

// The result of identification.
typedef struct af_found {
    uint16_t swd;
    uint32_t dpidr;
    uint32_t targetid;
    const af_mcu_t *mcu;
    // The MEM-AP used, and the TARGETSEL that selected the debug port, or 0.
    uint64_t ap;
    uint32_t targetsel;
    // Stage 4 ran, and found the boot ROM running.
    bool mcu_checked;
    bool boot_rom;
    uint32_t vtor;
    uint32_t firmware;
    bool running;
    // The firmware's own protocol responds, on sda.
    bool protocol;
    af_line_t sda;
    // The board the firmware reported, kept while the same target responds over
    // SWD, or 0.
    uint32_t board;
} af_found_t;

// A request for the target: IDENTIFY or TARGET_CMD.
typedef struct af_job {
    uint16_t type;
    const uint8_t *req;
    size_t len;
    // Holds af_target_reply_max() bytes.
    uint8_t *reply;
    // True once the client has gone.
    bool (*gone)(void *ctx);
    void *gone_ctx;

    // The result: the response's length, or error when it isn't 0.
    af_err_t error;
    size_t reply_len;
} af_job_t;

// The action af_target_after() runs.
typedef enum af_next {
    AF_NEXT_NONE,
    // The target reset or may have: send TARGET and wait for the boot window.
    AF_NEXT_RESET,
    // Run a change check at once.
    AF_NEXT_CHECK,
} af_next_t;

typedef struct af_target {
    const af_io_t *io;
    af_settings_t settings;
    bool identifying;
    // The boot window ends at window_ms, -1 when not waiting.
    int64_t window_ms;
    int64_t next_check_ms;
    af_found_t found;
    // Lines a claim holder has used with GPIO.
    uint32_t owned;
    bool console_off;

    af_bootrom_t rp2350;
    af_rp2040_t rp2040;
    af_bus_t bus;
    const af_bus_t *inner;
    const af_job_t *job;
    int64_t deadline_ms;
    // When Airfrog stops driving SWD after a PICOBOOT command, -1 when none
    // is due.
    int64_t swd_idle_ms;
    af_next_t next;
    uint32_t reset_delay_ms;

    uint8_t report[AF_TARGET_LEN_MAX];
    size_t report_len;
    _Atomic uint32_t active_board;
} af_target_t;

// Starts as after a reset: the boot window, then identification.
void af_target_init(af_target_t *t, const af_io_t *io,
                    const af_settings_t *settings);

void af_target_set_settings(af_target_t *t, const af_settings_t *settings);

// Runs identification or a change check when one is due. Returns the time in
// ms until the next is due, at most max_ms.
uint32_t af_target_poll(af_target_t *t, uint32_t max_ms);

// Runs an IDENTIFY or TARGET_CMD that af_receive() accepted.
void af_target_run(af_target_t *t, af_job_t *job);

// Called once the job's response has been sent. Does what the job set in
// next.
void af_target_after(af_target_t *t);

// The claim has ended: releases every line a claim holder used.
void af_target_claim_ended(af_target_t *t);

// TARGET's payload.
size_t af_target_report(const af_target_t *t, uint8_t *out);

// The board whose pin map is active, or 0. Safe from any task.
uint32_t af_target_active_board(af_target_t *t);

#endif
