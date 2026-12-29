// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Airfrog v0.2.0 firmware.

#include "board.h"
#include "button.h"
#include "esp_app_desc.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "factory_app.h"
#include "leds.h"
#include "serial_task.h"
#include "nvs_flash.h"
#include "ota.h"
#include "pins.h"
#include "qemu_eth.h"
#include "recovery.h"
#include "server.h"
#include "wifi.h"

// How long Airfrog tries to join its network before it starts AP mode. A
// router restarting or updating its firmware takes less.
#define AP_AFTER_MS (10 * 60 * 1000)

static const char *TAG = "airfrog";

static void init_nvs(void) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
        err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
}

void app_main(void) {
    board_init();

    ESP_LOGI(TAG, "Airfrog %s firmware %s", AF_MODEL_NAME,
             esp_app_get_description()->version);

    // The button released within 10 s in the bootloader, or pressed now under
    // a bootloader without the hook. QEMU reads the button low, as pressed.
    bool recovery_boot = recovery_take_reason() == RECOVERY_REASON_BUTTON;
#if !CONFIG_AIRFROG_QEMU_ETHERNET
    recovery_boot = recovery_boot || board_recovery_at_boot();
#endif
    if (recovery_boot) {
        ESP_LOGW(TAG, "Recovery boot. Extension WASM modules not started");
    }

    init_nvs();
    esp_err_t err = leds_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "LEDs start failed (%s)", esp_err_to_name(err));
    }
    ota_start();
    factory_app_read();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    err = server_start(recovery_boot);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Server start failed (%s)", esp_err_to_name(err));
    }
    err = serial_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Serial start failed (%s)", esp_err_to_name(err));
    }
    err = button_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Button start failed (%s)", esp_err_to_name(err));
    }
#if CONFIG_AIRFROG_QEMU_ETHERNET
    err = qemu_eth_start();
#else
    err = wifi_start(AP_AFTER_MS, server_hostname());
#endif
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Network start failed (%s)", esp_err_to_name(err));
    }
}
