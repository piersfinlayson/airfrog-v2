// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The factory app. components/recovery's request_run() handles the target's
// request, and this file provides Airfrog's flash.

#include <string.h>

#include "driver/gpio.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "i2c_bus.h"
#include "pins.h"
#include "recovery.h"
#include "request.h"

#define OTADATA_SECTOR 0x1000u
// The log reaches serial before the restart.
#define RESTART_DELAY_MS 100u

static const char *TAG = "factory";

static const char *const SETTINGS[] = {"nvs", "extensions", "ext_values"};

// The slot being installed into.
static const esp_partition_t *slot;

static const esp_partition_t *otadata(void) {
    return esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                    ESP_PARTITION_SUBTYPE_DATA_OTA, NULL);
}

static const esp_partition_t *ota_slot(int n) {
    return esp_partition_find_first(ESP_PARTITION_TYPE_APP,
                                    ESP_PARTITION_SUBTYPE_APP_OTA_MIN + n, NULL);
}

static bool read_otadata(uint8_t entries[2][REQUEST_OTADATA_ENTRY]) {
    const esp_partition_t *part = otadata();
    return part &&
           esp_partition_read(part, 0, entries[0], REQUEST_OTADATA_ENTRY) == ESP_OK &&
           esp_partition_read(part, OTADATA_SECTOR, entries[1], REQUEST_OTADATA_ENTRY) ==
               ESP_OK;
}

static int selected_slot(void) {
    uint8_t entries[2][REQUEST_OTADATA_ENTRY];
    if (!read_otadata(entries)) {
        return -1;
    }
    const uint8_t *e[2] = {entries[0], entries[1]};
    return request_selected_slot(e);
}

static bool select_slot(const esp_partition_t *part) {
    uint8_t entries[2][REQUEST_OTADATA_ENTRY];
    if (!read_otadata(entries)) {
        return false;
    }
    const uint8_t *e[2] = {entries[0], entries[1]};
    uint8_t entry[REQUEST_OTADATA_ENTRY];
    int n = part->subtype - ESP_PARTITION_SUBTYPE_APP_OTA_MIN;
    uint32_t offset = (uint32_t)request_otadata_entry(e, n, entry) * OTADATA_SECTOR;
    const esp_partition_t *ota = otadata();
    return esp_partition_erase_range(ota, offset, OTADATA_SECTOR) == ESP_OK &&
           esp_partition_write(ota, offset, entry, sizeof(entry)) == ESP_OK;
}

static bool image_valid(const esp_partition_t *part) {
    const esp_partition_pos_t pos = {.offset = part->address, .size = part->size};
    esp_image_metadata_t data;
    return esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &pos, &data) == ESP_OK;
}

static int flash_choose(void *ctx, uint32_t *size) {
    (void)ctx;
    int selected = selected_slot();
    bool valid[REQUEST_OTA_SLOTS] = {false};
    for (int n = 0; n < REQUEST_OTA_SLOTS; n++) {
        const esp_partition_t *part = ota_slot(n);
        if ((selected < 0 || n == selected) && part) {
            valid[n] = image_valid(part);
        }
    }
    int n = request_install_slot(selected, valid);
    slot = ota_slot(n);
    *size = slot ? slot->size : 0;
    return n;
}

static bool flash_erase_slot(void *ctx) {
    (void)ctx;
    return slot && esp_partition_erase_range(slot, 0, slot->size) == ESP_OK;
}

static bool flash_write(void *ctx, uint32_t offset, const uint8_t *data, size_t len) {
    (void)ctx;
    return esp_partition_write(slot, offset, data, len) == ESP_OK;
}

static bool flash_verify(void *ctx) {
    (void)ctx;
    return image_valid(slot);
}

static bool flash_select(void *ctx) {
    (void)ctx;
    return select_slot(slot);
}

static bool flash_erase_settings(void *ctx) {
    (void)ctx;
    bool ok = true;
    for (size_t i = 0; i < sizeof(SETTINGS) / sizeof(SETTINGS[0]); i++) {
        const esp_partition_t *part = esp_partition_find_first(
            ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, SETTINGS[i]);
        if (!part || esp_partition_erase_range(part, 0, part->size) != ESP_OK) {
            ESP_LOGE(TAG, "Settings partition erase failed: %s", SETTINGS[i]);
            ok = false;
        }
    }
    return ok;
}

static bool led_on;

static void toggle_led(void *arg) {
    (void)arg;
    led_on = !led_on;
    gpio_set_level(PIN_STATUS_LED, !led_on);
}

// The fast blink until the restart. The bootloader left the status LED lit.
static void flash_action_started(void *ctx) {
    (void)ctx;
    const gpio_config_t config = {
        .pin_bit_mask = 1ull << PIN_STATUS_LED,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_set_level(PIN_STATUS_LED, 1);
    gpio_config(&config);
    const esp_timer_create_args_t args = {.callback = toggle_led, .name = "status_led"};
    esp_timer_handle_t timer;
    if (esp_timer_create(&args, &timer) == ESP_OK) {
        esp_timer_start_periodic(timer, RECOVERY_FAST_BLINK_MS * 1000u);
    }
}

static void flash_log(void *ctx, const char *line) {
    (void)ctx;
    ESP_LOGI(TAG, "%s", line);
}

static const request_flash_t flash = {
    .choose = flash_choose,
    .erase_slot = flash_erase_slot,
    .write = flash_write,
    .verify = flash_verify,
    .select = flash_select,
    .erase_settings = flash_erase_settings,
    .action_started = flash_action_started,
    .log = flash_log,
};

// The bootloader fell back to the factory app. A valid slot other than the
// one otadata selects is selected.
static void fall_back(void) {
    int selected = selected_slot();
    for (int n = 0; n < REQUEST_OTA_SLOTS; n++) {
        const esp_partition_t *part = ota_slot(n);
        if (n != selected && part && image_valid(part)) {
            ESP_LOGW(TAG, "Selecting firmware partition %s", part->label);
            if (select_slot(part)) {
                return;
            }
        }
    }
    ESP_LOGE(TAG, "Valid firmware not found. Commission Airfrog again over serial");
    for (;;) {
        vTaskDelay(portMAX_DELAY);
    }
}

void app_main(void) {
    if (recovery_take_reason() == RECOVERY_REASON_PATTERN) {
        const af_bus_t *buses[2] = {i2c_bus(true), i2c_bus(false)};
        request_result_t result;
        request_run(buses, 2, &flash, AF_MODEL, &result);
        i2c_bus_stop();
    } else {
        fall_back();
    }
    vTaskDelay(pdMS_TO_TICKS(RESTART_DELAY_MS));
    esp_restart();
}
