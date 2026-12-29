// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// afx_airfrog_get(): the AIRFROG_CMD get commands, run on the HTTP server's
// task.

#include <stdlib.h>
#include <string.h>

#include "command.h"
#include "extensions.h"
#include "native.h"
#include "runtime.h"

// The largest response af_command() allocates for a get command.
#define RESPONSE_MAX (AF_HEADER_LEN + AF_EXT_METADATA_MAX)
_Static_assert(AF_EXTENSIONS_HEAD +
                       AF_EXTENSIONS_MAX *
                           (2u + AF_EXTENSION_ENTRY_HEAD + 2u +
                            AF_EXT_HEADER_MAX) <=
                   AF_EXT_METADATA_MAX,
               "GET_EXTENSIONS's response is smaller than the metadata's");

static bool get_command(uint16_t command) {
    switch (command) {
    case AF_CMD_GET_HW_INFO:
    case AF_CMD_GET_FW_INFO:
    case AF_CMD_GET_WIFI_STA:
    case AF_CMD_GET_WIFI_AP:
    case AF_CMD_GET_HOSTNAME:
    case AF_CMD_GET_HOST_ALIASES:
    case AF_CMD_GET_PIN_MAP:
    case AF_CMD_GET_SETTINGS:
    case AF_CMD_GET_BOARDS:
    case AF_CMD_GET_EXTENSIONS:
    case AF_CMD_GET_EXTENSION_METADATA:
    case AF_CMD_GET_AUTHORISED_WEBSITES:
    case AF_CMD_GET_STATUS_LED:
    case AF_CMD_GET_RGB:
        return true;
    default:
        return false;
    }
}

static int32_t native_airfrog_get(wasm_exec_env_t env, uint32_t command,
                                  uint32_t fields, uint32_t fields_len,
                                  uint32_t response, uint32_t size,
                                  uint32_t len_out) {
    ext_module_t *m = ext_module(env);
    const uint8_t *f = ext_ptr(m, fields, fields_len);
    uint8_t *out = f ? ext_ptr(m, response, size) : NULL;
    uint32_t *len_p = out ? ext_ptr(m, len_out, sizeof(*len_p)) : NULL;
    if (!len_p) {
        return AFX_ERR_OUT_OF_RANGE;
    }
    if (command > UINT16_MAX || !get_command((uint16_t)command) ||
        fields_len > AF_MAX_REQUEST) {
        return AFX_ERR_OUT_OF_RANGE;
    }
    bool room = ext_room(AF_AIRFROG_CMD_HEAD + fields_len +
                         AF_COMMAND_REPLY_MAX + RESPONSE_MAX);
    uint8_t *req = room ? malloc(AF_AIRFROG_CMD_HEAD + fields_len) : NULL;
    uint8_t *reply = room ? malloc(AF_COMMAND_REPLY_MAX) : NULL;
    int32_t err = AFX_ERR_NO_MEMORY;
    af_command_result_t result = {0};
    if (req && reply) {
        af_put16(req + AF_AIRFROG_CMD_COMMAND_OFFSET, (uint16_t)command);
        memcpy(req + AF_AIRFROG_CMD_HEAD, f, fields_len);
        err = AFX_ERR_INTERNAL_ERROR;
        bool ran = ext_host()->airfrog_cmd(
            req, AF_AIRFROG_CMD_HEAD + fields_len, reply, &result);
        if (ran) {
            err = AFX_OK;
            if (result.close || result.error == AF_ERR_OUT_OF_RANGE) {
                err = AFX_ERR_OUT_OF_RANGE;
            } else if (result.error) {
                err = AFX_ERR_INTERNAL_ERROR;
            }
        }
    }
    if (err == AFX_OK) {
        const uint8_t *r = result.msg ? result.msg + AF_HEADER_LEN : reply;
        uint32_t len = (uint32_t)result.len;
        memcpy(out, r, len < size ? len : size);
        memcpy(len_p, &len, sizeof(len));
    }
    free(result.msg);
    free(req);
    free(reply);
    return err;
}

static NativeSymbol natives[] = {
    {"afx_airfrog_get", native_airfrog_get, "(iiiiii)i", NULL},
};

const ext_api_t ext_api_airfrog = {
    .natives = natives,
    .count = sizeof(natives) / sizeof(natives[0]),
};
