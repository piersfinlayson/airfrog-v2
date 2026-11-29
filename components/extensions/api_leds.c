// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// afx_status_led_set() and afx_rgb_set(). afx_rgb_set() runs SET_RGB on the
// HTTP server's task after the callback that started it has returned, then
// calls its completion callback.

#include <stdlib.h>
#include <string.h>

#include "command.h"
#include "native.h"
#include "runtime.h"

#define RGB_REQUEST_MAX \
    (AF_AIRFROG_CMD_HEAD + AF_SET_RGB_HEAD + AF_RGB_MAX * AF_RGB_COLOUR_LEN)

struct ext_rgb_op {
    uint8_t req[RGB_REQUEST_MAX];
    size_t len;
    // AF_COMMAND_REPLY_MAX bytes.
    uint8_t *reply;
    af_mod_fn_t done;
};

static int32_t native_status_led_set(wasm_exec_env_t env, uint32_t mode) {
    (void)env;
    if (mode > AF_STATUS_LED_MODE_ON) {
        return AFX_ERR_OUT_OF_RANGE;
    }
    ext_host()->status_led_set((uint16_t)mode);
    return AFX_OK;
}

static void op_free(ext_rgb_op_t *op) {
    if (op) {
        free(op->reply);
        free(op);
    }
}

static void op_run(ext_module_t *m, void *arg) {
    (void)arg;
    if (!m) {
        return;
    }
    ext_rgb_op_t *op = m->rgb_op;
    m->rgb_op = NULL;
    m->mod.ops--;
    af_command_result_t result = {0};
    afx_err_t status = AFX_ERR_INTERNAL_ERROR;
    if (ext_host()->airfrog_cmd(op->req, op->len, op->reply, &result) &&
        !result.close) {
        if (result.error == 0) {
            status = AFX_OK;
        } else if (result.error == AF_ERR_NO_SPACE) {
            status = AFX_ERR_LIMIT;
        }
    }
    free(result.msg);
    af_mod_fn_t done = op->done;
    op_free(op);
    ext_call_done(m, done, status, NULL, 0);
}

static int32_t native_rgb_set(wasm_exec_env_t env, uint32_t flags,
                              uint32_t colours, uint32_t count, uint32_t done,
                              uint32_t ctx) {
    ext_module_t *m = ext_module(env);
    if (flags > UINT16_MAX || !af_rgb_valid((uint16_t)flags, count)) {
        return AFX_ERR_OUT_OF_RANGE;
    }
    size_t len = (size_t)count * AF_RGB_COLOUR_LEN;
    const uint8_t *p = ext_ptr(m, colours, (uint32_t)len);
    if (!p) {
        return AFX_ERR_OUT_OF_RANGE;
    }
    if (m->rgb_op) {
        return AFX_ERR_IN_PROGRESS;
    }
    bool room = ext_room(sizeof(ext_rgb_op_t) + AF_COMMAND_REPLY_MAX);
    ext_rgb_op_t *op = room ? calloc(1, sizeof(*op)) : NULL;
    uint8_t *reply = room ? malloc(AF_COMMAND_REPLY_MAX) : NULL;
    if (!op || !reply) {
        free(op);
        free(reply);
        return AFX_ERR_NO_MEMORY;
    }
    uint8_t *f = op->req + AF_AIRFROG_CMD_HEAD;
    af_put16(op->req + AF_AIRFROG_CMD_COMMAND_OFFSET, AF_CMD_SET_RGB);
    af_put16(f + AF_SET_RGB_FLAGS_OFFSET, (uint16_t)flags);
    af_put16(f + AF_SET_RGB_COUNT_OFFSET, (uint16_t)count);
    memcpy(f + AF_SET_RGB_HEAD, p, len);
    op->len = AF_AIRFROG_CMD_HEAD + AF_SET_RGB_HEAD + len;
    op->reply = reply;
    op->done = (af_mod_fn_t){done, ctx};
    if (!ext_defer(m, op_run, NULL)) {
        op_free(op);
        return AFX_ERR_NO_MEMORY;
    }
    m->rgb_op = op;
    m->mod.ops++;
    return AFX_OK;
}

static void leds_stop(ext_module_t *m) {
    op_free(m->rgb_op);
    m->rgb_op = NULL;
}

static NativeSymbol natives[] = {
    {"afx_status_led_set", native_status_led_set, "(i)i", NULL},
    {"afx_rgb_set", native_rgb_set, "(iiiii)i", NULL},
};

const ext_api_t ext_api_leds = {
    .natives = natives,
    .count = sizeof(natives) / sizeof(natives[0]),
    .stop = leds_stop,
};
