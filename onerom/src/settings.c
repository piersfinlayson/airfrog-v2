// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

#include "settings.h"

#include "hardware/platform_defs.h"

// boards/onerom_fire.h: the GPIOs of every Fire board.
_Static_assert(NUM_BANK0_GPIOS == 48, "built for the RP2350B");

// The linker script places .settings at AF_RECOVERY_SETTINGS_OFFSET. It is
// read through a volatile so the compiler doesn't use the unfilled values.
__attribute__((used, section(".settings"))) const volatile settings_t settings = {
    .magic = AF_RECOVERY_SETTINGS_MAGIC,
    .version = AF_RECOVERY_SETTINGS_VERSION,
    .sel_a = AF_RECOVERY_SETTINGS_NONE,
    .sel_b = AF_RECOVERY_SETTINGS_NONE,
    .led = AF_RECOVERY_SETTINGS_NONE,
    .tx = AF_RECOVERY_SETTINGS_NONE,
    .rx = AF_RECOVERY_SETTINGS_NONE,
    .dtr = AF_RECOVERY_SETTINGS_NONE,
    .rts = AF_RECOVERY_SETTINGS_NONE,
};
