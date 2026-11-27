// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The SWD pins, for swdhost. Call each function from the same task.

#ifndef PROBE_H
#define PROBE_H

#include <stdint.h>

#include "swdhost.h"

#define PROBE_KHZ_DEFAULT 1000u

// Starts driving SWCLK and SWDIO, unless they are driven already, and returns
// the port for swdhost. Returns NULL when the GPIO can't be set up.
const swd_port_t *probe_port(uint32_t khz);

// Stops driving SWCLK and SWDIO and leaves them floating, so they don't change
// how a target that reads those pins as it boots reads them.
void probe_release(void);

#endif
