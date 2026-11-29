// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// QEMU builds record the RGB LED's colours for the /qemu-leds test route in
// place of sending them over RMT.

#include "leds.h"

#include <stdatomic.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "pins.h"
#include "settings.h"
#include "wifi.h"
#if CONFIG_AIRFROG_QEMU_ETHERNET
#include "qemu_eth.h"
#else
#include "driver/rmt_tx.h"
#include "soc/soc_caps.h"
#endif

#define STATUS_POLL_MS 10
// The status LED's task reads the WiFi state every WIFI_POLLS polls.
#define WIFI_POLLS 5

// WS2812B timing in ticks of 0.1 us.
#define RMT_HZ 10000000
#define T0H 4
#define T0L 8
#define T1H 8
#define T1L 4
// The data line is held low between frames for this long.
#define RESET_US 300
#define SEND_TIMEOUT_MS 100

static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
// lock covers these.
static af_status_led_t status;
static bool status_lit;
static uint16_t override;
static bool disabled;
static int64_t button_until_ms;
static bool updating;

static uint8_t current[AF_RGB_MAX][AF_RGB_COLOUR_LEN];
static uint16_t current_count;

#if CONFIG_AIRFROG_QEMU_ETHERNET
static atomic_bool qemu_ap;
static uint8_t sent[AF_RGB_MAX][AF_RGB_COLOUR_LEN];
static uint16_t sent_count;
#else
static const char *TAG = "leds";
static rmt_channel_handle_t rmt;
static rmt_encoder_handle_t encoder;
#endif

static int64_t now_ms(void) {
    return esp_timer_get_time() / 1000;
}

// Updates the status LED from the inputs and the WiFi state.
static void status_update(bool ap_up, bool joined) {
    int64_t now = now_ms();
    taskENTER_CRITICAL(&lock);
    af_status_inputs_t in = {
        .updating = updating,
        .button_ap = button_until_ms && now < button_until_ms,
        .override = override,
        .disabled = disabled,
        .ap_up = ap_up,
        .joined = joined,
    };
    bool lit = af_status_led_update(&status, &in, now);
    bool changed = lit != status_lit;
    status_lit = lit;
    taskEXIT_CRITICAL(&lock);
    if (changed) {
        gpio_set_level(PIN_STATUS_LED, lit ? 0 : 1);
    }
}

static void wifi_state(bool *ap_up, bool *joined) {
#if CONFIG_AIRFROG_QEMU_ETHERNET
    *ap_up = atomic_load(&qemu_ap);
    *joined = qemu_eth_joined();
#else
    wifi_status_t wifi;
    wifi_get_status(&wifi);
    *ap_up = wifi.ap_up;
    *joined = wifi.state == WIFI_STATE_CONNECTED;
#endif
}

static void status_task(void *arg) {
    (void)arg;
    bool ap_up = false;
    bool joined = false;
    for (unsigned n = 0;; n++) {
        if (n % WIFI_POLLS == 0) {
            wifi_state(&ap_up, &joined);
        }
        status_update(ap_up, joined);
        vTaskDelay(pdMS_TO_TICKS(STATUS_POLL_MS));
    }
}

void leds_status_disabled(bool value) {
    taskENTER_CRITICAL(&lock);
    disabled = value;
    taskEXIT_CRITICAL(&lock);
}

uint16_t leds_status_override(void) {
    taskENTER_CRITICAL(&lock);
    uint16_t mode = override;
    taskEXIT_CRITICAL(&lock);
    return mode;
}

void leds_status_set_override(uint16_t mode) {
    taskENTER_CRITICAL(&lock);
    override = mode;
    taskEXIT_CRITICAL(&lock);
}

void leds_locate(void) {
    int64_t now = now_ms();
    taskENTER_CRITICAL(&lock);
    af_status_led_locate(&status, now);
    taskEXIT_CRITICAL(&lock);
}

void leds_button(int64_t until_ms) {
    taskENTER_CRITICAL(&lock);
    button_until_ms = until_ms;
    taskEXIT_CRITICAL(&lock);
}

void leds_firmware_update(bool value) {
    taskENTER_CRITICAL(&lock);
    updating = value;
    taskEXIT_CRITICAL(&lock);
}

