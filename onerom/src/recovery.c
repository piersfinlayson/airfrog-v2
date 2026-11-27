// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The recovery firmware: the target's side of docs/recovery-protocol.md on a
// One ROM. Every GPIO it doesn't use stays an input.

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "hardware/flash.h"
#include "hardware/gpio.h"
#include "hardware/i2c.h"
#include "hardware/irq.h"
#include "hardware/timer.h"
#include "oricp.h"
#include "pico/bootrom.h"
#include "pico/time.h"
#include "recovery.h"
#include "relay.h"
#include "request.h"
#include "settings.h"

#define FLASH_BASE 0x10000000u
#define I2C_HZ 400000u
// The LED blinks at this half period while waiting for Airfrog.
#define BLINK_US 250000u
// Time for Airfrog to read the result's status before One ROM reboots.
#define REBOOT_DELAY_MS 10u

static oricp_t dev;
static i2c_inst_t *i2c;
// A transaction is in progress.
static bool active;

static bool valid(uint8_t gpio) {
    return gpio < NUM_BANK0_GPIOS;
}

// The status LED is lit by driving its GPIO low, as One ROM's firmware
// drives it on every board.
static void led_init(void) {
    if (valid(settings.led)) {
        gpio_init(settings.led);
        gpio_put(settings.led, 1);
        gpio_set_dir(settings.led, GPIO_OUT);
    }
}

static void led(bool on) {
    if (valid(settings.led)) {
        gpio_put(settings.led, !on);
    }
}

static bool requested(void) {
    return memcmp((const void *)AF_RECOVERY_REQUEST_ADDR, AF_RECOVERY_REQUEST_MAGIC, 4) == 0;
}

// Pulls the lines low whose bit is set in mask and releases the others.
static void pull(uint64_t mask) {
    uint64_t lines = 1ull << settings.sel_a | 1ull << settings.sel_b;
    gpio_set_dir_masked64(lines, mask);
}

static uint64_t phase_mask(char phase) {
    uint64_t a = 1ull << settings.sel_a;
    uint64_t b = 1ull << settings.sel_b;
    return phase == 'A' ? a : phase == 'B' ? b : a | b;
}

static void wait_until(uint32_t t) {
    while ((int32_t)(time_us_32() - t) < 0) {
    }
}

// Sends the pattern until Airfrog acknowledges it, then releases the lines and
// waits for both to read high. False when Airfrog doesn't acknowledge it
// within ORICP_ACK_WAIT_MS.
static bool pattern(void) {
    uint32_t t = time_us_32();
    uint32_t start = t;
    uint32_t blink = t;
    bool on = true;
    for (unsigned n = 0;; n++) {
        if (t - start >= ORICP_ACK_WAIT_MS * 1000u) {
            pull(0);
            return false;
        }
        char phase = RECOVERY_SEQUENCE[n % (sizeof(RECOVERY_SEQUENCE) - 1)];
        pull(phase_mask(phase));
        if (phase == 'B') {
            wait_until(t + RECOVERY_ACK_READ_US);
            if (!gpio_get(settings.sel_a)) {
                break;
            }
        }
        if (t - blink >= BLINK_US) {
            blink = t;
            on = !on;
            led(on);
        }
        t += RECOVERY_PHASE_US;
        wait_until(t);
    }
    pull(0);
    while (!gpio_get(settings.sel_a) || !gpio_get(settings.sel_b)) {
    }
    return true;
}

static uint8_t dev_read(void *ctx, uint32_t addr) {
    (void)ctx;
    return *(const volatile uint8_t *)addr;
}

// The I2C interrupt runs from RAM during the program. The header's page is
// read uncached, as the XIP cache can hold it from before the program.
static bool dev_result(void *ctx, uint32_t result) {
    (void)ctx;
    const uint8_t *header =
        (const uint8_t *)(XIP_NOCACHE_NOALLOC_BASE + AF_RECOVERY_REQUEST_ADDR - FLASH_BASE);
    uint8_t page[ORICP_PAGE];
    oricp_result_page(header, result, page);
    flash_range_program(AF_RECOVERY_REQUEST_ADDR - FLASH_BASE, page, sizeof(page));
    return memcmp(header, page, sizeof(page)) == 0;
}

