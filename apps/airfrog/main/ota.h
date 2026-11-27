// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Firmware update through ESP-IDF's OTA slots, with rollback. Firmware
// restarted into after an update is waiting for OTA_CONFIRM, and Airfrog
// restarts if it doesn't arrive within CONFIG_AIRFROG_OTA_CONFIRM_S, which
// returns the bootloader to the previous slot.

#ifndef OTA_H
#define OTA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "command.h"

// Hashes the running image, and starts the restart timer when the running
// firmware is waiting for OTA_CONFIRM.
void ota_start(void);

// The running image's SHA-256, of the bytes ESP-IDF's image metadata measures:
// the image with its checksum and appended hash, as OTA_BEGIN's sha256 covers
// it. 0 when it couldn't be read.
void ota_running_sha256(uint8_t *out);

bool ota_pending(void *ctx);
uint32_t ota_slot_size(void *ctx);
bool ota_begin(void *ctx, uint32_t size);
af_ota_result_t ota_write(void *ctx, const uint8_t *data, size_t len);
af_ota_result_t ota_finish(void *ctx);
void ota_abort(void *ctx);
bool ota_confirm(void *ctx);

#endif
