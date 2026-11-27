// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// QEMU's OpenCores Ethernet, for testing without WiFi.

#ifndef QEMU_ETH_H
#define QEMU_ETH_H

#include "esp_err.h"

esp_err_t qemu_eth_start(void);

#endif
