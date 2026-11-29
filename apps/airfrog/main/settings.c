// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The password is stored as one blob, the key then the salt, and removed by
// erasing it. The host aliases are one blob, a count then each alias as a
// length byte and its characters. The authorised websites are one blob in
// GET_AUTHORISED_WEBSITES's layout. The boot colours are one blob, a count
// byte then each colour's red, green and blue. The other settings are two
// blobs (SETTINGS_BLOB). The boot_settings partition's layout is in
// components/recovery/recovery.h.

#include "settings.h"

#include <string.h>

#include "esp_log.h"
#include "esp_partition.h"
#include "nvs.h"
#include "recovery.h"
#include "rules.h"
#include "wifi.h"

#define NVS_NAMESPACE "airfrog"
#define NVS_PASSWORD "password"
#define NVS_HOST_ALIASES "host_aliases"
#define NVS_WEBSITES "websites"
#define NVS_HOSTNAME "hostname"
#define NVS_SETTINGS "settings"
#define NVS_RESCAN "rescan"
#define NVS_RGB_BOOT "rgb_boot"
// The first 10 bytes of GET_SETTINGS's layout. The rescan settings are a
// separate blob, wifi_rescan_s then wifi_rescan_db, so that firmware before
// them still reads this one.
#define SETTINGS_BLOB 10
#define RESCAN_BLOB 6
#define BOOT_SETTINGS_PARTITION "boot_settings"
#define CHANGE_CHECK_DEFAULT_MS 1000u
#define ALIASES_BLOB_MAX \
    (1 + AF_HOST_ALIASES_MAX * (1 + AF_HOST_ALIAS_MAX))
#define RGB_BOOT_BLOB_MAX (1 + AF_RGB_MAX * AF_RGB_COLOUR_LEN)
#define WEBSITES_BLOB_MAX \
    (AF_AUTHORISED_WEBSITES_HEAD + \
     AF_AUTHORISED_WEBSITES_MAX * (2 + AF_AUTHORISED_WEBSITE_MAX))

static const char *TAG = "settings";

void settings_load_password(af_password_t *pw) {
    memset(pw, 0, sizeof(*pw));
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) {
        return;
    }
    uint8_t blob[AF_KEY_LEN + AF_SALT_LEN];
    size_t len = sizeof(blob);
    if (nvs_get_blob(nvs, NVS_PASSWORD, blob, &len) == ESP_OK &&
        len == sizeof(blob)) {
        pw->set = true;
        memcpy(pw->key, blob, AF_KEY_LEN);
        memcpy(pw->salt, blob + AF_KEY_LEN, AF_SALT_LEN);
    }
    nvs_close(nvs);
}

bool settings_save_password(const af_password_t *pw) {
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) != ESP_OK) {
        return false;
    }
    esp_err_t err;
    if (pw->set) {
        uint8_t blob[AF_KEY_LEN + AF_SALT_LEN];
        memcpy(blob, pw->key, AF_KEY_LEN);
        memcpy(blob + AF_KEY_LEN, pw->salt, AF_SALT_LEN);
        err = nvs_set_blob(nvs, NVS_PASSWORD, blob, sizeof(blob));
    } else {
        err = nvs_erase_key(nvs, NVS_PASSWORD);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            err = ESP_OK;
        }
    }
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err == ESP_OK;
}

void settings_load_host_aliases(af_host_aliases_t *aliases) {
    memset(aliases, 0, sizeof(*aliases));
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) {
        return;
    }
    uint8_t blob[ALIASES_BLOB_MAX];
    size_t len = sizeof(blob);
    esp_err_t err = nvs_get_blob(nvs, NVS_HOST_ALIASES, blob, &len);
    nvs_close(nvs);
    if (err != ESP_OK || len < 1 || blob[0] > AF_HOST_ALIASES_MAX) {
        return;
    }
    af_host_aliases_t loaded = {.count = blob[0]};
    size_t pos = 1;
    for (unsigned i = 0; i < loaded.count; i++) {
        if (pos >= len || blob[pos] > AF_HOST_ALIAS_MAX ||
            len - pos - 1 < blob[pos]) {
            return;
        }
        memcpy(loaded.alias[i], blob + pos + 1, blob[pos]);
        loaded.alias[i][blob[pos]] = '\0';
        if (!af_host_alias_valid(loaded.alias[i])) {
            return;
        }
        pos += 1 + blob[pos];
    }
    *aliases = loaded;
}

