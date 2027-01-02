// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Running low on the RAM WiFi receives into.

#ifndef LOW_MEMORY_H
#define LOW_MEMORY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Starts ending the stalled connections to port when memory is very low.
void low_memory_start(uint16_t port);

// Whether memory is too low for another WebSocket.
bool low_memory(void);

// Whether memory is too low for an HTTP response, and stalled connections are
// being ended.
bool very_low_memory(void);

// How many stalled connections have been ended, and closed ones freed, since
// the last call.
void low_memory_ended(unsigned *stalled, unsigned *closed);

// QEMU builds only: the free RAM to act on in place of the real figure, or 0
// for the real one.
void low_memory_pretend(size_t bytes);

#endif
