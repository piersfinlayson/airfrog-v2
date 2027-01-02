// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The target functions: the target state event, the claim, target commands
// and IDENTIFY. A module's claim is the AWP claim in the HTTP server's
// af_core_t. A target command or IDENTIFY runs as a job on the target's task,
// as a client's request does, and its result returns to the extension task
// on the finished list.
//
// The target's queue has a place for each module's job. A stopped module's
// job keeps its place until it has finished, so a job waits on the waiting
// list while jobs of modules hold every place.

#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "native.h"
#include "proto.h"
#include "runtime.h"
#include "target.h"

_Static_assert(sizeof(afx_target_t) == 24 &&
                   offsetof(afx_target_t, fw_flags) == 20,
               "afx_target_t has its wasm32 layout");

// A request's fields, as a client's request after the message header.
#define FIELDS_MAX (AF_MAX_REQUEST - AF_HEADER_LEN - AF_TARGET_CMD_HEAD)
#define FIRMWARE_MAX \
    ((AF_MAX_REQUEST - AF_HEADER_LEN - AF_IDENTIFY_HEAD) / sizeof(uint32_t))

struct ext_target_op {
    struct ext_target_op *next;
    uint32_t module;
    af_mod_fn_t done;
    // The number of the claim the request runs under, or 0.
    uint32_t claim;
    bool waiting;
    // The host's job, or NULL when the result was set without one.
    void *job;
    af_err_t error;
    const uint8_t *reply;
    size_t len;
    // The request, of message type type.
    uint16_t type;
    size_t req_len;
    uint8_t req[];
};

static atomic_bool changed;

// The extension task's: jobs submitted that finish() hasn't freed, and the
// waiting list.
static unsigned submitted;
static ext_target_op_t *waiting_head;
static ext_target_op_t *waiting_tail;

static portMUX_TYPE finished_lock = portMUX_INITIALIZER_UNLOCKED;
static ext_target_op_t *finished_head;
static ext_target_op_t *finished_tail;

static void finished_add(ext_target_op_t *op) {
    op->next = NULL;
    taskENTER_CRITICAL(&finished_lock);
    if (finished_tail) {
        finished_tail->next = op;
    } else {
        finished_head = op;
    }
    finished_tail = op;
    taskEXIT_CRITICAL(&finished_lock);
}

static ext_target_op_t *finished_take(void) {
    taskENTER_CRITICAL(&finished_lock);
    ext_target_op_t *op = finished_head;
    if (op) {
        finished_head = op->next;
        if (!finished_head) {
            finished_tail = NULL;
        }
    }
    taskEXIT_CRITICAL(&finished_lock);
    return op;
}

// The extension task is woken without work. It then polls.
static void wake(void) {
    ext_post(NULL, NULL);
}

void ext_rt_target_changed(void) {
    atomic_store(&changed, true);
    wake();
}

void ext_rt_target_done(void *arg, af_err_t error, const uint8_t *reply,
                        size_t len) {
    ext_target_op_t *op = arg;
    op->error = error;
    op->reply = reply;
    op->len = len;
    finished_add(op);
    wake();
}

// ---------------------------------------------------------------------------
// Target state
// ---------------------------------------------------------------------------

static void target_state(afx_target_t *t) {
    uint8_t r[AF_TARGET_LEN_MAX];
    memset(t, 0, sizeof(*t));
    t->size = sizeof(*t);
    // Before the target's task first reports, its state is IDENTIFYING.
    if (ext_host()->target_report(r) < AF_TARGET_HEAD) {
        return;
    }
    t->state = af_get16(r + AF_TARGET_STATE_OFFSET);
    t->swd = af_get16(r + AF_TARGET_SWD_OFFSET);
    t->targetid = af_get32(r + AF_TARGET_TARGETID_OFFSET);
    t->firmware = af_get32(r + AF_TARGET_FIRMWARE_OFFSET);
    t->fw_flags = af_get16(r + AF_TARGET_FW_FLAGS_OFFSET);
}

static void call_target(ext_module_t *m, const afx_target_t *t) {
    m->target_first = false;
    af_mod_fn_t fn = m->mod.handler[AF_MOD_ON_TARGET];
    uint32_t argv[3] = {fn.fn, fn.ctx, 0};
    ext_call(m, EXT_CALL_TARGET, argv, t, sizeof(*t), 2);
}

static void target_changed(ext_module_t *m, void *arg) {
    if (m->mod.handler_set[AF_MOD_ON_TARGET]) {
        call_target(m, arg);
    }
}

static void target_first(ext_module_t *m, void *arg) {
    if (m->target_first && m->mod.handler_set[AF_MOD_ON_TARGET]) {
        afx_target_t t;
        target_state(&t);
        call_target(m, &t);
        *(bool *)arg = true;
    }
}

static int32_t native_on_target(wasm_exec_env_t env, uint32_t fn,
                                uint32_t ctx) {
    ext_module_t *m = ext_module(env);
    m->mod.handler_set[AF_MOD_ON_TARGET] = true;
    m->mod.handler[AF_MOD_ON_TARGET] = (af_mod_fn_t){fn, ctx};
    m->target_first = true;
    return AFX_OK;
}

