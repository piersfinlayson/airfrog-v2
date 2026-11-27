// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The I2C buses to One ROM's I2C device on J1-10 and J1-8, with SDA on
// either. Using one bus releases the other's pins.

#ifndef I2C_BUS_H
#define I2C_BUS_H

#include <stdbool.h>

#include "relay.h"

const af_bus_t *i2c_bus(bool sda_j1_10);

// Releases the bus and floats its pins.
void i2c_bus_stop(void);

#endif
