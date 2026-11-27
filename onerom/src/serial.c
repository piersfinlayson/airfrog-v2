// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The serial firmware: a USB serial port on four One ROM legs wired to J2. A
// PIO UART transmits on the TX leg and receives on the RX leg at the baud rate
// the host sets. The DTR and RTS legs follow the host's DTR and RTS, low while
// each is set, as a USB serial adapter's do. Setting 1200 baud reboots the MCU
// into BOOTSEL mode, as pico-sdk's USB serial does. It runs from RAM.

#include <stdbool.h>
#include <stdint.h>

#include "hardware/gpio.h"
#include "hardware/pio.h"
#include "pico/bootrom.h"
#include "settings.h"
#include "tusb.h"
#include "uart.pio.h"

#define DEFAULT_BAUD 115200u
// pico-sdk's PICO_STDIO_USB_RESET_MAGIC_BAUD_RATE.
#define BOOTSEL_BAUD 1200u

// The TX and RX legs each have their own PIO block, so each block's GPIO base
// can reach its leg.
static PIO tx_pio = pio0;
static PIO rx_pio = pio1;
static uint tx_sm, rx_sm;

static bool valid(uint8_t gpio) {
    return gpio < NUM_BANK0_GPIOS;
}

// A PIO block reaches 32 GPIOs from its base.
static void reach(PIO pio, uint8_t gpio) {
    if (gpio >= 32) {
        pio_set_gpio_base(pio, 16);
    }
}

static void control_init(uint8_t gpio) {
    gpio_init(gpio);
    gpio_put(gpio, 1);
    gpio_set_dir(gpio, GPIO_OUT);
}

void tud_cdc_line_coding_cb(uint8_t itf, const cdc_line_coding_t *coding) {
    (void)itf;
    if (coding->bit_rate == BOOTSEL_BAUD) {
        reset_usb_boot(0, 0);
    }
    if (coding->bit_rate) {
        uart_set_baud(tx_pio, tx_sm, coding->bit_rate);
        uart_set_baud(rx_pio, rx_sm, coding->bit_rate);
    }
}

void tud_cdc_line_state_cb(uint8_t itf, bool dtr, bool rts) {
    (void)itf;
    gpio_put(settings.dtr, !dtr);
    gpio_put(settings.rts, !rts);
}

int main(void) {
    if (settings.magic != AF_RECOVERY_SETTINGS_MAGIC || !valid(settings.tx) ||
        !valid(settings.rx) || !valid(settings.dtr) || !valid(settings.rts)) {
        for (;;) {
        }
    }
    control_init(settings.dtr);
    control_init(settings.rts);
    reach(tx_pio, settings.tx);
    reach(rx_pio, settings.rx);
    uint tx = pio_add_program(tx_pio, &uart_tx_program);
    uint rx = pio_add_program(rx_pio, &uart_rx_program);
    tx_sm = pio_claim_unused_sm(tx_pio, true);
    rx_sm = pio_claim_unused_sm(rx_pio, true);
    uart_tx_program_init(tx_pio, tx_sm, tx, settings.tx);
    uart_rx_program_init(rx_pio, rx_sm, rx, settings.rx);
    uart_set_baud(tx_pio, tx_sm, DEFAULT_BAUD);
    uart_set_baud(rx_pio, rx_sm, DEFAULT_BAUD);
    tusb_init();
    for (;;) {
        tud_task();
        while (tud_cdc_available() && !pio_sm_is_tx_fifo_full(tx_pio, tx_sm)) {
            uint8_t b;
            tud_cdc_read(&b, 1);
            pio_sm_put(tx_pio, tx_sm, b);
        }
        while (!pio_sm_is_rx_fifo_empty(rx_pio, rx_sm) && tud_cdc_write_available()) {
            tud_cdc_write_char((char)(pio_sm_get(rx_pio, rx_sm) >> 24));
        }
        tud_cdc_write_flush();
    }
}
