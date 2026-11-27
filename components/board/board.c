// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// PIN_J1_4_DRV and PIN_J1_6_DRV each drive an N-MOSFET's gate, and a high
// gate pulls J1-4 or J1-6 low. Each gate's output level is set low before its
// output is enabled, so neither goes high until a line is held.
//
// J1-10 and J1-8 have pull-ups on the board. They start as inputs, and each
// app uses them with its own driver.

#include "board.h"

#include "driver/gpio.h"
#include "esp_rom_sys.h"
#include "pins.h"
#include "probe.h"

#define RECOVERY_SETTLE_US 1000u

static bool recovery_at_boot;

static int line_pin(board_line_t line) {
    return line == BOARD_J1_4 ? PIN_J1_4_DRV : PIN_J1_6_DRV;
}

// gpio_output_enable() turns the output on before it selects the GPIO
// function. Configuring the pin as an input first selects the GPIO function
// with the output off, so the output can't come on in any other function.
static void drive_low_output(int pin) {
    const gpio_config_t cfg = {
        .pin_bit_mask = 1ull << pin,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&cfg));
    ESP_ERROR_CHECK(gpio_set_level(pin, 0));
    ESP_ERROR_CHECK(gpio_set_direction(pin, GPIO_MODE_OUTPUT));
}

static void input(int pin) {
    const gpio_config_t cfg = {
        .pin_bit_mask = 1ull << pin,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&cfg));
}

void board_init(void) {
    drive_low_output(PIN_J1_4_DRV);
    drive_low_output(PIN_J1_6_DRV);
    input(PIN_J1_10);
    input(PIN_J1_8);
    probe_release();

    const gpio_config_t cfg = {
        .pin_bit_mask = 1ull << PIN_RECOVERY,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&cfg));
    esp_rom_delay_us(RECOVERY_SETTLE_US);
    recovery_at_boot = board_recovery_now();
}

void board_hold(board_line_t line) {
    if (line == BOARD_J1_4) {
        probe_release();
    }
    gpio_set_level(line_pin(line), 1);
}

void board_release(board_line_t line) {
    gpio_set_level(line_pin(line), 0);
}

bool board_recovery_at_boot(void) {
    return recovery_at_boot;
}

bool board_recovery_now(void) {
    return gpio_get_level(PIN_RECOVERY) == 0;
}
