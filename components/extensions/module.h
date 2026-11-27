// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// A WASM module's timers, event handlers, operations and the clients that
// sent it commands, and the saved values quota. It doesn't depend on ESP-IDF
// or WAMR. The extension task calls every function.

#ifndef AF_MODULE_H
#define AF_MODULE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "proto.h"

// A timer period under this runs at this.
#define AF_MOD_TIMER_MIN_MS 50u

// A saved value's flash use is its length rounded up to this, plus
// AF_VALUE_OVERHEAD.
#define AF_VALUE_ROUND 32u
#define AF_VALUE_OVERHEAD 96u

typedef enum af_mod_handler {
    AF_MOD_ON_COMMAND,
    AF_MOD_ON_DISCONNECT,
    AF_MOD_ON_TARGET,
    AF_MOD_HANDLERS,
} af_mod_handler_t;

// A function in the module's function table, and the ctx pointer the module
// registered with it.
typedef struct af_mod_fn {
    uint32_t fn;
    uint32_t ctx;
} af_mod_fn_t;

typedef struct af_mod_timer {
    int32_t handle;
    uint32_t period_ms;
    bool repeat;
    af_mod_fn_t fn;
    int64_t due_ms;
} af_mod_timer_t;

typedef enum af_mod_timer_stop {
    AF_MOD_TIMER_OK,
    // The timer has fired or been stopped.
    AF_MOD_TIMER_STOPPED,
    // Not a handle af_mod_timer_start() returned.
    AF_MOD_TIMER_INVALID,
} af_mod_timer_stop_t;

typedef struct af_mod {
    af_mod_timer_t *timers;
    size_t timer_count;
    size_t timer_room;
    int32_t timers_issued;
    bool handler_set[AF_MOD_HANDLERS];
    af_mod_fn_t handler[AF_MOD_HANDLERS];
    // Operations started whose completion callback hasn't been called.
    unsigned ops;
    unsigned sockets;
    int32_t sockets_issued;
    // Clients that have sent the module a command and haven't disconnected.
    int32_t clients[AF_MAX_SESSIONS];
    size_t client_count;
} af_mod_t;

// Frees the timers and clears the module.
void af_mod_clear(af_mod_t *m);

// Whether nothing can call the module again: it doesn't have a timer, a
// socket, an event handler or an operation in progress.
bool af_mod_idle(const af_mod_t *m);

// The bytes af_mod_timer_start() allocates for the next timer.
size_t af_mod_timer_cost(const af_mod_t *m);

// Starts a timer that fires ms from now_ms. Returns false when memory can't
// be allocated.
bool af_mod_timer_start(af_mod_t *m, int64_t now_ms, uint32_t ms, bool repeat,
                        af_mod_fn_t fn, int32_t *handle);

af_mod_timer_stop_t af_mod_timer_stop(af_mod_t *m, int32_t handle);

// The earliest timer's due time. Returns false when there isn't a timer.
bool af_mod_timer_next(const af_mod_t *m, int64_t *due_ms);

// Copies a timer due at now_ms to *timer and returns true. A repeating timer
// is due again a period later, or a period from now_ms when it has fallen a
// period behind. A one-shot timer ends.
bool af_mod_timer_due(af_mod_t *m, int64_t now_ms, af_mod_timer_t *timer);

void af_mod_client_add(af_mod_t *m, int32_t client);

// Returns whether the client had sent the module a command.
bool af_mod_client_remove(af_mod_t *m, int32_t client);

// Whether key is 1 to AFX_VALUE_KEY_MAX ASCII letters, digits, '-' and '_'.
bool af_value_key_valid(const char *key);

// The quota a value of len bytes uses.
uint32_t af_value_cost(uint32_t len);

#endif
