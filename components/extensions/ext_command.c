// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

#include "ext_command.h"

#include <stdlib.h>
#include <string.h>

// Reads a variable-length field at *pos. Returns false when it runs past len.
static bool get_field(const uint8_t *p, size_t len, size_t *pos,
                      const uint8_t **s, size_t *n) {
    if (len - *pos < 2) {
        return false;
    }
    *n = af_get16(p + *pos);
    *pos += 2;
    if (len - *pos < *n) {
        return false;
    }
    *s = p + *pos;
    *pos += *n;
    return true;
}

// get_field() for a text field.
static bool get_text(const uint8_t *p, size_t len, size_t *pos,
                     const char **s, size_t *n) {
    const uint8_t *field;
    if (!get_field(p, len, pos, &field, n)) {
        return false;
    }
    *s = (const char *)field;
    return true;
}

// Whether p[0..len) is one text field, the extension name.
static bool get_name(const uint8_t *p, size_t len, const char **name,
                     size_t *n) {
    size_t pos = 0;
    return get_text(p, len, &pos, name, n) && pos == len;
}

static af_ext_result_t list(const af_ext_store_t *store,
                            af_command_result_t *result) {
    size_t count = af_ext_count(store);
    size_t len = AF_EXTENSIONS_HEAD;
    af_ext_entry_t e;
    for (size_t i = 0; i < count; i++) {
        af_ext_entry(store, i, &e);
        len += 2 + AF_EXTENSION_ENTRY_HEAD + 2 + e.header_len;
    }
    uint8_t *msg = malloc(AF_HEADER_LEN + len);
    if (!msg) {
        return AF_EXT_INTERNAL_ERROR;
    }
    uint8_t *r = msg + AF_HEADER_LEN;
    af_put16(r + AF_EXTENSIONS_COUNT_OFFSET, (uint16_t)count);
    size_t pos = AF_EXTENSIONS_HEAD;
    for (size_t i = 0; i < count; i++) {
        af_ext_entry(store, i, &e);
        size_t entry_len = AF_EXTENSION_ENTRY_HEAD + 2 + e.header_len;
        af_put16(r + pos, (uint16_t)entry_len);
        uint8_t *entry = r + pos + 2;
        af_put16(entry + AF_EXTENSION_ENTRY_FLAGS_OFFSET, e.flags);
        af_put16(entry + AF_EXTENSION_ENTRY_WASM_STATE_OFFSET,
                 (uint16_t)e.wasm_state);
        af_put16(entry + AF_EXTENSION_ENTRY_WASM_REASON_OFFSET,
                 (uint16_t)e.wasm_reason);
        uint8_t *header = entry + AF_EXTENSION_ENTRY_HEAD;
        af_put16(header, (uint16_t)e.header_len);
        memcpy(header + 2, e.header, e.header_len);
        pos += 2 + entry_len;
    }
    result->msg = msg;
    result->len = len;
    return AF_EXT_OK;
}

static af_ext_result_t metadata(const af_ext_store_t *store, const char *name,
                                size_t name_len, af_command_result_t *result) {
    uint8_t *msg = malloc(AF_HEADER_LEN + AF_EXT_METADATA_MAX);
    if (!msg) {
        return AF_EXT_INTERNAL_ERROR;
    }
    af_ext_result_t r = af_ext_metadata(store, name, name_len,
                                        msg + AF_HEADER_LEN, &result->len);
    if (r != AF_EXT_OK) {
        free(msg);
        return r;
    }
    result->msg = msg;
    return AF_EXT_OK;
}

// Returns false when the request's lengths are wrong.
static bool set_list(af_ext_store_t *store, const uint8_t *p, size_t len,
                     af_ext_result_t *r) {
    if (len < AF_SET_EXTENSIONS_HEAD) {
        return false;
    }
    size_t count = af_get16(p + AF_SET_EXTENSIONS_COUNT_OFFSET);
    // Each entry is at least its length, its head and its name's length.
    if (count > (len - AF_SET_EXTENSIONS_HEAD) /
                    (2u + AF_SET_EXTENSIONS_ENTRY_HEAD + 2u)) {
        return false;
    }
    af_ext_order_t *order = calloc(count ? count : 1, sizeof(*order));
    if (!order) {
        *r = AF_EXT_INTERNAL_ERROR;
        return true;
    }
    size_t pos = AF_SET_EXTENSIONS_HEAD;
    bool length_ok = true;
    for (size_t i = 0; i < count && length_ok; i++) {
        const uint8_t *entry;
        size_t entry_len;
        size_t at = AF_SET_EXTENSIONS_ENTRY_HEAD;
        // The entry ends where its name does.
        length_ok = get_field(p, len, &pos, &entry, &entry_len) &&
                    entry_len >= AF_SET_EXTENSIONS_ENTRY_HEAD &&
                    get_text(entry, entry_len, &at, &order[i].name,
                             &order[i].name_len) &&
                    at == entry_len;
        if (length_ok) {
            order[i].flags =
                af_get16(entry + AF_SET_EXTENSIONS_ENTRY_FLAGS_OFFSET);
        }
    }
    length_ok = length_ok && pos == len;
    if (length_ok) {
        *r = af_ext_set_list(store, order, count);
    }
    free(order);
    return length_ok;
}