bool settings_save_host_aliases(const af_host_aliases_t *aliases) {
    uint8_t blob[ALIASES_BLOB_MAX];
    blob[0] = aliases->count;
    size_t len = 1;
    for (unsigned i = 0; i < aliases->count; i++) {
        size_t n = strlen(aliases->alias[i]);
        blob[len] = (uint8_t)n;
        memcpy(blob + len + 1, aliases->alias[i], n);
        len += 1 + n;
    }
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) != ESP_OK) {
        return false;
    }
    esp_err_t err = nvs_set_blob(nvs, NVS_HOST_ALIASES, blob, len);
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err == ESP_OK;
}

// Kept off the calling task's stack.
static uint8_t websites_blob[WEBSITES_BLOB_MAX];

void settings_load_authorised_websites(af_authorised_websites_t *websites) {
    memset(websites, 0, sizeof(*websites));
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) {
        return;
    }
    uint8_t *blob = websites_blob;
    size_t len = sizeof(websites_blob);
    esp_err_t err = nvs_get_blob(nvs, NVS_WEBSITES, blob, &len);
    nvs_close(nvs);
    if (err != ESP_OK || len < AF_AUTHORISED_WEBSITES_HEAD) {
        return;
    }
    unsigned count = af_get16(blob + AF_AUTHORISED_WEBSITES_COUNT_OFFSET);
    if (count > AF_AUTHORISED_WEBSITES_MAX) {
        return;
    }
    size_t pos = AF_AUTHORISED_WEBSITES_HEAD;
    for (unsigned i = 0; i < count; i++) {
        if (len - pos < 2) {
            websites->count = 0;
            return;
        }
        size_t n = af_get16(blob + pos);
        pos += 2;
        char *w = websites->website[i];
        if (n > AF_AUTHORISED_WEBSITE_MAX || len - pos < n) {
            websites->count = 0;
            return;
        }
        memcpy(w, blob + pos, n);
        w[n] = '\0';
        pos += n;
        if (!af_authorised_website_valid(w)) {
            websites->count = 0;
            return;
        }
        websites->count = (uint8_t)(i + 1);
    }
}

bool settings_save_authorised_websites(
    const af_authorised_websites_t *websites) {
    uint8_t *blob = websites_blob;
    af_put16(blob + AF_AUTHORISED_WEBSITES_COUNT_OFFSET, websites->count);
    size_t len = AF_AUTHORISED_WEBSITES_HEAD;
    for (unsigned i = 0; i < websites->count; i++) {
        len += af_put_text(blob + len, websites->website[i]);
    }
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) != ESP_OK) {
        return false;
    }
    esp_err_t err = nvs_set_blob(nvs, NVS_WEBSITES, blob, len);
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Authorised websites save failed (%s)",
                 esp_err_to_name(err));
    }
    return err == ESP_OK;
}

void settings_load_hostname(char *name) {
    strlcpy(name, WIFI_HOSTNAME, AF_HOSTNAME_MAX + 1);
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) {
        return;
    }
    char stored[AF_HOSTNAME_MAX + 1];
    size_t len = sizeof(stored);
    if (nvs_get_str(nvs, NVS_HOSTNAME, stored, &len) == ESP_OK &&
        af_hostname_valid(stored)) {
        strlcpy(name, stored, AF_HOSTNAME_MAX + 1);
    }
    nvs_close(nvs);
}

bool settings_save_hostname(const char *name) {
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) != ESP_OK) {
        return false;
    }
    esp_err_t err = nvs_set_str(nvs, NVS_HOSTNAME, name);
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err == ESP_OK;
}

void settings_load_rgb_boot(uint8_t *colours, uint16_t *count) {
    uint8_t blob[RGB_BOOT_BLOB_MAX];
    size_t len = 0;
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
        size_t size = sizeof(blob);
        // Fails for a stored blob over RGB_BOOT_BLOB_MAX bytes.
        if (nvs_get_blob(nvs, NVS_RGB_BOOT, blob, &size) == ESP_OK) {
            len = size;
        }
        nvs_close(nvs);
    }
    af_rgb_boot_parse(blob, len, colours, count);
}

esp_err_t settings_save_rgb_boot(const uint8_t *colours, uint16_t count) {
    uint8_t blob[RGB_BOOT_BLOB_MAX];
    size_t len = 1 + (size_t)count * AF_RGB_COLOUR_LEN;
    blob[0] = (uint8_t)count;
    memcpy(blob + 1, colours, len - 1);
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    uint8_t old[RGB_BOOT_BLOB_MAX];
    size_t old_len = sizeof(old);
    esp_err_t found = nvs_get_blob(nvs, NVS_RGB_BOOT, old, &old_len);
    if (found != ESP_OK || old_len != len || memcmp(old, blob, len) != 0) {
        err = nvs_set_blob(nvs, NVS_RGB_BOOT, blob, len);
        if (err == ESP_OK) {
            err = nvs_commit(nvs);
        }
    }
    nvs_close(nvs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Boot colours save failed (%s)", esp_err_to_name(err));
    }
    return err;
}

