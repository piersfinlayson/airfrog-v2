// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The settings block of the recovery and serial firmware, at
// AF_RECOVERY_SETTINGS_OFFSET in each firmware image. Its layout is in
// airfrog_recovery.h, generated from airfrog-site's schema.toml. The Airfrog
// library fills it from the One ROM board's configuration before the firmware
// is written. A GPIO of AF_RECOVERY_SETTINGS_NONE isn't used.

#ifndef SETTINGS_H
#define SETTINGS_H

#include <stddef.h>
#include <stdint.h>

#include "airfrog_recovery.h"

typedef struct settings {
    uint32_t magic;
    uint8_t version;
    // SEL_A, on J1-10.
    uint8_t sel_a;
    // SEL_B, on J1-8.
    uint8_t sel_b;
    // The status LED, lit by driving it low.
    uint8_t led;
    // The serial firmware's legs, wired to J2.
    uint8_t tx;
    uint8_t rx;
    uint8_t dtr;
    uint8_t rts;
    uint8_t reserved[4];
} settings_t;

_Static_assert(sizeof(settings_t) == AF_RECOVERY_SETTINGS_LEN, "settings_t's length");
_Static_assert(offsetof(settings_t, version) == AF_RECOVERY_SETTINGS_VERSION_OFFSET, "version");
_Static_assert(offsetof(settings_t, sel_a) == AF_RECOVERY_SETTINGS_SEL_A_OFFSET, "sel_a");
_Static_assert(offsetof(settings_t, sel_b) == AF_RECOVERY_SETTINGS_SEL_B_OFFSET, "sel_b");
_Static_assert(offsetof(settings_t, led) == AF_RECOVERY_SETTINGS_LED_OFFSET, "led");
_Static_assert(offsetof(settings_t, tx) == AF_RECOVERY_SETTINGS_TX_OFFSET, "tx");
_Static_assert(offsetof(settings_t, rx) == AF_RECOVERY_SETTINGS_RX_OFFSET, "rx");
_Static_assert(offsetof(settings_t, dtr) == AF_RECOVERY_SETTINGS_DTR_OFFSET, "dtr");
_Static_assert(offsetof(settings_t, rts) == AF_RECOVERY_SETTINGS_RTS_OFFSET, "rts");

extern const volatile settings_t settings;

#endif
