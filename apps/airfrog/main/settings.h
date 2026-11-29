// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Airfrog's password, hostname, host aliases, authorised websites, boot
// colours and settings, in NVS. The recovery flag is also written to the
// boot_settings partition, which the bootloader reads.

#ifndef SETTINGS_H
#define SETTINGS_H

#include <stdbool.h>

#include "command.h"
#include "esp_err.h"
#include "proto.h"

// Leaves password unset when NVS doesn't have one.
void settings_load_password(af_password_t *password);
bool settings_save_password(const af_password_t *password);

// Leaves aliases empty when NVS doesn't have valid ones.
void settings_load_host_aliases(af_host_aliases_t *aliases);
bool settings_save_host_aliases(const af_host_aliases_t *aliases);

// Leaves websites empty when NVS doesn't have valid ones.
void settings_load_authorised_websites(af_authorised_websites_t *websites);
bool settings_save_authorised_websites(
    const af_authorised_websites_t *websites);

// Leaves name as the default hostname when NVS doesn't have a valid one.
void settings_load_hostname(char *name);
bool settings_save_hostname(const char *name);

// The RGB LED's boot colours, 1 to AF_RGB_MAX. Loads one colour, off, when NVS
// doesn't have valid ones.
void settings_load_rgb_boot(uint8_t *colours, uint16_t *count);
// Saves count boot colours, count at least 1. Writes only when they differ from
// the saved ones. Returns ESP_ERR_NVS_NOT_ENOUGH_SPACE when NVS is full.
esp_err_t settings_save_rgb_boot(const uint8_t *colours, uint16_t count);

// Loads the defaults for settings NVS doesn't have.
void settings_load(af_settings_t *settings);
// Saves settings in place of old, the settings in use. On failure the saved
// settings are left as old.
bool settings_save(const af_settings_t *settings, const af_settings_t *old);

// Writes the recovery flag to the boot_settings partition when the partition
// differs, so that it matches NVS after NVS is erased.
void settings_sync_recovery(const af_settings_t *settings);

#endif