static bool save_recovery(uint16_t recovery) {
    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY,
        BOOT_SETTINGS_PARTITION);
    if (!part) {
        ESP_LOGE(TAG, "No %s partition. Commission Airfrog again",
                 BOOT_SETTINGS_PARTITION);
        return false;
    }
    uint8_t record[RECOVERY_SECTOR_LEN];
    af_put32(record, RECOVERY_SECTOR_MAGIC);
    af_put32(record + 4, recovery);
    uint8_t old[sizeof(record)];
    if (esp_partition_read(part, 0, old, sizeof(old)) == ESP_OK &&
        memcmp(old, record, sizeof(record)) == 0) {
        return true;
    }
    return esp_partition_erase_range(part, 0, part->erase_size) == ESP_OK &&
           esp_partition_write(part, 0, record, sizeof(record)) == ESP_OK;
}

void settings_load(af_settings_t *s) {
    *s = (af_settings_t){
        .board = 0,
        .boot_window_ms = AF_BOOT_WINDOW_AUTO,
        .change_check_ms = CHANGE_CHECK_DEFAULT_MS,
        .flags = 0,
        .wifi_rescan_s = AF_RESCAN_DEFAULT_S,
        .wifi_rescan_db = AF_RESCAN_DEFAULT_DB,
    };
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) {
        return;
    }
    uint8_t blob[SETTINGS_BLOB];
    size_t len = sizeof(blob);
    if (nvs_get_blob(nvs, NVS_SETTINGS, blob, &len) == ESP_OK &&
        len == sizeof(blob)) {
        // A value SET_SETTINGS doesn't accept is left as the default.
        uint32_t board = af_get32(blob);
        if (af_board_valid(board)) {
            s->board = board;
        }
        uint16_t boot_window_ms = af_get16(blob + 4);
        if (af_boot_window_valid(boot_window_ms)) {
            s->boot_window_ms = boot_window_ms;
        }
        // Every change check interval is valid.
        s->change_check_ms = af_get16(blob + 6);
        // Flags a later firmware saved aren't this firmware's.
        s->flags = af_get16(blob + 8) & AF_SETTING_FLAGS;
    }
    uint8_t rescan[RESCAN_BLOB];
    len = sizeof(rescan);
    if (nvs_get_blob(nvs, NVS_RESCAN, rescan, &len) == ESP_OK &&
        len == sizeof(rescan) && af_rescan_valid(af_get32(rescan)) &&
        af_rescan_db_valid(af_get16(rescan + 4))) {
        s->wifi_rescan_s = af_get32(rescan);
        s->wifi_rescan_db = af_get16(rescan + 4);
    }
    nvs_close(nvs);
}

void settings_sync_recovery(const af_settings_t *s) {
    save_recovery(s->flags & AF_SETTINGS_FLAG_RECOVERY);
}

static esp_err_t save_rescan(nvs_handle_t nvs, const af_settings_t *s) {
    uint8_t rescan[RESCAN_BLOB];
    af_put32(rescan, s->wifi_rescan_s);
    af_put16(rescan + 4, s->wifi_rescan_db);
    esp_err_t err = nvs_set_blob(nvs, NVS_RESCAN, rescan, sizeof(rescan));
    return err == ESP_OK ? nvs_commit(nvs) : err;
}

// The boot_settings partition is written first, then the rescan blob, then
// the other settings' blob. Each is put back as old was when a later one fails.
bool settings_save(const af_settings_t *s, const af_settings_t *old) {
    if (!save_recovery(s->flags & AF_SETTINGS_FLAG_RECOVERY)) {
        return false;
    }
    uint8_t blob[SETTINGS_BLOB];
    af_put32(blob, s->board);
    af_put16(blob + 4, s->boot_window_ms);
    af_put16(blob + 6, s->change_check_ms);
    af_put16(blob + 8, s->flags);
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    bool rescan_saved = false;
    if (err == ESP_OK) {
        err = save_rescan(nvs, s);
        rescan_saved = err == ESP_OK;
        if (err == ESP_OK) {
            err = nvs_set_blob(nvs, NVS_SETTINGS, blob, sizeof(blob));
        }
        if (err == ESP_OK) {
            err = nvs_commit(nvs);
        }
        if (err != ESP_OK && rescan_saved) {
            save_rescan(nvs, old);
        }
        nvs_close(nvs);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Settings save failed (%s)", esp_err_to_name(err));
        save_recovery(old->flags & AF_SETTINGS_FLAG_RECOVERY);
        return false;
    }
    return true;
}
