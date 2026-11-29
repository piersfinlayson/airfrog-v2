// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The status LED and the RGB LED. A task of the status LED's own displays
// what components/leds/status_led.h chooses. The status LED's functions can
// be called from any task. The RGB LED's are called from the HTTP server's
// task, after leds_start().

#ifndef LEDS_H
#define LEDS_H

#include <stdbool.h>
#include <stdint.h>

#include "command.h"
#include "esp_err.h"
#include "sdkconfig.h"
#include "status_led.h"

// Applies the STATUS_LED_DISABLED setting and the boot colours, then starts
// the status LED's task. Call it after nvs_flash_init().
esp_err_t leds_start(void);

void leds_status_disabled(bool disabled);

// The override, an af_status_led_mode_t.
uint16_t leds_status_override(void);
void leds_status_set_override(uint16_t mode);

void leds_locate(void);

// The access point started with the recovery button runs until until_ms,
// in esp_timer_get_time()'s milliseconds.
void leds_button(int64_t until_ms);

// Whether a firmware update has written to flash and hasn't failed or been
// abandoned.
void leds_firmware_update(bool updating);

// The current RGB LED colours. Leaves the boot colours.
void leds_rgb_current(af_rgb_t *rgb);

// Sets the first count RGB LEDs.
void leds_rgb_set(const uint8_t *colours, uint16_t count);

#if CONFIG_AIRFROG_QEMU_ETHERNET
// /qemu-ap's AP mode, which stands in for the access point.
void leds_qemu_ap(bool up);

// The status LED's pattern and whether it is lit.
void leds_qemu_status(af_status_pattern_t *pattern, bool *lit);

// The colours last sent to the RGB LED's driver. Returns their count.
uint16_t leds_qemu_sent(uint8_t *colours);
#endif

#endif
