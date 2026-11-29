// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The extension task's interface for the WASM API's functions (natives).
//
// Each api_*.c file defines an ext_api_t with its natives and what a module
// releases when it stops, and runtime.c lists it in apis[]. A native runs on
// the extension task during one of the module's callbacks. Pointer arguments
// are module addresses, checked and converted with ext_ptr(). An invalid one
// makes the callback trap, which stops the module with reason CRASHED.
//
// An event from another task reaches a module through ext_post(), whose
// function runs on the extension task and calls the module with ext_call().
// Work a native leaves until its callback has returned, for example a flash
// write, goes through ext_defer().

#ifndef AF_EXT_NATIVE_H
#define AF_EXT_NATIVE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "airfrog_ext.h"
#include "extensions.h"
#include "module.h"
#include "wasm_export.h"

// The module's exports Airfrog calls.
typedef enum ext_export {
    EXT_START,
    EXT_CALL_TIMER,
    EXT_CALL_TARGET,
    EXT_CALL_DONE,
    EXT_CALL_COMMAND,
    EXT_CALL_DISCONNECT,
    EXT_CALL_SOCKET,
    EXT_EXPORTS,
} ext_export_t;

typedef struct ext_values_op ext_values_op_t;
typedef struct ext_target_op ext_target_op_t;
typedef struct ext_rgb_op ext_rgb_op_t;

typedef struct ext_module {
    // Unique while Airfrog runs, so a stale reference finds nothing.
    uint32_t id;
    char name[AF_EXT_NAME_MAX + 1];
    char ns[AF_EXT_NS_MAX];
    wasm_module_inst_t inst;
    wasm_exec_env_t env;
    wasm_function_inst_t exports[EXT_EXPORTS];
    af_mod_t mod;
    // afx_stop() was called.
    bool stopping;
    // The command being handled, while its handler runs. reply is a message
    // buffer from malloc() with reply_len bytes at AF_HEADER_LEN, or NULL.
    bool in_command;
    uint8_t *reply;
    size_t reply_len;
    // The save or delete in progress, or NULL.
    ext_values_op_t *values_op;
    // The target command or IDENTIFY in progress, or NULL.
    ext_target_op_t *target_op;
    // The afx_rgb_set() in progress, or NULL.
    ext_rgb_op_t *rgb_op;
    // afx_release() was called while a target command under the claim ran.
    // The claim ends when the command completes.
    bool release_due;
    // The target state event handler hasn't had the current state since
    // afx_on_target().
    bool target_first;
} ext_module_t;

typedef struct ext_api {
    // WAMR sorts the array when it is registered.
    NativeSymbol *natives;
    uint32_t count;
    // Releases what the module holds when it stops, without calling it.
    // NULL when the API doesn't hold anything.
    void (*stop)(ext_module_t *m);
    // Runs on the extension task between its events. Returns whether it
    // called a module or has more to do. NULL when the API doesn't have
    // events of its own.
    bool (*poll)(void);
} ext_api_t;

extern const ext_api_t ext_api_module;
extern const ext_api_t ext_api_clients;
extern const ext_api_t ext_api_values;
extern const ext_api_t ext_api_airfrog;
extern const ext_api_t ext_api_target;
extern const ext_api_t ext_api_net;
extern const ext_api_t ext_api_leds;

// The module whose callback called the native.
ext_module_t *ext_module(wasm_exec_env_t env);

// The running module of that id or name, or NULL.
ext_module_t *ext_module_by_id(uint32_t id);
ext_module_t *ext_module_by_name(const char *name, size_t len);

// Calls fn for each running module. fn may stop the module it is called
// for.
void ext_each(void (*fn)(ext_module_t *m, void *arg), void *arg);

// The native address of len bytes of module memory at app. Returns NULL,
// and makes the callback trap, when they aren't all module memory.
void *ext_ptr(ext_module_t *m, uint32_t app, uint32_t len);

// Calls the export with its arguments in argv. When data isn't NULL, len
// bytes of it are copied into the module's memory for the call and their
// module address is argv[data_arg]. A trap, a call over the time limit,
// afx_stop() or nothing left that can call the module stops it. Returns
// whether the module is still running.
bool ext_call(ext_module_t *m, ext_export_t e, uint32_t *argv,
              const void *data, uint32_t len, uint32_t data_arg);

// Calls afx_call_done() with fn's function and ctx.
bool ext_call_done(ext_module_t *m, af_mod_fn_t fn, afx_err_t status,
                   const void *data, uint32_t len);

// Runs fn on the extension task with arg. From any task except the
// extension task. Returns false, without running fn, when the extension
// task's queue is full.
bool ext_post(void (*fn)(void *arg), void *arg);

// Runs fn with the module and arg on the extension task after the current
// callback has returned, before any other event. When the module stops
// first, fn is called with m NULL so it can free arg. Returns false when
// memory can't be allocated.
bool ext_defer(ext_module_t *m, void (*fn)(ext_module_t *m, void *arg),
               void *arg);

// The ext_host_t ext_rt_start() was started with.
const struct ext_host *ext_host(void);

int64_t ext_now_ms(void);

// Between pieces of work in a task that can run for long stretches: waits a
// tick at a time while an idle task hasn't run for a while, so ESP-IDF's
// task watchdog doesn't fire. *retry_ms is the caller's, 0 at first. It
// holds off the next wait when tasks above keep an idle task from running.
void ext_idle_time(int64_t *retry_ms);

// Whether allocating len bytes for a module leaves Airfrog at least 48 KB of
// internal RAM free, besides what ext_reserve() has set aside.
bool ext_room(size_t len);

// Sets aside len bytes, if ext_room(len), for allocations that are made
// later or by another task. ext_unreserve() returns them once allocated, or
// once they can't be.
bool ext_reserve(size_t len);
void ext_unreserve(size_t len);
// Sets aside len bytes again, without checking, before memory that a
// reservation covered is freed.
void ext_rereserve(size_t len);

#endif
