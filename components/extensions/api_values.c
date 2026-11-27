// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Saved values, one NVS namespace per extension in the ext_values partition.
// A save or delete writes to flash after the callback that started it has
// returned, then calls its completion callback.

#include <stdlib.h>
#include <string.h>

#include "native.h"
#include "nvs.h"
#include "storage.h"


struct ext_values_op {
    char key[AFX_VALUE_KEY_MAX + 1];
    // NULL for a delete.
    uint8_t *value;
    uint32_t len;
    af_mod_fn_t done;
};

static esp_err_t open_ns(const ext_module_t *m, nvs_open_mode_t mode,
                         nvs_handle_t *h) {
    return nvs_open_from_partition(AF_EXT_VALUES_PARTITION, m->ns, mode, h);
}

// The length of the value saved under key, or -1.
static int32_t saved_len(nvs_handle_t h, const char *key) {
    size_t len = 0;
    return nvs_get_blob(h, key, NULL, &len) == ESP_OK ? (int32_t)len : -1;
}

// The quota the extension's saved values use, except the one under key.
static uint32_t used(const ext_module_t *m, const char *key) {
    nvs_handle_t h;
    if (open_ns(m, NVS_READONLY, &h) != ESP_OK) {
        return 0;
    }
    uint32_t total = 0;
    nvs_iterator_t it = NULL;
    esp_err_t err =
        nvs_entry_find(AF_EXT_VALUES_PARTITION, m->ns, NVS_TYPE_BLOB, &it);
    while (err == ESP_OK) {
        nvs_entry_info_t info;
        nvs_entry_info(it, &info);
        int32_t len = saved_len(h, info.key);
        if (strcmp(info.key, key) != 0 && len >= 0) {
            total += af_value_cost((uint32_t)len);
        }
        err = nvs_entry_next(&it);
    }
    nvs_release_iterator(it);
    nvs_close(h);
    return total;
}

static int32_t native_value_load(wasm_exec_env_t env, const char *key,
                                 uint32_t value, uint32_t size,
                                 uint32_t len_out) {
    ext_module_t *m = ext_module(env);
    uint8_t *out = ext_ptr(m, value, size);
    uint32_t *len_p = out ? ext_ptr(m, len_out, sizeof(*len_p)) : NULL;
    if (!len_p) {
        return AFX_ERR_OUT_OF_RANGE;
    }
    if (!af_value_key_valid(key)) {
        return AFX_ERR_OUT_OF_RANGE;
    }
    nvs_handle_t h;
    if (open_ns(m, NVS_READONLY, &h) != ESP_OK) {
        return AFX_ERR_NOT_FOUND;
    }
    int32_t err = AFX_ERR_NOT_FOUND;
    int32_t len = saved_len(h, key);
    if (len >= 0) {
        // NVS reads a value only in full.
        uint8_t *buf = ext_room((size_t)len) ? malloc(len ? (size_t)len : 1)
                                             : NULL;
        size_t n = (size_t)len;
        err = AFX_ERR_NO_MEMORY;
        if (buf) {
            err = nvs_get_blob(h, key, buf, &n) == ESP_OK
                      ? AFX_OK
                      : AFX_ERR_INTERNAL_ERROR;
        }
        if (err == AFX_OK) {
            memcpy(out, buf, (uint32_t)len < size ? (uint32_t)len : size);
            uint32_t l = (uint32_t)len;
            memcpy(len_p, &l, sizeof(l));
        }
        free(buf);
    }
    nvs_close(h);
    return err;
}

static void op_free(ext_values_op_t *op) {
    if (op) {
        free(op->value);
        free(op);
    }
}

// Writes the save or delete in progress and calls its completion callback.
static void op_run(ext_module_t *m, void *arg) {
    (void)arg;
    if (!m) {
        return;
    }
    ext_values_op_t *op = m->values_op;
    m->values_op = NULL;
    m->mod.ops--;
    nvs_handle_t h;
    esp_err_t err = open_ns(m, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = op->value ? nvs_set_blob(h, op->key, op->value, op->len)
                        : nvs_erase_key(h, op->key);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    afx_err_t status = AFX_OK;
    if (err == ESP_ERR_NVS_NOT_ENOUGH_SPACE && op->value) {
        status = AFX_ERR_LIMIT;
    } else if (err != ESP_OK) {
        status = AFX_ERR_INTERNAL_ERROR;
    }
    af_mod_fn_t done = op->done;
    op_free(op);
    ext_call_done(m, done, status, NULL, 0);
}

static int32_t start_op(ext_module_t *m, ext_values_op_t *op) {
    if (!ext_defer(m, op_run, NULL)) {
        op_free(op);
        return AFX_ERR_NO_MEMORY;
    }
    m->values_op = op;
    m->mod.ops++;
    return AFX_OK;
}

static int32_t native_value_save(wasm_exec_env_t env, const char *key,
                                 uint32_t value, uint32_t len, uint32_t done,
                                 uint32_t ctx) {
    ext_module_t *m = ext_module(env);
    const void *p = ext_ptr(m, value, len);
    if (!p || !af_value_key_valid(key)) {
        return AFX_ERR_OUT_OF_RANGE;
    }
    if (m->values_op) {
        return AFX_ERR_IN_PROGRESS;
    }
    if (len > AF_EXT_VALUES_QUOTA ||
        used(m, key) + af_value_cost(len) > AF_EXT_VALUES_QUOTA) {
        return AFX_ERR_LIMIT;
    }
    bool room = ext_room(sizeof(ext_values_op_t) + len);
    ext_values_op_t *op = room ? calloc(1, sizeof(*op)) : NULL;
    uint8_t *copy = room ? malloc(len ? len : 1) : NULL;
    if (!op || !copy) {
        free(op);
        free(copy);
        return AFX_ERR_NO_MEMORY;
    }
    strcpy(op->key, key);
    memcpy(copy, p, len);
    op->value = copy;
    op->len = len;
    op->done = (af_mod_fn_t){done, ctx};
    return start_op(m, op);
}

static int32_t native_value_delete(wasm_exec_env_t env, const char *key,
                                   uint32_t done, uint32_t ctx) {
    ext_module_t *m = ext_module(env);
    if (!af_value_key_valid(key)) {
        return AFX_ERR_OUT_OF_RANGE;
    }
    if (m->values_op) {
        return AFX_ERR_IN_PROGRESS;
    }
    nvs_handle_t h;
    bool found = false;
    if (open_ns(m, NVS_READONLY, &h) == ESP_OK) {
        found = saved_len(h, key) >= 0;
        nvs_close(h);
    }
    if (!found) {
        return AFX_ERR_NOT_FOUND;
    }
    ext_values_op_t *op =
        ext_room(sizeof(*op)) ? calloc(1, sizeof(*op)) : NULL;
    if (!op) {
        return AFX_ERR_NO_MEMORY;
    }
    strcpy(op->key, key);
    op->done = (af_mod_fn_t){done, ctx};
    return start_op(m, op);
}

static void values_stop(ext_module_t *m) {
    op_free(m->values_op);
    m->values_op = NULL;
}

static NativeSymbol natives[] = {
    {"afx_value_load", native_value_load, "($iii)i", NULL},
    {"afx_value_save", native_value_save, "($iiii)i", NULL},
    {"afx_value_delete", native_value_delete, "($ii)i", NULL},
};

const ext_api_t ext_api_values = {
    .natives = natives,
    .count = sizeof(natives) / sizeof(natives[0]),
    .stop = values_stop,
};
