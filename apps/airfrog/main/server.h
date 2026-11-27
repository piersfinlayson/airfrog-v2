// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Airfrog's home page and the WebSocket protocol at /api/ws.

#ifndef SERVER_H
#define SERVER_H

#include <stdbool.h>

#include "esp_err.h"
#include "serial.h"

// Starts the extension store and the target's task too. On a recovery boot no
// extension's WASM module starts. Call it after nvs_flash_init().
esp_err_t server_start(bool recovery_boot);

// Airfrog's hostname, from server_start().
const char *server_hostname(void);

// Handles the line in `serial` in the server's task, as af_serial_request() does,
// and what follows the command.
void server_serial(af_serial_t *serial, af_serial_result_t *result);

// The recovery button was held for 3 s. AP mode starts, and the access point
// has the rights of one started with the recovery button for 5 minutes.
void server_button(void);

#endif
