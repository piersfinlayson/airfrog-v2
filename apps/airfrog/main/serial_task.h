// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Reads messages on J2's RX, docs/websocket-protocol.md "Over serial".

#ifndef SERIAL_TASK_H
#define SERIAL_TASK_H

#include "esp_err.h"

esp_err_t serial_start(void);

#endif
