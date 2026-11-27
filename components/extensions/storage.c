// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

#include "storage.h"

#include <string.h>

#include "esp_log.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "runtime.h"

#define IMAGES "extensions"
// The list is in Airfrog's own nvs partition, so it can be saved when
// extensions' values fill ext_values.
#define LIST_NS "extensions"
#define LIST_KEY "list"

static const char *TAG = "extensions";

static const esp_partition_t *images;
static nvs_handle_t list_nvs;

static bool part_read(void *ctx, uint32_t offset, void *buf, size_t len) {
    (void)ctx;
    return esp_partition_read(images, offset, buf, len) == ESP_OK;
}

static bool part_write(void *ctx, uint32_t offset, const void *buf,
                       size_t len) {
    (void)ctx;
    return esp_partition_write(images, offset, buf, len) == ESP_OK;
}

static bool part_erase(void *ctx, uint32_t offset, uint32_t len) {
    (void)ctx;
    return esp_partition_erase_range(images, offset, len) == ESP_OK;
}

static bool list_load(void *ctx, void *buf, size_t *len) {
    (void)ctx;
    esp_err_t err = nvs_get_blob(list_nvs, LIST_KEY, buf, len);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        *len = 0;
        return true;
    }
    return err == ESP_OK;
}

// NVS keeps the old blob until the new one is written in full.
static af_ext_result_t list_save(void *ctx, const void *buf, size_t len) {
    (void)ctx;
    esp_err_t err = nvs_set_blob(list_nvs, LIST_KEY, buf, len);
    if (err == ESP_OK) {
        err = nvs_commit(list_nvs);
    }
    if (err == ESP_ERR_NVS_NOT_ENOUGH_SPACE ||
        err == ESP_ERR_NVS_VALUE_TOO_LONG) {
        return AF_EXT_NO_SPACE;
    }
    return err == ESP_OK ? AF_EXT_OK : AF_EXT_INTERNAL_ERROR;
}

const esp_partition_t *af_ext_images(void) {
    return images;
}

bool af_ext_values_erase(const char *ns) {
    nvs_handle_t h;
    if (nvs_open_from_partition(AF_EXT_VALUES_PARTITION, ns, NVS_READWRITE,
                                &h) != ESP_OK) {
        return false;
    }
    bool ok = nvs_erase_all(h) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

static bool values_erase(void *ctx, const char *ns) {
    (void)ctx;
    return af_ext_values_erase(ns);
}

static int64_t now_ms(void *ctx) {
    (void)ctx;
    return esp_timer_get_time() / 1000;
}

static void module_state(void *ctx, const char *name, size_t len,
                         uint32_t image_offset, af_wasm_state_t *state,
                         af_wasm_reason_t *reason) {
    (void)ctx;
    ext_rt_state(name, len, image_offset, state, reason);
}

static uint32_t busy_end(void *ctx, uint32_t offset, uint32_t len) {
    (void)ctx;
    return ext_rt_busy_end(offset, len);
}

static af_ext_platform_t platform = {
    .read = part_read,
    .write = part_write,
    .erase = part_erase,
    .load = list_load,
    .save = list_save,
    .values_erase = values_erase,
    .now_ms = now_ms,
    .model = AF_MODEL,
    .module_state = module_state,
    .busy_end = busy_end,
};

// Finds a namespace with values that no extension has.
static bool find_orphan(const af_ext_store_t *store, char *ns) {
    nvs_iterator_t it = NULL;
    esp_err_t err =
        nvs_entry_find(AF_EXT_VALUES_PARTITION, NULL, NVS_TYPE_ANY, &it);
    bool found = false;
    while (err == ESP_OK && !found) {
        nvs_entry_info_t info;
        nvs_entry_info(it, &info);
        if (!af_ext_ns_used(store, info.namespace_name)) {
            strcpy(ns, info.namespace_name);
            found = true;
        } else {
            err = nvs_entry_next(&it);
        }
    }
    nvs_release_iterator(it);
    return found;
}

esp_err_t af_ext_storage_start(af_ext_store_t *store) {
    images = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                      ESP_PARTITION_SUBTYPE_ANY, IMAGES);
    if (!images) {
        return ESP_ERR_NOT_FOUND;
    }
    platform.size = images->size;
    ext_rt_wamr(platform.wamr);
    esp_err_t err = nvs_flash_init_partition(AF_EXT_VALUES_PARTITION);
    if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
        err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "Erasing %s (%s)", AF_EXT_VALUES_PARTITION,
                 esp_err_to_name(err));
        err = nvs_flash_erase_partition(AF_EXT_VALUES_PARTITION);
        if (err == ESP_OK) {
            err = nvs_flash_init_partition(AF_EXT_VALUES_PARTITION);
        }
    }
    if (err == ESP_OK) {
        err = nvs_open(LIST_NS, NVS_READWRITE, &list_nvs);
    }
    if (err != ESP_OK) {
        return err;
    }
    if (!af_ext_start(store, &platform)) {
        return ESP_FAIL;
    }
    char ns[NVS_NS_NAME_MAX_SIZE];
    while (find_orphan(store, ns)) {
        ESP_LOGI(TAG, "Erasing saved values %s", ns);
        if (!af_ext_values_erase(ns)) {
            return ESP_FAIL;
        }
    }
    ESP_LOGI(TAG, "%u installed", (unsigned)af_ext_count(store));
    return ESP_OK;
}