static void rgb_send(const uint8_t *colours, uint16_t count) {
#if CONFIG_AIRFROG_QEMU_ETHERNET
    memcpy(sent, colours, (size_t)count * AF_RGB_COLOUR_LEN);
    sent_count = count;
#else
    if (!rmt) {
        return;
    }
    static uint8_t grb[AF_RGB_MAX * AF_RGB_COLOUR_LEN];
    for (unsigned i = 0; i < count; i++) {
        const uint8_t *c = colours + i * AF_RGB_COLOUR_LEN;
        grb[3 * i] = c[AF_RGB_COLOUR_GREEN_OFFSET];
        grb[3 * i + 1] = c[AF_RGB_COLOUR_RED_OFFSET];
        grb[3 * i + 2] = c[AF_RGB_COLOUR_BLUE_OFFSET];
    }
    // The line is low for RESET_US before each frame. After a restart the
    // pull-up has held it high, which the LED reads as a bit.
    esp_rom_delay_us(RESET_US);
    const rmt_transmit_config_t tx = {.flags.queue_nonblocking = 1};
    esp_err_t err = rmt_transmit(rmt, encoder, grb,
                                 (size_t)count * AF_RGB_COLOUR_LEN, &tx);
    if (err == ESP_OK) {
        err = rmt_tx_wait_all_done(rmt, SEND_TIMEOUT_MS);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "RGB LED send failed (%s)", esp_err_to_name(err));
    }
#endif
}

void leds_rgb_current(af_rgb_t *rgb) {
    rgb->count = current_count;
    memcpy(rgb->colours, current, sizeof(rgb->colours));
}

void leds_rgb_set(const uint8_t *colours, uint16_t count) {
    memcpy(current, colours, (size_t)count * AF_RGB_COLOUR_LEN);
    if (count > current_count) {
        current_count = count;
    }
    rgb_send(colours, count);
}

#if CONFIG_AIRFROG_QEMU_ETHERNET
void leds_qemu_ap(bool up) {
    atomic_store(&qemu_ap, up);
}

void leds_qemu_status(af_status_pattern_t *pattern, bool *lit) {
    taskENTER_CRITICAL(&lock);
    *pattern = status.pattern;
    *lit = status_lit;
    taskEXIT_CRITICAL(&lock);
}

uint16_t leds_qemu_sent(uint8_t *colours) {
    memcpy(colours, sent, (size_t)sent_count * AF_RGB_COLOUR_LEN);
    return sent_count;
}
#else
static esp_err_t rmt_start(void) {
    const rmt_tx_channel_config_t cfg = {
        .gpio_num = PIN_RGB,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = RMT_HZ,
        .mem_block_symbols = SOC_RMT_MEM_WORDS_PER_CHANNEL,
        .trans_queue_depth = 1,
    };
    const rmt_bytes_encoder_config_t enc = {
        .bit0 = {.level0 = 1, .duration0 = T0H, .level1 = 0, .duration1 = T0L},
        .bit1 = {.level0 = 1, .duration0 = T1H, .level1 = 0, .duration1 = T1L},
        .flags.msb_first = 1,
    };
    esp_err_t err = rmt_new_tx_channel(&cfg, &rmt);
    if (err == ESP_OK) {
        err = rmt_new_bytes_encoder(&enc, &encoder);
    }
    if (err == ESP_OK) {
        err = rmt_enable(rmt);
    }
    if (err != ESP_OK) {
        rmt = NULL;
    }
    return err;
}
#endif

static void status_start(void) {
    af_settings_t settings;
    settings_load(&settings);
    disabled = settings.flags & AF_SETTINGS_FLAG_STATUS_LED_DISABLED;
    af_status_led_init(&status, now_ms());
    bool ap_up;
    bool joined;
    wifi_state(&ap_up, &joined);
    status_update(ap_up, joined);
    gpio_set_level(PIN_STATUS_LED, status_lit ? 0 : 1);
    const gpio_config_t cfg = {
        .pin_bit_mask = 1ull << PIN_STATUS_LED,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&cfg));
}

static void rgb_start(void) {
#if !CONFIG_AIRFROG_QEMU_ETHERNET
    esp_err_t err = rmt_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "RGB LED start failed (%s)", esp_err_to_name(err));
    }
#endif
    static uint8_t boot[AF_RGB_MAX][AF_RGB_COLOUR_LEN];
    uint16_t count;
    settings_load_rgb_boot(boot[0], &count);
    leds_rgb_set(boot[0], count);
}

esp_err_t leds_start(void) {
    status_start();
    rgb_start();
    return xTaskCreate(status_task, "status_led", 3072, NULL, 1, NULL) ==
                   pdPASS
               ? ESP_OK
               : ESP_ERR_NO_MEM;
}
