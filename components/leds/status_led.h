// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The status LED's priority and patterns, without ESP-IDF. The caller owns
// the state and calls af_status_led_update() at least every 50 ms, as every
// pattern's on and off times are multiples of 50 ms.

#ifndef AF_STATUS_LED_H
#define AF_STATUS_LED_H

#include <stdbool.h>
#include <stdint.h>

#define AF_LOCATE_MS 10000

typedef enum af_status_pattern {
    AF_STATUS_PATTERN_OFF,
    AF_STATUS_PATTERN_ON,
    AF_STATUS_PATTERN_JOINING,
    AF_STATUS_PATTERN_AP,
    AF_STATUS_PATTERN_BUTTON_AP,
    AF_STATUS_PATTERN_LOCATE,
    AF_STATUS_PATTERN_UPDATE,
} af_status_pattern_t;

typedef struct af_status_inputs {
    // A firmware update over WiFi, from its first write to flash.
    bool updating;
    // The access point started with the recovery button.
    bool button_ap;
    // af_status_led_mode_t
    uint16_t override;
    // The STATUS_LED_DISABLED setting.
    bool disabled;
    // The access point is up, for any reason.
    bool ap_up;
    // The station has joined its network.
    bool joined;
} af_status_inputs_t;

typedef struct af_status_led {
    af_status_pattern_t pattern;
    // When the status LED started displaying pattern.
    int64_t since_ms;
    bool locating;
    int64_t locate_until_ms;
} af_status_led_t;

// Starts with the LED off.
void af_status_led_init(af_status_led_t *led, int64_t now_ms);

// Starts the locate pattern, or starts it again.
void af_status_led_locate(af_status_led_t *led, int64_t now_ms);

// The pattern the status LED displays.
af_status_pattern_t af_status_led_choose(const af_status_inputs_t *in,
                                         bool locating);

// Whether the pattern lights the LED elapsed_ms after it started.
bool af_status_led_lit(af_status_pattern_t pattern, int64_t elapsed_ms);

// Chooses the pattern for in and returns whether the LED is lit at now_ms.
bool af_status_led_update(af_status_led_t *led, const af_status_inputs_t *in,
                          int64_t now_ms);

#endif
