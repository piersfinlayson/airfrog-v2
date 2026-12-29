// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// AIRFROG_CMD: Airfrog's own information and settings.

#ifndef AF_COMMAND_H
#define AF_COMMAND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "proto.h"

// Every flag of GET_SETTINGS and SET_SETTINGS.
#define AF_SETTING_FLAGS                                           \
    (AF_SETTINGS_FLAG_RECOVERY | AF_SETTINGS_FLAG_WIFI_POWER_SAVE | \
     AF_SETTINGS_FLAG_STATUS_LED_DISABLED)
// GET_RGB's max_count.
#define AF_RGB_MAX 64u
// The commit text's limit, the length of a full git commit hash.
#define AF_COMMIT_MAX 40u

// IPv4 and IPv6 addresses are in network byte order.
typedef struct af_ipv4 {
    uint16_t mode;
    uint8_t addr[4];
    uint8_t netmask[4];
    uint8_t gateway[4];
    uint8_t dns[4];
} af_ipv4_t;

typedef struct af_hw_info {
    uint16_t chip;
    uint8_t chip_rev[2];
    uint32_t flash;
    uint32_t psram;
    uint8_t mac[6];
    uint16_t model;
    // The MAC address burned in at the factory, from which the serial number
    // is made.
    uint8_t factory_mac[6];
} af_hw_info_t;

typedef struct af_fw_info {
    uint8_t version[3];
    uint16_t bootloader;
    // WAMR's version: major, minor, patch.
    uint8_t wamr[3];
    // Empty when the build doesn't have one.
    char commit[AF_COMMIT_MAX + 1];
    // The factory app's, from af_factory_info().
    uint8_t factory_version[3];
    char factory_commit[AF_COMMIT_MAX + 1];
    // The bootloader's, from af_image_commit_parse().
    char bootloader_commit[AF_COMMIT_MAX + 1];
    // esp_app_desc_t's version.
    char version_text[AF_IMAGE_VERSION_LEN + 1];
    // The running image's SHA-256, of the bytes OTA_BEGIN's sha256 covers.
    uint8_t sha256[AF_SHA256_LEN];
} af_fw_info_t;

typedef struct af_wifi_sta {
    uint16_t state;
    // af_sta_reason_t, or 0.
    uint16_t reason;
    int8_t rssi;
    uint8_t ipv6[16];
    // mode is the saved one. The addresses are as GET_WIFI_STA specifies.
    af_ipv4_t ipv4;
    char ssid[AF_SSID_MAX + 1];
    // A WiFi password is saved.
    bool password;
} af_wifi_sta_t;

typedef struct af_wifi_ap {
    uint16_t state;
    uint16_t stations;
    uint8_t ipv4[4];
    uint8_t ipv6[16];
    char ssid[AF_SSID_MAX + 1];
} af_wifi_ap_t;

typedef struct af_wifi_config {
    af_ipv4_t ipv4;
    char ssid[AF_SSID_MAX + 1];
    char password[AF_WIFI_PASSWORD_MAX + 1];
    // Keep the saved password. password is then empty.
    bool keep_password;
} af_wifi_config_t;

typedef struct af_network {
    int8_t rssi;
    uint8_t security;
    uint8_t channel;
    char ssid[AF_SSID_MAX + 1];
} af_network_t;

typedef struct af_scan {
    uint16_t state;
    uint16_t count;
    af_network_t networks[AF_SCAN_MAX];
} af_scan_t;

typedef struct af_host_aliases {
    uint8_t count;
    char alias[AF_HOST_ALIASES_MAX][AF_HOST_ALIAS_MAX + 1];
} af_host_aliases_t;

typedef struct af_authorised_websites {
    uint8_t count;
    char website[AF_AUTHORISED_WEBSITES_MAX][AF_AUTHORISED_WEBSITE_MAX + 1];
} af_authorised_websites_t;

typedef struct af_settings {
    uint32_t board;
    uint16_t boot_window_ms;
    uint16_t change_check_ms;
    uint16_t flags;
    uint32_t wifi_rescan_s;
    uint16_t wifi_rescan_db;
} af_settings_t;