static int32_t native_on_target_remove(wasm_exec_env_t env) {
    af_mod_t *mod = &ext_module(env)->mod;
    if (!mod->handler_set[AF_MOD_ON_TARGET]) {
        return AFX_ERR_NOT_FOUND;
    }
    mod->handler_set[AF_MOD_ON_TARGET] = false;
    return AFX_OK;
}

// ---------------------------------------------------------------------------
// The claim
// ---------------------------------------------------------------------------

static int32_t native_claim(wasm_exec_env_t env) {
    ext_module_t *m = ext_module(env);
    int32_t err = -(int32_t)ext_host()->claim(m->id, m->name);
    if (err == AFX_OK) {
        m->release_due = false;
    }
    return err;
}

static void release(ext_module_t *m) {
    ext_host()->release(m->id);
}

// As a client's claim is held while its request runs, the claim ends when a
// target command under it completes. The release waits for room in the
// target's queue.
static int32_t native_release(wasm_exec_env_t env) {
    ext_module_t *m = ext_module(env);
    if (m->release_due || !ext_host()->claimed(m->id)) {
        return AFX_ERR_NOT_CLAIMED;
    }
    if (m->target_op && m->target_op->claim) {
        m->release_due = true;
        return AFX_OK;
    }
    release(m);
    return AFX_OK;
}

// ---------------------------------------------------------------------------
// Target commands and IDENTIFY
// ---------------------------------------------------------------------------

// A new operation with a len-byte request of message type type, or with a
// result set without a request when type is 0. Returns NULL when allocating it
// would leave Airfrog under its floor.
static ext_target_op_t *op_new(ext_module_t *m, uint16_t type, size_t len,
                               uint32_t claim, af_mod_fn_t done) {
    ext_target_op_t *op =
        ext_room(sizeof(*op) + len) ? calloc(1, sizeof(*op) + len) : NULL;
    if (op) {
        op->module = m->id;
        op->done = done;
        op->claim = claim;
        op->type = type;
        op->req_len = len;
    }
    return op;
}

static void submit(ext_target_op_t *op) {
    op->waiting = false;
    op->job = ext_host()->target_submit(op->type, op->req, op->req_len,
                                        op->claim, op);
    if (op->job) {
        submitted++;
    } else {
        op->error = AF_ERR_INTERNAL_ERROR;
        finished_add(op);
    }
}

// Starts the module's operation, or, when error isn't 0, completes it with
// that ERROR. Frees an operation whose job and reply would leave Airfrog under
// its floor.
static int32_t start(ext_module_t *m, ext_target_op_t *op, af_err_t error) {
    if (!error &&
        !ext_room(EXT_HOST_JOB_COST + AF_HEADER_LEN +
                  af_target_reply_max(op->type, op->req, op->req_len))) {
        free(op);
        return AFX_ERR_NO_MEMORY;
    }
    m->target_op = op;
    m->mod.ops++;
    if (error) {
        op->error = error;
        finished_add(op);
    } else if (submitted < AF_EXTENSIONS_MAX) {
        submit(op);
    } else {
        op->waiting = true;
        op->next = NULL;
        if (waiting_tail) {
            waiting_tail->next = op;
        } else {
            waiting_head = op;
        }
        waiting_tail = op;
    }
    return AFX_OK;
}

static int32_t fail(ext_module_t *m, af_err_t error, af_mod_fn_t done) {
    ext_target_op_t *op = op_new(m, 0, 0, 0, done);
    return op ? start(m, op, error) : AFX_ERR_NO_MEMORY;
}

static int32_t native_target_cmd(wasm_exec_env_t env, uint32_t service,
                                 uint32_t op, uint32_t fields, uint32_t len,
                                 uint32_t done, uint32_t ctx) {
    ext_module_t *m = ext_module(env);
    if (service > UINT16_MAX || op > UINT16_MAX || len > FIELDS_MAX) {
        return AFX_ERR_OUT_OF_RANGE;
    }
    const uint8_t *f = ext_ptr(m, fields, len);
    if (!f) {
        return AFX_ERR_OUT_OF_RANGE;
    }
    af_check_t check =
        af_target_cmd_check((uint16_t)service, (uint16_t)op, f, len);
    if (check == AF_CHECK_CLOSE) {
        return AFX_ERR_OUT_OF_RANGE;
    }
    if (m->target_op) {
        return AFX_ERR_IN_PROGRESS;
    }
    af_mod_fn_t fn = {done, ctx};
    if (check == AF_CHECK_NOT_OFFERED) {
        return fail(m, AF_ERR_NOT_OFFERED, fn);
    }
    uint32_t claim = 0;
    if (af_operation_claimed((uint16_t)service, (uint16_t)op)) {
        claim = ext_host()->claimed(m->id);
        if (!claim) {
            return fail(m, AF_ERR_NOT_CLAIMED, fn);
        }
    }
    ext_target_op_t *o =
        op_new(m, AF_MSG_TARGET_CMD, AF_TARGET_CMD_HEAD + len, claim, fn);
    if (!o) {
        return AFX_ERR_NO_MEMORY;
    }
    af_put16(o->req + AF_TARGET_CMD_SERVICE_OFFSET, (uint16_t)service);
    af_put16(o->req + AF_TARGET_CMD_OPERATION_OFFSET, (uint16_t)op);
    memcpy(o->req + AF_TARGET_CMD_HEAD, f, len);
    return start(m, o, 0);
}