static af_err_t error_of(af_ext_result_t r) {
    switch (r) {
    case AF_EXT_OUT_OF_RANGE:
        return AF_ERR_OUT_OF_RANGE;
    case AF_EXT_INSTALL_IN_PROGRESS:
        return AF_ERR_INSTALL_IN_PROGRESS;
    case AF_EXT_EXTENSION_INVALID:
        return AF_ERR_EXTENSION_INVALID;
    case AF_EXT_EXTENSION_UNSUPPORTED:
        return AF_ERR_EXTENSION_UNSUPPORTED;
    case AF_EXT_NO_SPACE:
        return AF_ERR_NO_SPACE;
    case AF_EXT_RESTARTING:
        return AF_ERR_RESTARTING;
    case AF_EXT_SIGNATURE_INVALID:
        return AF_ERR_SIGNATURE_INVALID;
    default:
        return AF_ERR_INTERNAL_ERROR;
    }
}

// The interfaces an unsigned extension installs over.
static bool unsigned_allowed(af_interface_t interface) {
    return interface == AF_INTERFACE_SERIAL ||
           interface == AF_INTERFACE_AP_BUTTON;
}

static af_ext_result_t begin(af_ext_store_t *store, const af_core_t *core,
                             const af_caller_t *caller, const uint8_t *p,
                             af_err_t *refused) {
    // Kept off the HTTP server task's stack.
    static af_verify_t verify;
    af_signature_kind_t kind =
        af_verify_begin(&verify, p + AF_EXT_BEGIN_SIGNATURE_OFFSET,
                        core->keys, core->key_count);
    if (kind == AF_SIGNATURE_BAD) {
        *refused = AF_ERR_SIGNATURE_INVALID;
        return AF_EXT_OK;
    }
    if (kind == AF_SIGNATURE_NONE && !unsigned_allowed(caller->interface)) {
        *refused = AF_ERR_NOT_PERMITTED;
        return AF_EXT_OK;
    }
    return af_ext_begin(store, caller->conn,
                        af_get32(p + AF_EXT_BEGIN_SIZE_OFFSET),
                        p + AF_EXT_BEGIN_SHA256_OFFSET,
                        af_get16(p + AF_EXT_BEGIN_FLAGS_OFFSET),
                        kind == AF_SIGNATURE_SIGNED ? &verify : NULL,
                        caller->interface == AF_INTERFACE_AP_BUTTON,
                        core->restarting);
}

void af_ext_command(af_ext_store_t *store, const af_core_t *core,
                    const af_caller_t *caller, uint16_t command,
                    const uint8_t *p, size_t len,
                    af_command_result_t *result) {
    const void *conn = caller->conn;
    af_err_t refused = 0;
    memset(result, 0, sizeof(*result));
    // The store didn't start.
    if (!store->pf) {
        result->error = AF_ERR_INTERNAL_ERROR;
        return;
    }
    af_ext_result_t r = AF_EXT_OK;
    bool length_ok = true;
    const char *name;
    size_t name_len;
    switch (command) {
    case AF_CMD_GET_EXTENSIONS:
        length_ok = len == 0;
        if (length_ok) {
            r = list(store, result);
        }
        break;
    case AF_CMD_EXT_BEGIN:
        length_ok = len == AF_EXT_BEGIN_LEN;
        if (length_ok) {
            r = begin(store, core, caller, p, &refused);
        }
        break;
    case AF_CMD_EXT_WRITE:
        length_ok = len > AF_OTA_WRITE_HEAD &&
                len - AF_OTA_WRITE_HEAD <= AF_MAX_TRANSFER;
        if (length_ok) {
            r = af_ext_write(store, conn,
                             af_get32(p + AF_OTA_WRITE_OFFSET_OFFSET),
                             p + AF_OTA_WRITE_HEAD, len - AF_OTA_WRITE_HEAD);
        }
        break;
    case AF_CMD_EXT_FINISH:
        length_ok = len == 0;
        if (length_ok) {
            r = af_ext_finish(store, conn);
        }
        break;
    case AF_CMD_EXT_REMOVE:
        length_ok = get_name(p, len, &name, &name_len);
        if (length_ok) {
            r = af_ext_remove(store, name, name_len);
        }
        break;
    case AF_CMD_SET_EXTENSIONS:
        length_ok = set_list(store, p, len, &r);
        break;
    case AF_CMD_GET_EXTENSION_METADATA:
        length_ok = get_name(p, len, &name, &name_len);
        if (length_ok) {
            r = metadata(store, name, name_len, result);
        }
        break;
    default:
        length_ok = false;
        break;
    }
    if (!length_ok || r == AF_EXT_NOT_INSTALLING) {
        result->close = true;
    } else if (refused) {
        result->error = refused;
    } else if (r != AF_EXT_OK) {
        result->error = error_of(r);
    }
}

af_err_t af_ext_cmd(const af_ext_store_t *store, const uint8_t *p) {
    return af_ext_installed(store, (const char *)p + 2, af_get16(p))
               ? AF_ERR_NOT_RUNNING
               : AF_ERR_OUT_OF_RANGE;
}