// Reads the timer itself, as pico-sdk's time functions are in flash.
static uint32_t __not_in_flash_func(dev_now)(void *ctx) {
    (void)ctx;
    uint32_t hi, lo;
    do {
        hi = timer_hw->timerawh;
        lo = timer_hw->timerawl;
    } while (hi != timer_hw->timerawh);
    return (uint32_t)((((uint64_t)hi << 32) | lo) / 1000u);
}

// Not const, so it is in RAM for the I2C interrupt.
static oricp_ops_t dev_ops = {
    .read = dev_read,
    .result = dev_result,
    .now_ms = dev_now,
};

// Received bytes go to the device before a start or stop ends their
// transaction, and a read request follows both.
static void __not_in_flash_func(i2c_irq)(void) {
    i2c_hw_t *hw = i2c_get_hw(i2c);
    uint32_t stat = hw->intr_stat;
    while (hw->rxflr) {
        oricp_receive(&dev, (uint8_t)hw->data_cmd);
        active = true;
    }
    if (stat & (I2C_IC_INTR_STAT_R_START_DET_BITS | I2C_IC_INTR_STAT_R_STOP_DET_BITS |
                I2C_IC_INTR_STAT_R_TX_ABRT_BITS)) {
        (void)hw->clr_start_det;
        (void)hw->clr_stop_det;
        (void)hw->clr_tx_abrt;
        if (active) {
            oricp_finish(&dev);
            active = false;
        }
    }
    if (stat & I2C_IC_INTR_STAT_R_RD_REQ_BITS) {
        (void)hw->clr_rd_req;
        hw->data_cmd = oricp_request(&dev);
        active = true;
    }
}

// SEL_A and SEL_B are an SDA and SCL pair of one I2C block. SDA is the even
// GPIO.
static void i2c_device(void) {
    uint8_t sda = settings.sel_a % 2 == 0 ? settings.sel_a : settings.sel_b;
    uint8_t scl = sda == settings.sel_a ? settings.sel_b : settings.sel_a;
    i2c = i2c_get_instance((sda / 2) % 2);
    oricp_init(&dev, &dev_ops);
    i2c_init(i2c, I2C_HZ);
    i2c_set_slave_mode(i2c, true, AF_I2C_ADDRESS);
    gpio_set_function(sda, GPIO_FUNC_I2C);
    gpio_set_function(scl, GPIO_FUNC_I2C);
    i2c_get_hw(i2c)->intr_mask =
        I2C_IC_INTR_MASK_M_RX_FULL_BITS | I2C_IC_INTR_MASK_M_RD_REQ_BITS |
        I2C_IC_INTR_MASK_M_TX_ABRT_BITS | I2C_IC_INTR_MASK_M_STOP_DET_BITS |
        I2C_IC_INTR_MASK_M_START_DET_BITS;
    unsigned irq = I2C0_IRQ + i2c_get_index(i2c);
    irq_set_exclusive_handler(irq, i2c_irq);
    irq_set_enabled(irq, true);
}

// Records One ROM's own result and restarts into the USB bootloader. The I2C
// device stops first, so a late READ from Airfrog can't reach flash during the
// write.
static void record(uint32_t result) {
    if (i2c) {
        irq_set_enabled(I2C0_IRQ + i2c_get_index(i2c), false);
        i2c_deinit(i2c);
    }
    dev_result(NULL, result);
    reset_usb_boot(0, 0);
}

static void line_init(uint8_t gpio) {
    gpio_init(gpio);
    gpio_disable_pulls(gpio);
}

int main(void) {
    led_init();
    if (settings.magic != AF_RECOVERY_SETTINGS_MAGIC || !valid(settings.sel_a) ||
        !valid(settings.sel_b) || !requested()) {
        // Waiting, without a request to run.
        for (bool on = true;; on = !on) {
            led(on);
            sleep_us(BLINK_US);
        }
    }
    line_init(settings.sel_a);
    line_init(settings.sel_b);
    if (!pattern()) {
        record(AF_RECOVERY_ONEROM_NOT_ACKNOWLEDGED);
    }
    led(true);
    i2c_device();
    uint32_t device_ms = dev_now(NULL);
    for (;;) {
        if (oricp_poll(&dev)) {
            sleep_ms(REBOOT_DELAY_MS);
            reset_usb_boot(0, 0);
        }
        uint32_t quiet = oricp_quiet(&dev, device_ms);
        if (quiet) {
            record(quiet);
        }
    }
}
