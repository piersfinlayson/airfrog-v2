// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The client functions: command and disconnect event handlers, afx_reply()
// and afx_notify().

#include <stdlib.h>
#include <string.h>

#include "native.h"
#include "proto.h"
#include "runtime.h"

static int32_t handler_set(wasm_exec_env_t env, af_mod_handler_t h,
                           uint32_t fn, uint32_t ctx) {
    af_mod_t *mod = &ext_module(env)->mod;
    mod->handler_set[h] = true;
    mod->handler[h] = (af_mod_fn_t){fn, ctx};
    return AFX_OK;
}

static int32_t handler_remove(wasm_exec_env_t env, af_mod_handler_t h) {
    af_mod_t *mod = &ext_module(env)->mod;
    if (!mod->handler_set[h]) {
        return AFX_ERR_NOT_FOUND;
    }
    mod->handler_set[h] = false;
    return AFX_OK;
}

static int32_t native_on_command(wasm_exec_env_t env, uint32_t fn,
                                 uint32_t ctx) {
    return handler_set(env, AF_MOD_ON_COMMAND, fn, ctx);
}

static int32_t native_on_command_remove(wasm_exec_env_t env) {
    return handler_remove(env, AF_MOD_ON_COMMAND);
}

static int32_t native_on_disconnect(wasm_exec_env_t env, uint32_t fn,
                                    uint32_t ctx) {
    return handler_set(env, AF_MOD_ON_DISCONNECT, fn, ctx);
}

static int32_t native_on_disconnect_remove(wasm_exec_env_t env) {
    return handler_remove(env, AF_MOD_ON_DISCONNECT);
}

static int32_t native_reply(wasm_exec_env_t env, uint32_t data,
                            uint32_t len) {
    ext_module_t *m = ext_module(env);
    if (!m->in_command) {
        return AFX_ERR_NOT_NOW;
    }
    if (len > AFX_TRANSFER_MAX) {
        return AFX_ERR_OUT_OF_RANGE;
    }
    const void *p = ext_ptr(m, data, len);
    if (!p) {
        return AFX_ERR_OUT_OF_RANGE;
    }
    uint8_t *reply = ext_room(AF_HEADER_LEN + len + EXT_HOST_QUEUE_COST)
                         ? realloc(m->reply, AF_HEADER_LEN + len)
                         : NULL;
    if (!reply) {
        return AFX_ERR_NO_MEMORY;
    }
    memcpy(reply + AF_HEADER_LEN, p, len);
    m->reply = reply;
    m->reply_len = len;
    return AFX_OK;
}

static int32_t native_notify(wasm_exec_env_t env, int32_t client,
                             uint32_t data, uint32_t len) {
    ext_module_t *m = ext_module(env);
    if (len > AFX_TRANSFER_MAX) {
        return AFX_ERR_OUT_OF_RANGE;
    }
    const void *p = ext_ptr(m, data, len);
    if (!p) {
        return AFX_ERR_OUT_OF_RANGE;
    }
    if (client != AFX_ALL_CLIENTS) {
        switch (ext_host()->client(client)) {
        case EXT_CLIENT_OPEN:
            break;
        case EXT_CLIENT_CLOSED:
            return AFX_ERR_CLOSED;
        default:
            return AFX_ERR_INVALID_HANDLE;
        }
    }
    size_t payload = 2 + strlen(m->name);
    size_t size = AF_HEADER_LEN + payload + len;
    uint8_t *msg =
        ext_room(size + EXT_HOST_QUEUE_COST) ? malloc(size) : NULL;
    if (!msg) {
        return AFX_ERR_NO_MEMORY;
    }
    af_put_text(msg + AF_HEADER_LEN, m->name);
    memcpy(msg + AF_HEADER_LEN + payload, p, len);
    ext_host()->notify(client, msg, payload + len);
    return AFX_OK;
}

static NativeSymbol natives[] = {
    {"afx_on_command", native_on_command, "(ii)i", NULL},
    {"afx_on_command_remove", native_on_command_remove, "()i", NULL},
    {"afx_on_disconnect", native_on_disconnect, "(ii)i", NULL},
    {"afx_on_disconnect_remove", native_on_disconnect_remove, "()i", NULL},
    {"afx_reply", native_reply, "(ii)i", NULL},
    {"afx_notify", native_notify, "(iii)i", NULL},
};

const ext_api_t ext_api_clients = {
    .natives = natives,
    .count = sizeof(natives) / sizeof(natives[0]),
};
