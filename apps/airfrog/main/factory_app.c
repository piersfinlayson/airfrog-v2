// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

#include "factory_app.h"

#include <string.h>

#include "esp_app_desc.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"

_Static_assert(sizeof(((esp_app_desc_t *)0)->version) == AF_IMAGE_VERSION_LEN &&
                   sizeof(((esp_app_desc_t *)0)->project_name) == AF_IMAGE_VERSION_LEN,
               "af_factory_info()'s lengths aren't esp_app_desc_t's");

static const char *TAG = "factory_app";

static uint8_t factory_version[3];
static char factory_commit[AF_COMMIT_MAX + 1];

void factory_app_read(void) {
    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, NULL);
    if (!part) {
        ESP_LOGW(TAG, "Factory partition not found");
        return;
    }
    const esp_partition_pos_t pos = {.offset = part->address, .size = part->size};
    esp_image_metadata_t meta;
    esp_app_desc_t desc;
    uint8_t commit[AF_IMAGE_COMMIT_LEN];
    if (esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &pos, &meta) != ESP_OK ||
        esp_ota_get_partition_description(part, &desc) != ESP_OK ||
        esp_partition_read(part, AF_IMAGE_COMMIT_OFFSET, commit, sizeof(commit)) != ESP_OK) {
        ESP_LOGW(TAG, "Factory app not read");
        return;
    }
    af_factory_info(desc.project_name, desc.version, commit, factory_version, factory_commit);
}

void factory_app_info(uint8_t version[3], char commit[AF_COMMIT_MAX + 1]) {
    memcpy(version, factory_version, sizeof(factory_version));
    strcpy(commit, factory_commit);
}
