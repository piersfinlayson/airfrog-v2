// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

#include "settings.h"

const volatile settings_t settings = {
    .magic = AF_RECOVERY_SETTINGS_MAGIC,
    .version = AF_RECOVERY_SETTINGS_VERSION,
    .sel_a = AF_RECOVERY_SETTINGS_NONE,
    .sel_b = AF_RECOVERY_SETTINGS_NONE,
    .led = AF_RECOVERY_SETTINGS_NONE,
    .tx = 0,
    .rx = 1,
    .dtr = 2,
    .rts = 3,
};
