// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The factory app's request handling without ESP-IDF
// (docs/recovery-protocol.md). The request's
// layout is in airfrog_recovery.h, generated from airfrog-site's schema.toml.

#ifndef REQUEST_H
#define REQUEST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "airfrog_recovery.h"
#include "relay.h"

typedef enum request_action {
    REQUEST_REINSTALL = AF_RECOVERY_ACTION_REINSTALL,
    REQUEST_ERASE_SETTINGS = AF_RECOVERY_ACTION_ERASE,
} request_action_t;

typedef enum request_result {
    REQUEST_DONE = AF_RECOVERY_RESULT_DONE,
    REQUEST_WRONG_MODEL = AF_RECOVERY_RESULT_WRONG_MODEL,
    REQUEST_SHA256_MISMATCH = AF_RECOVERY_RESULT_SHA256_MISMATCH,
    REQUEST_INVALID_FIRMWARE = AF_RECOVERY_RESULT_INVALID_FIRMWARE,
    REQUEST_TOO_LARGE = AF_RECOVERY_RESULT_TOO_LARGE,
    REQUEST_ONEROM_UNREADABLE = AF_RECOVERY_RESULT_ONEROM_UNREADABLE,
    REQUEST_WRITE_FAILED = AF_RECOVERY_RESULT_WRITE_FAILED,
    REQUEST_ERASE_FAILED = AF_RECOVERY_RESULT_ERASE_FAILED,
    REQUEST_HEADER_INVALID = AF_RECOVERY_RESULT_HEADER_INVALID,
} request_result_t;

// The image is read in READs of this length, the flash sector size.
#define REQUEST_CHUNK 4096u
// How long the factory app looks for the target's I2C device.
#define REQUEST_FIND_MS 5000u
#define REQUEST_FIND_POLL_MS 100u
// A failed transaction is repeated this many times.
#define REQUEST_RETRIES 3
// How long a request may last once the device is found, and the result's
// WRITE after it.
#define REQUEST_DEADLINE_MS 120000
#define REQUEST_RESULT_MS 10000

// Airfrog's flash, through the factory app.
typedef struct request_flash {
    void *ctx;
    // Chooses the slot to install into with request_install_slot(). Writes
    // its size and returns its number.
    int (*choose)(void *ctx, uint32_t *slot_size);
    // Erases the chosen slot.
    bool (*erase_slot)(void *ctx);
    bool (*write)(void *ctx, uint32_t offset, const uint8_t *data, size_t len);
    // ESP-IDF's image verification of the slot.
    bool (*verify)(void *ctx);
    // Writes otadata selecting the slot with state VALID.
    bool (*select)(void *ctx);
    // Erases the nvs, extensions and ext_values partitions.
    bool (*erase_settings)(void *ctx);
    // The settings erase or the firmware install is starting.
    void (*action_started)(void *ctx);
    // A line of Airfrog's log over serial.
    void (*log)(void *ctx, const char *line);
} request_flash_t;

typedef enum request_outcome {
    // The target's I2C device didn't answer.
    REQUEST_NOT_FOUND,
    // The header doesn't have the magic: no result is written.
    REQUEST_NONE,
    // The request ran and its result was written.
    REQUEST_RAN,
    // The request ran but its result couldn't be written.
    REQUEST_RESULT_UNWRITTEN,
} request_outcome_t;

// Finds the target's I2C device on either bus, reads the request and runs it.
// model is Airfrog's. Writes the result to *result when the request ran.
request_outcome_t request_run(const af_bus_t *const *buses, int n,
                              const request_flash_t *flash, uint16_t model,
                              request_result_t *result);

// otadata: two esp_ota_select_entry_t in two sectors.

#define REQUEST_OTADATA_ENTRY 32u
#define REQUEST_OTA_SLOTS 2

// The slot otadata selects, or -1.
int request_selected_slot(const uint8_t *entries[2]);

// The slot to install into: the selected slot when its firmware isn't valid,
// otherwise the other slot. When otadata selects none, slot 1 when only slot 0
// is valid, otherwise slot 0. valid[n] is whether slot n's firmware is valid,
// and only the selected slot's is read when one is selected. The slot erased
// then never holds the firmware Airfrog is starting.
int request_install_slot(int selected, const bool valid[REQUEST_OTA_SLOTS]);

// Builds the entry selecting slot with state VALID, as ESP-IDF's
// esp_ota_set_boot_partition() would. Returns the sector it goes in.
int request_otadata_entry(const uint8_t *entries[2], int slot,
                          uint8_t entry[REQUEST_OTADATA_ENTRY]);

#endif
