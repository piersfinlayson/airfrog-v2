// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

#include "i2c_bus.h"

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "pins.h"
#include "sdkconfig.h"

#define I2C_HZ 400000
// How long the firmware may hold SCL, AF_SILENT_MS. ESP-IDF rounds it up to
// a power of two of the 40 MHz clock, 2^27 cycles or about 3.4 s.
#define SCL_WAIT_US (AF_SILENT_MS * 1000)
// Longer than SCL_WAIT_US, so a transaction the firmware holds ends with the
// I2C controller's timeout.
#define XFER_TIMEOUT_MS (AF_SILENT_MS + 2000)

typedef enum sda {
    SDA_NONE,
    SDA_J1_10,
    SDA_J1_8,
} sda_t;

#if CONFIG_AIRFROG_QEMU_TARGET
// QEMU's C3 doesn't emulate I2C, where each transaction would wait for its
// timeout, and the simulated RP2350 doesn't have an I2C device.
#define I2C_PRESENT false
#else
#define I2C_PRESENT true
#endif

static i2c_master_bus_handle_t bus;
static i2c_master_dev_handle_t i2c_dev;
// The SDA line of the configured bus.
static sda_t configured = SDA_NONE;

static void float_pin(int pin) {
    const gpio_config_t cfg = {
        .pin_bit_mask = 1ull << pin,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&cfg);
}

static void i2c_unconfigure(void) {
    if (i2c_dev) {
        i2c_master_bus_rm_device(i2c_dev);
        i2c_dev = NULL;
    }
    if (bus) {
        i2c_del_master_bus(bus);
        bus = NULL;
    }
    if (configured != SDA_NONE) {
        float_pin(PIN_J1_10);
        float_pin(PIN_J1_8);
    }
    configured = SDA_NONE;
}

static bool i2c_configure(sda_t sda) {
    if (configured == sda) {
        return true;
    }
    i2c_unconfigure();
    bool sda_j1_10 = sda == SDA_J1_10;
    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = -1,
        .sda_io_num = sda_j1_10 ? PIN_J1_10 : PIN_J1_8,
        .scl_io_num = sda_j1_10 ? PIN_J1_8 : PIN_J1_10,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
    };
    if (i2c_new_master_bus(&bus_cfg, &bus) != ESP_OK) {
        return false;
    }
    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = AF_I2C_ADDRESS,
        .scl_speed_hz = I2C_HZ,
        .scl_wait_us = SCL_WAIT_US,
    };
    if (i2c_master_bus_add_device(bus, &dev_cfg, &i2c_dev) != ESP_OK) {
        configured = sda;
        i2c_unconfigure();
        return false;
    }
    // The firmware may be part way through a transaction from the other
    // orientation.
    i2c_master_bus_reset(bus);
    configured = sda;
    return true;
}

static bool bus_write(void *ctx, uint8_t ptr, const uint8_t *data,
                      size_t len) {
    if (!I2C_PRESENT || !i2c_configure((sda_t)(intptr_t)ctx)) {
        return false;
    }
    i2c_master_transmit_multi_buffer_info_t parts[2] = {
        {.write_buffer = &ptr, .buffer_size = 1},
        {.write_buffer = (uint8_t *)data, .buffer_size = len},
    };
    return i2c_master_multi_buffer_transmit(i2c_dev, parts, len ? 2 : 1,
                                            XFER_TIMEOUT_MS) == ESP_OK;
}

static bool bus_read(void *ctx, uint8_t ptr, uint8_t *buf, size_t len) {
    if (!I2C_PRESENT || !i2c_configure((sda_t)(intptr_t)ctx)) {
        return false;
    }
    return i2c_master_transmit_receive(i2c_dev, &ptr, 1, buf, len,
                                       XFER_TIMEOUT_MS) == ESP_OK;
}

// ESP-IDF fails a transaction the firmware didn't acknowledge and one that
// timed out with the same error, so the bus is recovered after either.
static void bus_recover(void *ctx) {
    (void)ctx;
    if (bus) {
        i2c_master_bus_reset(bus);
    }
}

static int64_t bus_now_ms(void *ctx) {
    (void)ctx;
    return esp_timer_get_time() / 1000;
}

static void sleep_ms(void *ctx, uint32_t ms) {
    (void)ctx;
    TickType_t ticks = pdMS_TO_TICKS(ms);
    vTaskDelay(ticks ? ticks : 1);
}

static bool bus_cancelled(void *ctx) {
    (void)ctx;
    return false;
}

static const af_bus_t buses[2] = {
    {(void *)(intptr_t)SDA_J1_10, bus_write, bus_read, bus_recover,
     bus_now_ms, sleep_ms, bus_cancelled},
    {(void *)(intptr_t)SDA_J1_8, bus_write, bus_read, bus_recover,
     bus_now_ms, sleep_ms, bus_cancelled},
};

const af_bus_t *i2c_bus(bool sda_j1_10) {
    return sda_j1_10 ? &buses[0] : &buses[1];
}

void i2c_bus_stop(void) {
    i2c_unconfigure();
}
