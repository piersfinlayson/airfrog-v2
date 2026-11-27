// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

#include "button.h"

#include "board.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "recovery.h"
#include "server.h"

#define POLL_MS 50

static void button_task(void *arg) {
    (void)arg;
    recovery_press_t press = {0};
    for (;;) {
        if (recovery_press(&press, board_recovery_now(), POLL_MS)) {
            server_button();
        }
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}

esp_err_t button_start(void) {
    return xTaskCreate(button_task, "button", 2048, NULL, 2, NULL) == pdPASS
               ? ESP_OK
               : ESP_ERR_NO_MEM;
}