// The current RGB LED colours and the boot colours, red, green and blue each.
typedef struct af_rgb {
    uint16_t count;
    uint8_t colours[AF_RGB_MAX][AF_RGB_COLOUR_LEN];
    uint16_t boot_count;
    uint8_t boot[AF_RGB_MAX][AF_RGB_COLOUR_LEN];
} af_rgb_t;

typedef enum af_ota_result {
    AF_OTA_OK,
    // The image isn't a valid ESP-IDF image for this model.
    AF_OTA_INVALID,
    // Airfrog failed, for example a flash write.
    AF_OTA_FAILED,
} af_ota_result_t;

// The action the caller runs once the response is sent.
typedef enum af_after {
    AF_AFTER_NOTHING,
    // Close every connection with AF_CLOSE_PASSWORD_CHANGED.
    AF_AFTER_PASSWORD,
    // Close every connection with AF_CLOSE_NETWORK_SETTINGS_CHANGED and apply the saved
    // network settings.
    AF_AFTER_NETWORK,
    // Close every connection and restart.
    AF_AFTER_RESTART,
    // Close the connections over the access point with
    // AF_CLOSE_NETWORK_SETTINGS_CHANGED and restart the access point with the
    // saved settings.
    AF_AFTER_AP,
    // Restart once the claim is released or restart_ms has passed.
    AF_AFTER_RESTART_GRACEFUL,
    // Cancel a graceful restart that is waiting.
    AF_AFTER_RESTART_CANCEL,
} af_after_t;

typedef struct af_command_result {
    // Close the connection with AF_CLOSE_PROTOCOL_ERROR.
    bool close;
    // 0, or the ERROR code to respond with.
    af_err_t error;
    // The response's length, at reply or in msg.
    size_t len;
    // A message buffer from malloc() with the response at AF_HEADER_LEN, in
    // place of reply, or NULL. The caller frees it.
    uint8_t *msg;
    af_after_t after;
    uint32_t restart_ms;
} af_command_result_t;