static int32_t native_identify(wasm_exec_env_t env, uint32_t flags,
                               uint32_t firmware, uint32_t count,
                               uint32_t done, uint32_t ctx) {
    ext_module_t *m = ext_module(env);
    if (flags > UINT16_MAX || count > FIRMWARE_MAX) {
        return AFX_ERR_OUT_OF_RANGE;
    }
    const uint8_t *fw = ext_ptr(m, firmware, count * sizeof(uint32_t));
    if (!fw) {
        return AFX_ERR_OUT_OF_RANGE;
    }
    if (m->target_op) {
        return AFX_ERR_IN_PROGRESS;
    }
    af_mod_fn_t fn = {done, ctx};
    uint32_t claim = ext_host()->claimed(m->id);
    if (!claim) {
        return fail(m, AF_ERR_NOT_CLAIMED, fn);
    }
    ext_target_op_t *o =
        op_new(m, AF_MSG_IDENTIFY, AF_IDENTIFY_HEAD + count * sizeof(uint32_t),
               claim, fn);
    if (!o) {
        return AFX_ERR_NO_MEMORY;
    }
    af_put16(o->req + AF_IDENTIFY_FLAGS_OFFSET, (uint16_t)flags);
    af_put16(o->req + AF_IDENTIFY_COUNT_OFFSET, (uint16_t)count);
    // Module memory is little-endian, as AWP is.
    memcpy(o->req + AF_IDENTIFY_HEAD, fw, count * sizeof(uint32_t));
    return start(m, o, 0);
}

static int32_t native_target_offers(wasm_exec_env_t env, uint32_t service,
                                    uint32_t op) {
    (void)env;
    uint8_t r[AF_TARGET_LEN_MAX];
    size_t len = ext_host()->target_report(r);
    return service <= UINT16_MAX && op <= UINT16_MAX &&
           af_target_offers(r, len, (uint16_t)service, (uint16_t)op);
}

// Ends a release that waited for the operation, then calls the completion
// callback of a finished operation whose module is still running, then
// frees it.
static void finish(ext_target_op_t *op) {
    ext_module_t *m = ext_module_by_id(op->module);
    if (m && m->target_op == op) {
        m->target_op = NULL;
        m->mod.ops--;
        if (m->release_due) {
            m->release_due = false;
            release(m);
        }
        if (op->error) {
            ext_call_done(m, op->done, (afx_err_t)(-(int32_t)op->error),
                          NULL, 0);
        } else {
            ext_call_done(m, op->done, AFX_OK, op->reply, op->len);
        }
    }
    if (op->job) {
        submitted--;
        ext_host()->target_free(op->job);
    }
    free(op);
}

// A target change, as TARGET is pushed to clients, comes before the
// completion of an operation that finished after it. The target's task sets
// changed before it adds the operation, so the operation is taken first.
static bool target_poll(void) {
    bool called = false;
    ext_target_op_t *op = finished_take();
    if (atomic_exchange(&changed, false)) {
        afx_target_t t;
        target_state(&t);
        ext_each(target_changed, &t);
        called = true;
    }
    ext_each(target_first, &called);
    if (op) {
        finish(op);
        called = true;
    }
    while (waiting_head && submitted < AF_EXTENSIONS_MAX) {
        op = waiting_head;
        waiting_head = op->next;
        if (!waiting_head) {
            waiting_tail = NULL;
        }
        submit(op);
        called = true;
    }
    return called;
}

// The module's operation is cancelled and freed when it finishes. One still
// waiting for a place is freed now.
static void target_stop(ext_module_t *m) {
    ext_target_op_t *op = m->target_op;
    if (op && op->waiting) {
        ext_target_op_t **p = &waiting_head;
        waiting_tail = NULL;
        while (*p) {
            if (*p == op) {
                *p = op->next;
            } else {
                waiting_tail = *p;
                p = &(*p)->next;
            }
        }
        free(op);
    } else if (op && op->job) {
        ext_host()->target_cancel(op->job);
    }
    m->target_op = NULL;
    release(m);
}

static NativeSymbol natives[] = {
    {"afx_on_target", native_on_target, "(ii)i", NULL},
    {"afx_on_target_remove", native_on_target_remove, "()i", NULL},
    {"afx_claim", native_claim, "()i", NULL},
    {"afx_release", native_release, "()i", NULL},
    {"afx_identify", native_identify, "(iiiii)i", NULL},
    {"afx_target_cmd", native_target_cmd, "(iiiiii)i", NULL},
    {"afx_target_offers", native_target_offers, "(ii)i", NULL},
};

const ext_api_t ext_api_target = {
    .natives = natives,
    .count = sizeof(natives) / sizeof(natives[0]),
    .stop = target_stop,
    .poll = target_poll,
};
