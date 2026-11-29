// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

#include "status_led.h"

#include "airfrog_awp.h"
#include "recovery.h"

// Each flashing pattern repeats every PERIOD_MS. A flash is FLASH_MS on then
// FLASH_MS off.
#define PERIOD_MS 2000
#define FLASH_MS 150
// Joining WiFi is on except for JOINING_OFF_MS at the end of each period.
#define JOINING_OFF_MS 100

void af_status_led_init(af_status_led_t *led, int64_t now_ms) {
    *led = (af_status_led_t){
        .pattern = AF_STATUS_PATTERN_OFF,
        .since_ms = now_ms,
    };
}

void af_status_led_locate(af_status_led_t *led, int64_t now_ms) {
    led->locating = true;
    led->locate_until_ms = now_ms + AF_LOCATE_MS;
    led->pattern = AF_STATUS_PATTERN_LOCATE;
    led->since_ms = now_ms;
}

af_status_pattern_t af_status_led_choose(const af_status_inputs_t *in,
                                         bool locating) {
    if (in->updating) {
        return AF_STATUS_PATTERN_UPDATE;
    }
    if (locating) {
        return AF_STATUS_PATTERN_LOCATE;
    }
    if (in->button_ap) {
        return AF_STATUS_PATTERN_BUTTON_AP;
    }
    if (in->override == AF_STATUS_LED_MODE_OFF) {
        return AF_STATUS_PATTERN_OFF;
    }
    if (in->override == AF_STATUS_LED_MODE_ON) {
        return AF_STATUS_PATTERN_ON;
    }
    if (in->disabled) {
        return AF_STATUS_PATTERN_OFF;
    }
    if (in->ap_up) {
        return AF_STATUS_PATTERN_AP;
    }
    return in->joined ? AF_STATUS_PATTERN_ON : AF_STATUS_PATTERN_JOINING;
}

// Whether t, from the start of a period, is in one of the period's first
// count flashes.
static bool flash(int64_t t, int count) {
    return t < 2 * FLASH_MS * count && t % (2 * FLASH_MS) < FLASH_MS;
}

bool af_status_led_lit(af_status_pattern_t pattern, int64_t elapsed_ms) {
    int64_t t = elapsed_ms % PERIOD_MS;
    switch (pattern) {
    case AF_STATUS_PATTERN_ON:
        return true;
    case AF_STATUS_PATTERN_JOINING:
        return t < PERIOD_MS - JOINING_OFF_MS;
    case AF_STATUS_PATTERN_AP:
        return flash(t, 1);
    case AF_STATUS_PATTERN_BUTTON_AP:
        return flash(t, 2);
    case AF_STATUS_PATTERN_LOCATE:
        return flash(t, 3);
    case AF_STATUS_PATTERN_UPDATE:
        return t / RECOVERY_FAST_BLINK_MS % 2 == 1;
    case AF_STATUS_PATTERN_OFF:
    default:
        return false;
    }
}

bool af_status_led_update(af_status_led_t *led, const af_status_inputs_t *in,
                          int64_t now_ms) {
    led->locating = led->locating && now_ms < led->locate_until_ms;
    af_status_pattern_t pattern = af_status_led_choose(in, led->locating);
    if (pattern != led->pattern) {
        led->pattern = pattern;
        led->since_ms = now_ms;
    }
    return af_status_led_lit(pattern, now_ms - led->since_ms);
}