typedef struct af_platform {
    void *ctx;
    void (*get_hw_info)(void *ctx, af_hw_info_t *info);
    void (*get_fw_info)(void *ctx, af_fw_info_t *info);
    void (*get_wifi_sta)(void *ctx, af_wifi_sta_t *sta);
    void (*get_wifi_ap)(void *ctx, af_wifi_ap_t *ap);
    // Saves the network to connect to once the response is sent.
    bool (*set_wifi_sta)(void *ctx, const af_wifi_config_t *cfg);
    // Saves the access point's SSID and password.
    bool (*set_wifi_ap)(void *ctx, const char *ssid, const char *password);
    bool (*save_password)(void *ctx, const af_password_t *password);
    // name is the hostname in use and configured the saved one. name holds
    // AF_HOSTNAME_IN_USE_MAX + 1 bytes and configured AF_HOSTNAME_MAX + 1.
    void (*get_hostname)(void *ctx, char *name, char *configured);
    // The IPv4 address, network byte order, of another device that answers
    // to name.local, or 0.
    uint32_t (*lookup_hostname)(void *ctx, const char *name);
    // Saves the hostname to use once the response is sent.
    bool (*set_hostname)(void *ctx, const char *name);
    void (*get_host_aliases)(void *ctx, af_host_aliases_t *aliases);
    // Saves the aliases and uses them from the next request.
    bool (*set_host_aliases)(void *ctx, const af_host_aliases_t *aliases);
    void (*get_authorised_websites)(void *ctx,
                                    af_authorised_websites_t *websites);
    bool (*set_authorised_websites)(void *ctx,
                                    const af_authorised_websites_t *websites);
    // Writes GET_PIN_MAP's response and returns its length.
    size_t (*get_pin_map)(void *ctx, uint8_t *out);
    // Writes TARGET's payload, at most AF_COMMAND_REPLY_MAX bytes, and
    // returns its length.
    size_t (*get_target)(void *ctx, uint8_t *out);
    // Writes GET_BOARDS's response and returns its length.
    size_t (*get_boards)(void *ctx, uint8_t *out);
    void (*get_settings)(void *ctx, af_settings_t *settings);
    // The automatic boot window's length in ms.
    uint16_t (*boot_window_auto)(void *ctx);
    // Whether board is 0 or a supported board with a pin map for this
    // Airfrog.
    bool (*board_valid)(void *ctx, uint32_t board);
    // Saves the settings and applies them.
    bool (*set_settings)(void *ctx, const af_settings_t *settings);
    // Whether the running firmware is waiting for OTA_CONFIRM.
    bool (*ota_pending)(void *ctx);
    // The size of the slot an update writes to.
    uint32_t (*ota_slot_size)(void *ctx);
    // Starts writing an image of size bytes to the inactive slot.
    bool (*ota_begin)(void *ctx, uint32_t size);
    // Writes the image's next len bytes.
    af_ota_result_t (*ota_write)(void *ctx, const uint8_t *data, size_t len);
    // Runs ESP-IDF's image checks and sets the boot slot.
    af_ota_result_t (*ota_finish)(void *ctx);
    // Ends an update that didn't finish.
    void (*ota_abort)(void *ctx);
    // Marks the running firmware as working and stops the restart.
    bool (*ota_confirm)(void *ctx);
    // Starts a WiFi scan, unless one is running.
    void (*wifi_scan_start)(void *ctx);
    // The last scan's state and networks.
    void (*wifi_scan_get)(void *ctx, af_scan_t *scan);
    // Stops the access point kept up after joining.
    void (*wifi_ap_stop)(void *ctx);
    // Runs an extension command, GET_EXTENSIONS to GET_EXTENSION_METADATA,
    // with fields p[0..len) from caller.
    void (*extension)(void *ctx, const af_core_t *core,
                      const af_caller_t *caller, uint16_t command,
                      const uint8_t *p, size_t len,
                      af_command_result_t *result);
    int64_t (*now_ms)(void *ctx);
    // Whether the 5 minutes of the access point started with the recovery
    // button are running.
    bool (*button_running)(void *ctx);
    // The status LED override, an af_status_led_mode_t.
    uint16_t (*status_led_get)(void *ctx);
    void (*status_led_set)(void *ctx, uint16_t mode);
    // Starts the locate pattern, or starts it again.
    void (*locate)(void *ctx);
    // boot_count is at least 1.
    void (*rgb_get)(void *ctx, af_rgb_t *rgb);
    // Stores count boot colours, count at least 1. Returns 0, AF_ERR_NO_SPACE
    // when the settings storage is full, or AF_ERR_INTERNAL_ERROR.
    af_err_t (*rgb_save_boot)(void *ctx, const uint8_t *colours,
                              uint16_t count);
    // Sets the first count RGB LEDs, count at least 1.
    void (*rgb_set)(void *ctx, const uint8_t *colours, uint16_t count);
} af_platform_t;

#define AF_COMMAND_REPLY_MAX \
    (2u + AF_AUTHORISED_WEBSITES_MAX * (2u + AF_AUTHORISED_WEBSITE_MAX))
_Static_assert(AF_COMMAND_REPLY_MAX >=
                   4u + AF_SCAN_MAX * (2u + 4u + 2u + AF_SSID_MAX),
               "WIFI_SCAN's response fits the reply");
_Static_assert(AF_COMMAND_REPLY_MAX >=
                   2u + AF_HOST_ALIASES_MAX * (2u + AF_HOST_ALIAS_MAX),
               "GET_HOST_ALIASES's response fits the reply");
_Static_assert(AF_MAX_REQUEST >= AF_HEADER_LEN + AF_AIRFROG_CMD_HEAD +
                                     AF_COMMAND_REPLY_MAX,
               "SET_AUTHORISED_WEBSITES fits a request");
_Static_assert(AF_COMMAND_REPLY_MAX >=
                   AF_RGB_HEAD + 2u + 2u * AF_RGB_MAX * AF_RGB_COLOUR_LEN,
               "GET_RGB's response fits the reply");
