// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// QEMU's OpenCores Ethernet, for testing without WiFi.

#ifndef QEMU_ETH_H
#define QEMU_ETH_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

esp_err_t qemu_eth_start(void);

// Whether the Ethernet has an IPv4 address, which stands in for the station
// having joined its network.
bool qemu_eth_joined(void);

// Which of a client's TCP segments are dropped as they arrive, as though
// they were lost.
typedef enum {
    QEMU_DROP_NONE,
    QEMU_DROP_ALL,
    // Those without data, so its requests arrive and its acknowledgements of
    // the responses don't.
    QEMU_DROP_ACKS,
    // Those without data but one a second, as on a slow link.
    QEMU_DROP_SLOW,
} qemu_drop_t;

// Sets what is dropped of the client at port. Port 0 ends every drop.
void qemu_eth_drop(uint16_t port, qemu_drop_t mode);

#endif
