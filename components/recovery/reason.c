// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The reason word in RTC memory, from an app.

#include "recovery.h"

#include "bootloader_common.h"

recovery_reason_t recovery_take_reason(void) {
    uint32_t *word = (uint32_t *)bootloader_common_get_rtc_retain_mem()->custom;
    recovery_reason_t reason = recovery_reason(*word);
    *word = 0;
    return reason;
}