_Static_assert(AF_COMMAND_REPLY_MAX >=
                   AF_FW_INFO_HEAD + 3u + 3u * (2u + AF_COMMIT_MAX),
               "GET_FW_INFO's response fits the reply");
_Static_assert(AF_IMAGE_COMMIT_LEN <= AF_COMMIT_MAX,
               "an image's commit fits factory_commit and bootloader_commit");

// Whether s is a hostname: 1 to 32 ASCII letters, digits and hyphens, not
// starting or ending with a hyphen.
bool af_hostname_valid(const char *s);

// The longest hostname in use: AF_HOSTNAME_MAX with the number mDNS adds
// after a clash.
#define AF_HOSTNAME_IN_USE_MAX (AF_HOSTNAME_MAX + 4u)

// Whether s is a host alias: 1 to 253 bytes of dot-separated labels, each 1
// to 63 ASCII letters, digits and hyphens.
bool af_host_alias_valid(const char *s);

// Whether s is an authorised website in lower case: http:// or https://, a
// host and an optional :port, at most AF_AUTHORISED_WEBSITE_MAX bytes. The
// host is a DNS name as a host alias, an IPv4 address, or an IPv6 address in
// brackets.
bool af_authorised_website_valid(const char *s);

// Whether ms is a boot window length SET_SETTINGS accepts.
bool af_boot_window_valid(uint16_t ms);

// Whether s is a rescan interval SET_SETTINGS accepts.
bool af_rescan_valid(uint32_t s);

// Whether db is a rescan threshold SET_SETTINGS accepts.
bool af_rescan_db_valid(uint16_t db);

// Whether SET_RGB accepts flags and count.
bool af_rgb_valid(uint16_t flags, uint32_t count);

// Reads the boot colours from the stored blob[0..len), len 0 without one,
// into colours, which holds AF_RGB_MAX colours, and count. A blob of the wrong
// length, or with a count of 0 or over AF_RGB_MAX, reads as one colour, off.
void af_rgb_boot_parse(const uint8_t *blob, size_t len, uint8_t *colours,
                       uint16_t *count);

// Whether an interface is the access point, in any of its states.
bool af_interface_ap(af_interface_t interface);

// Reads a MAJOR.MINOR.PATCH version from s, at most max bytes or up to a
// zero byte. Returns false for anything else.
bool af_version_parse(const char *s, size_t max, uint32_t version[3]);

// Reads the commit from the AF_IMAGE_COMMIT_LEN bytes an image contains it in.
// commit is "" when they aren't at least 4 lowercase hex digits followed by
// zeros.
void af_image_commit_parse(const uint8_t *image_commit,
                           char commit[AF_COMMIT_MAX + 1]);

// Reads the version and commit of a factory app from its image's
// esp_app_desc_t project_name and version, AF_IMAGE_VERSION_LEN bytes each, and
// the AF_IMAGE_COMMIT_LEN bytes at AF_IMAGE_COMMIT_OFFSET. The version is 0.0.0
// and commit "" when the project isn't AF_FACTORY_PROJECT. Otherwise commit is
// from af_image_commit_parse().
void af_factory_info(const char *project, const char *version_text,
                     const uint8_t *image_commit, uint8_t version[3],
                     char commit[AF_COMMIT_MAX + 1]);

// Runs the AIRFROG_CMD in req[0..len), len at least 2, from caller. Writes
// the response to reply, which holds AF_COMMAND_REPLY_MAX bytes, or to
// result->msg.
void af_command(af_core_t *core, const af_caller_t *caller,
                const af_platform_t *platform, const uint8_t *req, size_t len,
                uint8_t *reply, af_command_result_t *result);

// Ends conn's firmware update, if it has one. Called when conn closes.
void af_command_closed(af_core_t *core, const void *conn,
                       const af_platform_t *platform);

// Ends a firmware update started over the access point started with the
// recovery button once the button's 5 minutes have ended and AF_INSTALL_MS
// has passed since its last OTA_BEGIN or OTA_WRITE. OTA requests check this
// first. Returns true when it ended one.
bool af_ota_expire(af_core_t *core, const af_platform_t *platform);

#endif
