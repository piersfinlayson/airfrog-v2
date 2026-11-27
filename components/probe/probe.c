// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

#include "probe.h"

#include "driver/dedic_gpio.h"
#include "driver/gpio.h"
#include "pins.h"
#include "swdhost.h"

static swd_esp_t esp;

static void float_pin(int pin) {
    const gpio_config_t cfg = {
        .pin_bit_mask = 1ull << pin,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&cfg));
}

// swdhost doesn't have a function that undoes swd_esp_init(), so this deletes
// its dedicated GPIO bundles. Deleting a bundle disables its pins' outputs.
static void delete_bundles(void) {
    if (esp.clk_bundle) {
        ESP_ERROR_CHECK(dedic_gpio_del_bundle(esp.clk_bundle));
        esp.clk_bundle = NULL;
    }
    if (esp.dio_bundle) {
        ESP_ERROR_CHECK(dedic_gpio_del_bundle(esp.dio_bundle));
        esp.dio_bundle = NULL;
    }
}

void probe_release(void) {
    delete_bundles();
    float_pin(PIN_J1_5);
    float_pin(PIN_J1_3);
}

const swd_port_t *probe_port(uint32_t max_khz) {
    if (!esp.clk_bundle) {
        if (swd_esp_init(&esp, PIN_J1_5, PIN_J1_3, max_khz) != ESP_OK) {
            probe_release();
            return NULL;
        }
    }
    return &esp.port;
}
