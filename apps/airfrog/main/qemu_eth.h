// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// QEMU's OpenCores Ethernet, for testing without WiFi.

#ifndef QEMU_ETH_H
#define QEMU_ETH_H

#include <stdbool.h>

#include "esp_err.h"

esp_err_t qemu_eth_start(void);

// Whether the Ethernet has an IPv4 address, which stands in for the station
// having joined its network.
bool qemu_eth_joined(void);

#endif
