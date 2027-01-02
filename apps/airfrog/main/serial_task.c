// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// J2 is the console UART. The log is written through stdout, as is each
// response line, so neither splits the other.

#include "serial_task.h"

#include <stdio.h>
#include <stdlib.h>

#include "driver/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "serial.h"
#include "server.h"

#define SERIAL_UART CONFIG_ESP_CONSOLE_UART_NUM
#define RX_BUFFER 2048
// The Mini is short of RAM.
#if defined(AF_MODEL_MINI)
#define STACK 2560
#else
#define STACK 4096
#endif

static const char *TAG = "serial";

static af_serial_t serial;
static af_serial_result_t result;

static void serial_task(void *arg) {
    (void)arg;
    uint8_t buf[256];
    for (;;) {
        // uart_read_bytes() waits for all the bytes it is asked for, so it
        // waits for one, then reads what else has arrived.
        int n = uart_read_bytes(SERIAL_UART, buf, 1, portMAX_DELAY);
        size_t more = 0;
        if (n == 1 && uart_get_buffered_data_len(SERIAL_UART, &more) == ESP_OK &&
            more > 0) {
            size_t room = sizeof(buf) - 1;
            int m = uart_read_bytes(SERIAL_UART, buf + 1,
                                    more < room ? more : room, 0);
            n += m > 0 ? m : 0;
        }
        for (int i = 0; i < n; i++) {
            if (!af_serial_feed(&serial, buf[i])) {
                continue;
            }
            server_serial(&serial, &result);
            if (result.why[0]) {
                ESP_LOGW(TAG, "Request ignored (%s)", result.why);
            }
            if (result.unsent) {
                ESP_LOGW(TAG, "Request ran but its response wasn't sent "
                              "(no memory)");
            }
            if (result.reply) {
                fwrite(result.reply, 1, result.reply_len, stdout);
                fflush(stdout);
                free(result.reply);
            }
        }
    }
}

esp_err_t serial_start(void) {
    esp_err_t err = uart_driver_install(SERIAL_UART, RX_BUFFER, 0, 0, NULL, 0);
    if (err != ESP_OK) {
        return err;
    }
    // Bytes sent while Airfrog boots, before the driver starts, overflow the
    // UART's receive buffer. On the ESP32-C3 its byte count then falls behind
    // what it holds, and the last bytes of every request stay in it until more
    // arrive. Clearing the input here puts the count right.
    uart_flush_input(SERIAL_UART);
    return xTaskCreate(serial_task, "serial", STACK, NULL, 5, NULL) == pdPASS
               ? ESP_OK
               : ESP_ERR_NO_MEM;
}
