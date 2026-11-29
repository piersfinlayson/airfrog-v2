// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

#include "ota.h"

#include <string.h>

#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "sha256.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "leds.h"
#include "wifi.h"

static const char *TAG = "ota";

static const esp_partition_t *slot;
static esp_ota_handle_t handle;
static esp_timer_handle_t restart_timer;
static uint8_t running_sha256[32];

static void hash_running(void) {
    const esp_partition_t *part = esp_ota_get_running_partition();
    const esp_partition_pos_t pos = {.offset = part->address, .size = part->size};
    esp_image_metadata_t meta;
    if (esp_image_get_metadata(&pos, &meta) != ESP_OK) {
        ESP_LOGE(TAG, "Running image not read");
        return;
    }
    // Kept off the main task's stack.
    static uint8_t buf[4096];
    int64_t start = esp_timer_get_time();
    af_sha256_t hash;
    af_sha256_init(&hash);
    for (uint32_t done = 0; done < meta.image_len;) {
        uint32_t n = meta.image_len - done;
        n = n < sizeof(buf) ? n : sizeof(buf);
        if (esp_partition_read(part, done, buf, n) != ESP_OK) {
            ESP_LOGE(TAG, "Running image not read");
            return;
        }
        af_sha256_update(&hash, buf, n);
        done += n;
    }
    af_sha256_final(&hash, running_sha256);
    ESP_LOGI(TAG, "Running image hashed, %u bytes in %u ms",
             (unsigned)meta.image_len,
             (unsigned)((esp_timer_get_time() - start) / 1000));
}

void ota_running_sha256(uint8_t *out) {
    memcpy(out, running_sha256, sizeof(running_sha256));
}

static void restart(void *arg) {
    (void)arg;
    ESP_LOGE(TAG, "New firmware not confirmed. Restarting into previous "
                  "firmware");
    esp_restart();
}

bool ota_pending(void *ctx) {
    (void)ctx;
    esp_ota_img_states_t state;
    return esp_ota_get_state_partition(esp_ota_get_running_partition(),
                                       &state) == ESP_OK &&
           state == ESP_OTA_IMG_PENDING_VERIFY;
}

void ota_start(void) {
    hash_running();
    if (!ota_pending(NULL)) {
        return;
    }
    const esp_timer_create_args_t args = {
        .callback = restart,
        .name = "ota_confirm",
    };
    ESP_ERROR_CHECK(esp_timer_create(&args, &restart_timer));
    ESP_ERROR_CHECK(
        esp_timer_start_once(restart_timer,
                             (uint64_t)CONFIG_AIRFROG_OTA_CONFIRM_S * 1000000));
    ESP_LOGW(TAG, "New firmware awaiting confirmation");
    wifi_hold_rescan(true);
}

uint32_t ota_slot_size(void *ctx) {
    (void)ctx;
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    return next ? (uint32_t)next->size : 0;
}

bool ota_begin(void *ctx, uint32_t size) {
    (void)ctx;
    slot = esp_ota_get_next_update_partition(NULL);
    // Each write erases the sectors it reaches.
    esp_err_t err = slot ? esp_ota_begin(slot, OTA_WITH_SEQUENTIAL_WRITES,
                                         &handle)
                         : ESP_ERR_NOT_FOUND;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Firmware update start failed (%s)",
                 esp_err_to_name(err));
        return false;
    }
    ESP_LOGI(TAG, "Writing new firmware, %u bytes", (unsigned)size);
    wifi_hold_rescan(true);
    return true;
}

static af_ota_result_t result(const char *what, esp_err_t err) {
    if (err == ESP_OK) {
        return AF_OTA_OK;
    }
    ESP_LOGE(TAG, "Firmware update %s failed (%s)", what,
             esp_err_to_name(err));
    return err == ESP_ERR_OTA_VALIDATE_FAILED ? AF_OTA_INVALID : AF_OTA_FAILED;
}

af_ota_result_t ota_write(void *ctx, const uint8_t *data, size_t len) {
    (void)ctx;
    leds_firmware_update(true);
    return result("write", esp_ota_write(handle, data, len));
}

af_ota_result_t ota_finish(void *ctx) {
    (void)ctx;
    af_ota_result_t r = result("check", esp_ota_end(handle));
    if (r == AF_OTA_OK) {
        r = result("boot partition switch",
                   esp_ota_set_boot_partition(slot));
    }
    if (r == AF_OTA_OK) {
        ESP_LOGI(TAG, "New firmware written. Restarting");
    } else {
        leds_firmware_update(false);
        wifi_hold_rescan(false);
    }
    return r;
}

void ota_abort(void *ctx) {
    (void)ctx;
    esp_ota_abort(handle);
    leds_firmware_update(false);
    wifi_hold_rescan(false);
}

bool ota_confirm(void *ctx) {
    if (!ota_pending(ctx)) {
        return true;
    }
    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Firmware confirm failed (%s)",
                 esp_err_to_name(err));
        return false;
    }
    if (restart_timer) {
        esp_timer_stop(restart_timer);
    }
    wifi_hold_rescan(false);
    ESP_LOGI(TAG, "New firmware confirmed");
    return true;
}
