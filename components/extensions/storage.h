// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The extension store on Airfrog's flash. Images are in the extensions
// partition. Saved values are in the ext_values NVS partition, one namespace
// per extension. The list is a blob in the nvs partition.

#ifndef AF_EXT_STORAGE_H
#define AF_EXT_STORAGE_H

#include "esp_err.h"
#include "esp_partition.h"
#include "extensions.h"

#define AF_EXT_VALUES_PARTITION "ext_values"

// Starts the ext_values partition, reads the list into store and deletes the
// saved values of every namespace no extension has. Call it after
// nvs_flash_init(). When NVS can't use ext_values as it is, as
// nvs_flash_init_partition() reports, ext_values is erased with every saved
// value. A list in the wrong format is treated as empty and the next install
// replaces it. When the list can't be read, store isn't started.
esp_err_t af_ext_storage_start(af_ext_store_t *store);

// The extensions partition, or NULL before af_ext_storage_start() has found
// it.
const esp_partition_t *af_ext_images(void);

// Deletes every saved value in the namespace.
bool af_ext_values_erase(const char *ns);

#endif
