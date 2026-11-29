// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The extension task, which runs installed extensions' WASM modules with WAMR.
// It owns every module and runs one callback at a time across all modules.
// Other tasks reach it through the functions below, which never wait for it.

#ifndef AF_EXT_RUNTIME_H
#define AF_EXT_RUNTIME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "command.h"
#include "esp_err.h"
#include "extensions.h"

typedef enum ext_client {
    EXT_CLIENT_OPEN,
    EXT_CLIENT_CLOSED,
    // Not a handle Airfrog has provided for a client.
    EXT_CLIENT_INVALID,
} ext_client_t;

// Bytes reply and notify allocate to queue a message, besides the message.
#define EXT_HOST_QUEUE_COST 32u
// Bytes target_submit allocates for a job, besides its copy of the request
// and its AF_MAX_REPLY-byte reply buffer.
#define EXT_HOST_JOB_COST 128u

// The HTTP server's functions the extension task calls. A client handle is
// the session's number, which isn't reused.
typedef struct ext_host {
    // Responds to the session's EXT_CMD with ERROR error, or with the data at
    // msg + AF_HEADER_LEN when error is 0. msg is from malloc(), or NULL when
    // error isn't 0, and the callee frees it.
    void (*reply)(uint32_t session, af_err_t error, uint8_t *msg, size_t len);
    // Sends EXT_NOTIFY with the payload at msg + AF_HEADER_LEN to the client,
    // or to every logged in client for AFX_ALL_CLIENTS. msg is from malloc()
    // and the callee frees it.
    void (*notify)(int32_t client, uint8_t *msg, size_t len);
    ext_client_t (*client)(int32_t client);
    // Runs the AIRFROG_CMD in req[0..len) as af_command() does, on the
    // server's task, and waits for it. reply holds AF_COMMAND_REPLY_MAX
    // bytes. Returns false when the server's task can't accept the work.
    bool (*airfrog_cmd)(const uint8_t *req, size_t len, uint8_t *reply,
                        af_command_result_t *result);
    // Sets or clears the status LED override, an af_status_led_mode_t, as
    // SET_STATUS_LED does.
    void (*status_led_set)(uint16_t mode);
    // Submits the IDENTIFY or TARGET_CMD payload req[0..len) of message type
    // type to the target's task, under the claim numbered claim or 0. When
    // it has run, ext_rt_target_done() is called with op. Returns the job,
    // or NULL when it can't be submitted.
    void *(*target_submit)(uint16_t type, const uint8_t *req, size_t len,
                           uint32_t claim, void *op);
    // Stops the job as a disconnected client's. ext_rt_target_done() is still
    // called.
    void (*target_cancel)(void *job);
    void (*target_free)(void *job);
    // Writes TARGET's payload, at most AF_TARGET_LEN_MAX bytes. Returns its
    // length.
    size_t (*target_report)(uint8_t *out);
    // af_claim_module(), af_claim_module_number() and
    // af_claim_module_release() on the server's af_core_t. release also ends
    // the module's use of the lines. It returns whether the module held the
    // claim.
    af_err_t (*claim)(uint32_t module, const char *name);
    uint32_t (*claimed)(uint32_t module);
    bool (*release)(uint32_t module);
} ext_host_t;

// Starts WAMR and the extension task.
esp_err_t ext_rt_start(const ext_host_t *host);

// A recovery boot: no module is started, and each is reported as not started
// with reason RECOVERY_BOOT. Called before
// ext_rt_sync().
void ext_rt_recovery_boot(void);

// Starts the module of every extension in the store with a module for this
// model and WAMR version, unless it is running already or has stopped,
// and stops every module whose extension has been updated or removed. The
// saved values of a removed extension are erased once its module has
// stopped. Called after the store starts, before the store's task does, and
// then from the store's task after every install and removal.
void ext_rt_sync(const af_ext_store_t *store);

// Passes EXT_CMD's payload p[0..len), which af_receive() accepted, from the
// session to the module. The response follows through ext_host_t's reply.
// Returns 0, or the ERROR code to respond with at once.
af_err_t ext_rt_command(uint32_t session, const uint8_t *p, size_t len);

// A client has disconnected. Called after ext_host_t's client stops
// reporting it open.
void ext_rt_disconnected(void);

// TARGET's payload has changed. Called from the target's task.
void ext_rt_target_changed(void);

// A job from ext_host_t's target_submit has run, with ERROR error, or with
// reply[0..len) when error is 0. reply is valid until the job is freed.
// Called from the target's task.
void ext_rt_target_done(void *op, af_err_t error, const uint8_t *reply,
                        size_t len);

// GET_EXTENSIONS's state and reason of the module of the extension name,
// whose image is at image_offset.
void ext_rt_state(const char *name, size_t len, uint32_t image_offset,
                  af_wasm_state_t *state, af_wasm_reason_t *reason);

// The end of a module image in [offset, offset + len) that a module still
// runs from, or 0.
uint32_t ext_rt_busy_end(uint32_t offset, uint32_t len);

// WAMR's version: major, minor, patch.
void ext_rt_wamr(uint8_t version[3]);

#endif
