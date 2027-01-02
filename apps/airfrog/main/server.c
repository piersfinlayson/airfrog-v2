// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Every session's state is changed only in the HTTP server's task. The
// target's task returns finished jobs and TARGET changes through
// httpd_queue_work().
//
// ESP-IDF closes a session by queuing the close of its session slot. It
// queues one for every close frame and treats a client's socket ending as
// one. A second close of the same session would close whichever connection
// has taken the slot by then. So Airfrog never closes a session itself. It
// ends the session's socket and ESP-IDF closes the session. ESP-IDF also
// queues the close again each time it finds the socket readable before the
// first close runs. Airfrog can't prevent that.

#include "server.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "airfrog_commit.h"
#include "airfrog_image.h"
#include "command.h"
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "ext_command.h"
#include "factory_app.h"
#include "leds.h"
#include "low_memory.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "serial.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "ota.h"
#include "pins.h"
#include "proto.h"
#if CONFIG_AIRFROG_QEMU_ETHERNET
#include "qemu_eth.h"
#endif
#include "release_keys.h"
#include "rules.h"
#include "runtime.h"
#include "settings.h"
#include "storage.h"
#include "target_task.h"
#include "web.h"
#include "wifi.h"
#if CONFIG_SPIRAM
#include "esp_psram.h"
#endif

// Three pings fit in PING_TIMEOUT_MS, so one or two lost pings don't close a
// live session.
#define PING_MS 5000
#define PING_TIMEOUT_MS 15000

// How often ping() runs, and how long a closing session waits before Airfrog
// ends its socket, unless a restart or a change of network waits for it
// (CLOSE_DELIVERY_MS). ping() also marks every session as used this often and
// checks the login deadline, so a session that hasn't logged in is closed 5
// to 6 s after HELLO.
#define CLOSE_WAIT_MS 1000

// A load of Airfrog's home page opens the page, /logo.png and /favicon.png at
// once, then /setup.js.
#define HTTP_SOCKETS 3

// The shortest wait before a restart, so a response over serial is sent.
#define RESTART_DELAY_MS 500

// The longest wait, before a restart or a change of network, for the
// sessions closed for it to answer their close frames, from the last of
// those closes. Restarting or leaving the network sooner can lose a close
// frame that is still being sent.
#define CLOSE_DELIVERY_MS 5000
#define CLOSE_DELIVERY_POLL_MS 50
// How long after a change of network a new session is closed too: until the
// station has left its network.
#define NETWORK_SETTLE_MS (WIFI_SWITCH_DELAY_MS + 1000)


// How long a connection over the access point has the rights of the access
// point started with the recovery button.
#define BUTTON_AP_MS ((int64_t)AF_BUTTON_AP_MIN * 60 * 1000)

// The longest Host Airfrog accepts, a host alias or a bracketed IPv6 address
// with a port, and a terminator.
#define HOST_MAX (AF_HOST_ALIAS_MAX + sizeof(":65535"))
#define ORIGIN_MAX (sizeof("http://") - 1 + HOST_MAX)

// ESP-IDF reads at most 49 bytes of Sec-WebSocket-Protocol when it answers
// the upgrade (esp_http_server/src/httpd_ws.c:178), so Airfrog reads the
// same.
#define SUBPROTOCOLS_MAX 50

static const char *TAG = "server";

extern const char page_start[] asm("_binary_index_html_start");
extern const char page_end[] asm("_binary_index_html_end");
extern const char setup_start[] asm("_binary_setup_js_start");
extern const char setup_end[] asm("_binary_setup_js_end");

// sessions[i] is the server's state for core.conns[i].
typedef struct session {
    bool used;
    bool closing;
    int64_t closing_since_ms;
    // Closed for a restart or a change of network, which waits for the
    // client's answer.
    bool delivering;
    int fd;
    uint32_t id;
    af_conn_t *conn;
    target_job_t *job;
    int64_t last_rx_ms;
    int64_t last_ping_ms;
    // The address the client connected to, network byte order.
    bool local_v6;
    uint32_t local_v4;
    uint8_t local_v6_addr[16];
#if CONFIG_AIRFROG_QEMU_ETHERNET
    // test/qemu_ws.py: the session counts as over the access point.
    bool qemu_ap;
#endif
} session_t;

static httpd_handle_t server;
static af_core_t core;
static const uint8_t release_keys[] = AF_RELEASE_KEY_BYTES;
_Static_assert(sizeof(release_keys) == AF_RELEASE_KEY_COUNT * AF_RELEASE_KEY_LEN,
               "release_keys.h's keys are AF_RELEASE_KEY_LEN bytes each");
// HELLO with the release keys and the Airfrog manifest's address.
#define HELLO_LEN \
    (AF_HELLO_HEAD + sizeof(release_keys) + 2 + sizeof(AF_MANIFEST_URL) - 1)
// AP mode started while Airfrog had neither a password nor a saved network,
// until SET_WIFI_STA or the end of AP mode. The WiFi task sets it.
static atomic_bool first_setup;
// When the recovery button's 5 minutes end, or 0. Once they have ended it
// stays until an install that started during them ends, which keeps AP mode
// on.
static int64_t button_until_ms;
static af_ext_store_t store;
static af_host_aliases_t host_aliases;
static char hostname[AF_HOSTNAME_MAX + 1];
static af_settings_t settings;
// The claim's number when last looked at, so that the target's task
// releases the lines its holder used once the claim ends.
static uint32_t claim_number;
// core.claim, which the extension task shares.
static portMUX_TYPE claim_lock = portMUX_INITIALIZER_UNLOCKED;
static session_t sessions[AF_MAX_SESSIONS];
static uint32_t next_id = 1;
// When a graceful restart stops waiting for the claim, or 0.
static int64_t restart_by_ms;
static bool restart_started;
// Work for the HTTP server's task is queued at most once of each kind, so a
// server task blocked in a send doesn't fill the control socket's queue.
// ping() also does what a full queue left undone, so nothing is lost and the
// target's task never waits for the server's.
static atomic_bool ping_queued;
static atomic_bool push_queued;
static atomic_bool push_pending;
static atomic_bool finish_queued;
static atomic_bool ext_queued;
static atomic_bool claim_queued;
// Finished jobs, oldest first, until the server's task sends their responses.
static portMUX_TYPE done_lock = portMUX_INITIALIZER_UNLOCKED;
static target_job_t *done_head;
static target_job_t *done_tail;

static int64_t now_ms(void) {
    return esp_timer_get_time() / 1000;
}

static void restart_soon(void);

// ---------------------------------------------------------------------------
// Host and Origin
// ---------------------------------------------------------------------------

// The server's sockets are IPv6, so an IPv4 address is IPv4-mapped.
static void addr_text(const struct sockaddr_in6 *addr, char *out,
                      size_t size) {
    if (addr->sin6_family == AF_INET) {
        inet_ntop(AF_INET, &((const struct sockaddr_in *)addr)->sin_addr, out,
                  size);
    } else if (IN6_IS_ADDR_V4MAPPED(&addr->sin6_addr)) {
        inet_ntop(AF_INET, &addr->sin6_addr.s6_addr[12], out, size);
    } else {
        inet_ntop(AF_INET6, &addr->sin6_addr, out, size);
    }
}

// The address the client connected to.
static void local_ip(int fd, char *ip, size_t size) {
    struct sockaddr_in6 addr;
    socklen_t addr_len = sizeof(addr);
    ip[0] = '\0';
    if (getsockname(fd, (struct sockaddr *)&addr, &addr_len) == 0) {
        addr_text(&addr, ip, size);
    }
}

// Records the address the client connected to.
static void session_local(session_t *s) {
    struct sockaddr_in6 addr;
    socklen_t addr_len = sizeof(addr);
    if (getsockname(s->fd, (struct sockaddr *)&addr, &addr_len) != 0) {
        return;
    }
    if (addr.sin6_family == AF_INET) {
        s->local_v4 = ((const struct sockaddr_in *)&addr)->sin_addr.s_addr;
    } else if (IN6_IS_ADDR_V4MAPPED(&addr.sin6_addr)) {
        memcpy(&s->local_v4, &addr.sin6_addr.s6_addr[12], 4);
    } else {
        s->local_v6 = true;
        memcpy(s->local_v6_addr, addr.sin6_addr.s6_addr, 16);
    }
}

// Whether the client connected to the access point's address.
static bool over_ap(const session_t *s) {
#if CONFIG_AIRFROG_QEMU_ETHERNET
    if (s->qemu_ap) {
        return true;
    }
#endif
    wifi_status_t wifi;
    wifi_get_status(&wifi);
    if (!wifi.ap_up) {
        return false;
    }
    return s->local_v6 ? memcmp(s->local_v6_addr, wifi.ap_ipv6, 16) == 0
                       : s->local_v4 == wifi.ap_ip_addr;
}

// Whether the recovery button's 5 minutes are running.
static bool button_running(void *ctx) {
    (void)ctx;
    return button_until_ms && now_ms() < button_until_ms;
}

// How the session's client is connected now.
static af_interface_t session_interface(const session_t *s) {
    if (!over_ap(s)) {
        return AF_INTERFACE_STATION;
    }
    if (button_running(NULL)) {
        return AF_INTERFACE_AP_BUTTON;
    }
    return atomic_load(&first_setup) ? AF_INTERFACE_AP_FIRST_SETUP
                                     : AF_INTERFACE_AP;
}

_Static_assert(WIFI_HOSTNAME_IN_USE_MAX == AF_HOSTNAME_IN_USE_MAX,
               "The hostname in use has one maximum length");

// The hostname mDNS advertises, or the saved one before mDNS starts or
// while a change waits to be applied.
static void hostname_in_use(char *name) {
    if (!wifi_hostname_in_use(hostname, name)) {
        strlcpy(name, hostname, WIFI_HOSTNAME_IN_USE_MAX + 1);
    }
}

static bool host_ok(httpd_req_t *req, const char *host) {
    char name[HOST_MAX];
    if (host[0] == '[') {
        strlcpy(name, host + 1, sizeof(name));
        char *end = strchr(name, ']');
        if (!end) {
            return false;
        }
        *end = '\0';
    } else {
        strlcpy(name, host, sizeof(name));
        char *colon = strchr(name, ':');
        if (colon) {
            *colon = '\0';
        }
    }
    char ip[INET6_ADDRSTRLEN];
    local_ip(httpd_req_to_sockfd(req), ip, sizeof(ip));
    char in_use[WIFI_HOSTNAME_IN_USE_MAX + 1];
    hostname_in_use(in_use);
    char local[sizeof(in_use) + sizeof(".local")];
    snprintf(local, sizeof(local), "%s.local", in_use);
    if (strcasecmp(name, in_use) == 0 || strcasecmp(name, local) == 0 ||
        (ip[0] && strcasecmp(name, ip) == 0)) {
        return true;
    }
    for (unsigned i = 0; i < host_aliases.count; i++) {
        if (strcasecmp(name, host_aliases.alias[i]) == 0) {
            return true;
        }
    }
    return false;
}

// Checks that Host is Airfrog's hostname in use, with or without .local, the
// address the client connected to or a host alias, against DNS rebinding.
// Returns false when it has responded.
static bool guard(httpd_req_t *req) {
    char host[HOST_MAX] = "";
    wifi_status_t wifi;
    wifi_get_status(&wifi);
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) ==
            ESP_OK &&
        host_ok(req, host)) {
        return true;
    }
    if (wifi.ap_up) {
        // A phone checking for a captive portal opens Airfrog's home page.
        char location[32];
        snprintf(location, sizeof(location), "http://%s/", wifi.ap_ip);
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", location);
    } else {
        httpd_resp_set_status(req, "421 Misdirected Request");
    }
    httpd_resp_send(req, NULL, 0);
    return false;
}

// Runs before every handler of web.c's. With memory very low, sends 503.
static bool page_guard(httpd_req_t *req) {
    bool low = very_low_memory();
#if CONFIG_AIRFROG_QEMU_ETHERNET
    // test/qemu_ws.py's routes fill and free the memory.
    low = low && strncmp(req->uri, "/qemu-", 6) != 0;
#endif
    if (!low) {
        return guard(req);
    }
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_send(req, NULL, 0);
    return false;
}

// Origin is absent or http:// followed by Host.
static bool origin_ok(httpd_req_t *req) {
    size_t len = httpd_req_get_hdr_value_len(req, "Origin");
    if (len == 0) {
        return true;
    }
    char origin[ORIGIN_MAX];
    char host[HOST_MAX];
    if (len >= sizeof(origin) ||
        httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin)) !=
            ESP_OK ||
        httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) !=
            ESP_OK) {
        return false;
    }
    return strncmp(origin, "http://", 7) == 0 && strcmp(origin + 7, host) == 0;
}

static bool subprotocol_offered(httpd_req_t *req) {
    char list[SUBPROTOCOLS_MAX];
    if (httpd_req_get_hdr_value_str(req, "Sec-WebSocket-Protocol", list,
                                    sizeof(list)) != ESP_OK) {
        return false;
    }
    char *save;
    for (char *t = strtok_r(list, ", ", &save); t;
         t = strtok_r(NULL, ", ", &save)) {
        if (strcmp(t, AF_SUBPROTOCOL) == 0) {
            return true;
        }
    }
    return false;
}

static esp_err_t respond(httpd_req_t *req, const char *status) {
    httpd_resp_set_status(req, status);
    httpd_resp_send(req, NULL, 0);
    return ESP_FAIL;
}

// ---------------------------------------------------------------------------
// Sending
// ---------------------------------------------------------------------------

// ping() ends the socket after CLOSE_WAIT_MS unless ESP-IDF closes the
// session first, or a restart or a change of network waits for the session.
static void mark_closing(session_t *s) {
    if (!s->closing) {
        s->closing = true;
        s->closing_since_ms = now_ms();
    }
}

static void send_frame(session_t *s, httpd_ws_type_t type, uint8_t *data,
                       size_t len) {
    httpd_ws_frame_t f = {
        .final = true,
        .type = type,
        .payload = data,
        .len = len,
    };
    if (httpd_ws_send_frame_async(server, s->fd, &f) != ESP_OK) {
        mark_closing(s);
    }
}

// The client answers the close frame with its own, and the server then closes
// the socket.
static void close_session_reason(session_t *s, uint16_t code,
                                 const char *reason) {
    if (s->closing) {
        return;
    }
    uint8_t payload[2 + AF_CLOSE_REASON_MAX] = {(uint8_t)(code >> 8),
                                                (uint8_t)code};
    size_t n = strnlen(reason, AF_CLOSE_REASON_MAX);
    memcpy(payload + 2, reason, n);
    send_frame(s, HTTPD_WS_TYPE_CLOSE, payload, 2 + n);
    mark_closing(s);
}

static void close_session(session_t *s, uint16_t code) {
    close_session_reason(s, code, "");
}

static void send_reply(session_t *s, uint8_t *msg, uint16_t type,
                       size_t len) {
    size_t n = af_reply(&core, s->conn, msg, type, len, now_ms());
    send_frame(s, HTTPD_WS_TYPE_BINARY, msg, n);
}

static void send_error(session_t *s, af_err_t code) {
    uint8_t msg[AF_HEADER_LEN + AF_ERROR_HEAD];
    size_t n = af_error_payload(msg + AF_HEADER_LEN, code, NULL);
    send_reply(s, msg, AF_MSG_ERROR, n);
}

static void send_target(session_t *s, bool reply) {
    uint8_t msg[AF_HEADER_LEN + AF_TARGET_LEN_MAX];
    size_t len = target_report(msg + AF_HEADER_LEN);
    if (reply) {
        send_reply(s, msg, AF_MSG_TARGET, len);
    } else {
        size_t n = af_push(s->conn, msg, AF_MSG_TARGET, len);
        send_frame(s, HTTPD_WS_TYPE_BINARY, msg, n);
    }
}

// Has the target's task release the lines a claim holder used, once the
// claim has ended. A graceful restart starts once there isn't a claim or its
// timeout has passed.
static void check_claim(void) {
    int64_t now = now_ms();
    uint32_t number = af_claim_number(&core, now);
    if (claim_number && number != claim_number) {
        target_claim_ended(claim_number);
    }
    claim_number = number;
    if (restart_by_ms && (!number || now >= restart_by_ms)) {
        restart_soon();
    }
}

// ---------------------------------------------------------------------------
// AIRFROG_CMD
// ---------------------------------------------------------------------------

static void get_hw_info(void *ctx, af_hw_info_t *info) {
    (void)ctx;
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    info->chip = CONFIG_IDF_FIRMWARE_CHIP_ID;
    info->model = AF_MODEL;
    info->chip_rev[0] = (uint8_t)(chip.revision / 100);
    info->chip_rev[1] = (uint8_t)(chip.revision % 100);
    esp_flash_get_size(NULL, &info->flash);
#if CONFIG_SPIRAM
    info->psram = (uint32_t)esp_psram_get_size();
#endif
    esp_read_mac(info->mac, ESP_MAC_WIFI_STA);
    esp_efuse_mac_get_default(info->factory_mac);
}

static void get_fw_info(void *ctx, af_fw_info_t *info) {
    (void)ctx;
    unsigned v[3] = {0};
    sscanf(esp_app_get_description()->version, "%u.%u.%u", &v[0], &v[1],
           &v[2]);
    for (int i = 0; i < 3; i++) {
        info->version[i] = (uint8_t)v[i];
    }
    esp_bootloader_desc_t desc;
    if (esp_ota_get_bootloader_description(NULL, &desc) == ESP_OK) {
        info->bootloader = (uint16_t)desc.version;
        uint8_t commit[AF_IMAGE_COMMIT_LEN];
        if (esp_flash_read(NULL, commit,
                           CONFIG_BOOTLOADER_OFFSET_IN_FLASH +
                               AF_BOOTLOADER_COMMIT_OFFSET,
                           sizeof(commit)) == ESP_OK) {
            af_image_commit_parse(commit, info->bootloader_commit);
        }
    }
    ext_rt_wamr(info->wamr);
    strlcpy(info->commit, AIRFROG_COMMIT, sizeof(info->commit));
    factory_app_info(info->factory_version, info->factory_commit);
    strlcpy(info->version_text, esp_app_get_description()->version,
            sizeof(info->version_text));
    ota_running_sha256(info->sha256);
}

static void get_wifi_sta(void *ctx, af_wifi_sta_t *out) {
    (void)ctx;
    wifi_status_t wifi;
    wifi_get_status(&wifi);
    switch (wifi.state) {
    case WIFI_STATE_CONNECTED:
        out->state = AF_STA_STATE_CONNECTED;
        break;
    case WIFI_STATE_CONNECTING:
        out->state = AF_STA_STATE_CONNECTING;
        break;
    case WIFI_STATE_FAILED:
        out->state = AF_STA_STATE_FAILED;
        break;
    default:
        out->state = AF_STA_STATE_DISABLED;
        break;
    }
    switch (wifi.reason) {
    case WIFI_FAIL_NETWORK_NOT_FOUND:
        out->reason = AF_STA_REASON_NETWORK_NOT_FOUND;
        break;
    case WIFI_FAIL_WRONG_PASSWORD:
        out->reason = AF_STA_REASON_WRONG_PASSWORD;
        break;
    case WIFI_FAIL_OTHER:
        out->reason = AF_STA_REASON_OTHER;
        break;
    default:
        break;
    }
    if (out->state == AF_STA_STATE_CONNECTED) {
        out->rssi = wifi_rssi();
        memcpy(out->ipv6, wifi.ipv6, 16);
    }
    memcpy(out->ipv4.addr, &wifi.ipv4.addr, 4);
    memcpy(out->ipv4.netmask, &wifi.ipv4.netmask, 4);
    memcpy(out->ipv4.gateway, &wifi.ipv4.gateway, 4);
    memcpy(out->ipv4.dns, &wifi.ipv4.dns, 4);
    out->ipv4.mode = wifi.ipv4.fixed ? AF_IPV4_MODE_STATIC : AF_IPV4_MODE_DHCP;
    out->password = wifi.password;
    strlcpy(out->ssid, wifi.ssid, sizeof(out->ssid));
}

static void get_wifi_ap(void *ctx, af_wifi_ap_t *out) {
    (void)ctx;
    wifi_status_t wifi;
    wifi_get_status(&wifi);
    strlcpy(out->ssid, wifi.ap_ssid, sizeof(out->ssid));
    if (wifi.ap_up) {
        out->state = AF_AP_STATE_ON;
        out->stations = wifi_ap_stations();
        memcpy(out->ipv4, &wifi.ap_ip_addr, 4);
        memcpy(out->ipv6, wifi.ap_ipv6, 16);
    }
}

static bool set_wifi_sta(void *ctx, const af_wifi_config_t *cfg) {
    (void)ctx;
    wifi_ipv4_t ipv4 = {.fixed = cfg->ipv4.mode == AF_IPV4_MODE_STATIC};
    memcpy(&ipv4.addr, cfg->ipv4.addr, 4);
    memcpy(&ipv4.netmask, cfg->ipv4.netmask, 4);
    memcpy(&ipv4.gateway, cfg->ipv4.gateway, 4);
    memcpy(&ipv4.dns, cfg->ipv4.dns, 4);
    // Airfrog joins the network once the close frames are delivered
    // (NEXT_JOIN).
    return wifi_save_credentials(cfg->ssid,
                                 cfg->keep_password ? NULL : cfg->password,
                                 &ipv4) == ESP_OK;
}

static bool set_wifi_ap(void *ctx, const char *ssid, const char *password) {
    (void)ctx;
    return wifi_save_ap(ssid, password) == ESP_OK;
}

static int64_t platform_now_ms(void *ctx) {
    (void)ctx;
    return now_ms();
}

static bool save_password(void *ctx, const af_password_t *pw) {
    (void)ctx;
    return settings_save_password(pw);
}

static void get_hostname(void *ctx, char *name, char *configured) {
    (void)ctx;
    hostname_in_use(name);
    strlcpy(configured, hostname, AF_HOSTNAME_MAX + 1);
}

static uint32_t lookup_hostname(void *ctx, const char *name) {
    (void)ctx;
    return wifi_lookup_hostname(name);
}

static bool set_hostname(void *ctx, const char *name) {
    (void)ctx;
    return settings_save_hostname(name);
}

static void get_host_aliases(void *ctx, af_host_aliases_t *aliases) {
    (void)ctx;
    *aliases = host_aliases;
}

static bool set_host_aliases(void *ctx, const af_host_aliases_t *aliases) {
    (void)ctx;
    if (!settings_save_host_aliases(aliases)) {
        return false;
    }
    host_aliases = *aliases;
    return true;
}

// Airfrog doesn't use the list, so it is read from NVS when asked for.
static void get_authorised_websites(void *ctx,
                                    af_authorised_websites_t *websites) {
    (void)ctx;
    settings_load_authorised_websites(websites);
}

static bool set_authorised_websites(void *ctx,
                                    const af_authorised_websites_t *websites) {
    (void)ctx;
    return settings_save_authorised_websites(websites);
}

static size_t get_pin_map(void *ctx, uint8_t *out) {
    (void)ctx;
    return af_pin_map_payload(target_active_board(), out);
}

_Static_assert(AF_TARGET_LEN_MAX <= AF_COMMAND_REPLY_MAX,
               "TARGET's payload fits get_target's buffer");

static size_t get_target(void *ctx, uint8_t *out) {
    (void)ctx;
    return target_report(out);
}

static size_t get_boards(void *ctx, uint8_t *out) {
    (void)ctx;
    return af_boards_payload(out);
}

static void get_settings(void *ctx, af_settings_t *out) {
    (void)ctx;
    *out = settings;
}

static uint16_t boot_window_auto(void *ctx) {
    (void)ctx;
    return af_boot_window_auto();
}

static bool board_valid(void *ctx, uint32_t board) {
    (void)ctx;
    return af_board_valid(board);
}

static bool set_settings(void *ctx, const af_settings_t *s) {
    (void)ctx;
    if (!settings_save(s, &settings)) {
        return false;
    }
    settings = *s;
    leds_status_disabled(s->flags & AF_SETTINGS_FLAG_STATUS_LED_DISABLED);
    target_settings(s);
    wifi_set_power_save(s->flags & AF_SETTINGS_FLAG_WIFI_POWER_SAVE);
    wifi_set_rescan(s->wifi_rescan_s, s->wifi_rescan_db);
    return true;
}

static void wifi_scan_start(void *ctx) {
    (void)ctx;
    wifi_scan();
}

// wifi_scan_get() copies the WiFi component's scan states and security
// values as AWP's.
_Static_assert((int)WIFI_SCAN_NONE == AF_SCAN_STATE_NONE &&
                   (int)WIFI_SCAN_RUNNING == AF_SCAN_STATE_SCANNING &&
                   (int)WIFI_SCAN_DONE == AF_SCAN_STATE_DONE &&
                   (int)WIFI_SCAN_FAILED == AF_SCAN_STATE_FAILED,
               "WiFi scan states are AWP's");
_Static_assert((int)WIFI_SECURITY_OPEN == AF_SCAN_SECURITY_OPEN &&
                   (int)WIFI_SECURITY_PASSWORD == AF_SCAN_SECURITY_PASSWORD &&
                   (int)WIFI_SECURITY_OTHER == AF_SCAN_SECURITY_UNSUPPORTED,
               "WiFi security values are AWP's");
_Static_assert(WIFI_SCAN_MAX <= AF_SCAN_MAX, "WIFI_SCAN lists every network found");

static void wifi_scan_get(void *ctx, af_scan_t *scan) {
    (void)ctx;
    static wifi_scan_t found;
    wifi_scan_results(&found);
    scan->state = (uint16_t)found.state;
    scan->count = found.count;
    for (unsigned i = 0; i < found.count && i < AF_SCAN_MAX; i++) {
        scan->networks[i].rssi = found.networks[i].rssi;
        scan->networks[i].security = (uint8_t)found.networks[i].security;
        scan->networks[i].channel = found.networks[i].channel;
        strlcpy(scan->networks[i].ssid, found.networks[i].ssid,
                sizeof(scan->networks[i].ssid));
    }
}

static void ap_stop(void *ctx) {
    (void)ctx;
    wifi_ap_stop();
}

static void extension(void *ctx, const af_core_t *c, const af_caller_t *caller,
                      uint16_t command, const uint8_t *p, size_t len,
                      af_command_result_t *result) {
    (void)ctx;
    af_ext_command(&store, c, caller, command, p, len, result);
    if ((command == AF_CMD_EXT_FINISH || command == AF_CMD_EXT_REMOVE) &&
        !result->error && !result->close) {
        ext_rt_sync(&store);
    }
}

static uint16_t status_led_get(void *ctx) {
    (void)ctx;
    return leds_status_override();
}

static void status_led_set(void *ctx, uint16_t mode) {
    (void)ctx;
    leds_status_set_override(mode);
}

static void locate(void *ctx) {
    (void)ctx;
    leds_locate();
}

static void rgb_get(void *ctx, af_rgb_t *rgb) {
    (void)ctx;
    leds_rgb_current(rgb);
    settings_load_rgb_boot(rgb->boot[0], &rgb->boot_count);
}

static af_err_t rgb_save_boot(void *ctx, const uint8_t *colours,
                              uint16_t count) {
    (void)ctx;
    esp_err_t err = settings_save_rgb_boot(colours, count);
    if (err == ESP_ERR_NVS_NOT_ENOUGH_SPACE) {
        return AF_ERR_NO_SPACE;
    }
    return err == ESP_OK ? 0 : AF_ERR_INTERNAL_ERROR;
}

static void rgb_set(void *ctx, const uint8_t *colours, uint16_t count) {
    (void)ctx;
    leds_rgb_set(colours, count);
}

static const af_platform_t platform = {
    .get_hw_info = get_hw_info,
    .get_fw_info = get_fw_info,
    .get_wifi_sta = get_wifi_sta,
    .get_wifi_ap = get_wifi_ap,
    .set_wifi_sta = set_wifi_sta,
    .save_password = save_password,
    .get_hostname = get_hostname,
    .lookup_hostname = lookup_hostname,
    .set_hostname = set_hostname,
    .get_host_aliases = get_host_aliases,
    .set_host_aliases = set_host_aliases,
    .get_authorised_websites = get_authorised_websites,
    .set_authorised_websites = set_authorised_websites,
    .get_pin_map = get_pin_map,
    .get_target = get_target,
    .get_boards = get_boards,
    .get_settings = get_settings,
    .boot_window_auto = boot_window_auto,
    .board_valid = board_valid,
    .set_settings = set_settings,
    .ota_pending = ota_pending,
    .ota_slot_size = ota_slot_size,
    .ota_begin = ota_begin,
    .ota_write = ota_write,
    .ota_finish = ota_finish,
    .ota_abort = ota_abort,
    .ota_confirm = ota_confirm,
    .wifi_scan_start = wifi_scan_start,
    .wifi_scan_get = wifi_scan_get,
    .wifi_ap_stop = ap_stop,
    .extension = extension,
    .set_wifi_ap = set_wifi_ap,
    .now_ms = platform_now_ms,
    .button_running = button_running,
    .status_led_get = status_led_get,
    .status_led_set = status_led_set,
    .locate = locate,
    .rgb_get = rgb_get,
    .rgb_save_boot = rgb_save_boot,
    .rgb_set = rgb_set,
};

static void close_all(uint16_t code) {
    for (int i = 0; i < AF_MAX_SESSIONS; i++) {
        if (sessions[i].used) {
            close_session(&sessions[i], code);
        }
    }
}

static void queue_once(atomic_bool *queued, httpd_work_fn_t work);

// What follows once the close frames are delivered.
#define NEXT_RESTART 1u
#define NEXT_HOSTNAME 2u
#define NEXT_JOIN 4u
// Restart the access point with its saved settings.
#define NEXT_AP 8u
static unsigned next_steps;
static int64_t next_since_ms;
// The code a session opened while next_steps waits is closed with.
static uint16_t next_code;
// Until when a session opened after a change of network is closed with
// AF_CLOSE_NETWORK_SETTINGS_CHANGED.
static int64_t settle_until_ms;
static esp_timer_handle_t delivery_timer;
static atomic_bool delivery_queued;

// Restarts, or applies the saved hostname or network, once every session
// closed for it has answered its close frame, or after CLOSE_DELIVERY_MS.
static void delivered(void *arg) {
    (void)arg;
    atomic_store(&delivery_queued, false);
    if (!next_steps) {
        return;
    }
    int64_t waited = now_ms() - next_since_ms;
    bool waiting = false;
    for (int i = 0; i < AF_MAX_SESSIONS; i++) {
        waiting = waiting || (sessions[i].used && sessions[i].delivering);
    }
    if ((waiting && waited < CLOSE_DELIVERY_MS) ||
        ((next_steps & NEXT_RESTART) && waited < RESTART_DELAY_MS)) {
        return;
    }
    unsigned steps = next_steps;
    next_steps = 0;
    esp_timer_stop(delivery_timer);
    for (int i = 0; i < AF_MAX_SESSIONS; i++) {
        sessions[i].delivering = false;
    }
    if (waiting) {
        ESP_LOGW(TAG, "Close frames not answered in %d ms", CLOSE_DELIVERY_MS);
    }
    if (steps & NEXT_RESTART) {
        esp_restart();
    }
#if !CONFIG_AIRFROG_QEMU_ETHERNET
    // QEMU's Ethernet stays on its network.
    if (steps & (NEXT_HOSTNAME | NEXT_JOIN)) {
        settle_until_ms = now_ms() + NETWORK_SETTLE_MS;
    }
#endif
    if (steps & NEXT_AP) {
        wifi_ap_apply();
    }
    if (steps & NEXT_HOSTNAME) {
        wifi_set_hostname(hostname);
    }
    if (steps & NEXT_JOIN) {
        wifi_join_saved();
    }
}

static void delivery_poll(void *arg) {
    (void)arg;
    queue_once(&delivery_queued, delivered);
}

// Whether a session closes for steps: every session, or for NEXT_AP alone
// those over the access point.
static bool closes_for(const session_t *s, unsigned steps) {
    return steps != NEXT_AP || over_ap(s);
}

// Closes every session steps closes with code, then runs steps once the close
// frames are delivered. The wait's limit runs from the start of the last
// call.
static void close_then(uint16_t code, unsigned steps) {
    next_since_ms = now_ms();
    if (!next_steps) {
        esp_timer_start_periodic(delivery_timer,
                                 CLOSE_DELIVERY_POLL_MS * 1000);
    }
    next_steps |= steps;
    next_code = (next_steps & NEXT_RESTART) ? AF_CLOSE_GOING_AWAY : code;
    // A session already closing for longer than the limit isn't waited for
    // again.
    for (int i = 0; i < AF_MAX_SESSIONS; i++) {
        session_t *s = &sessions[i];
        if (s->used && closes_for(s, steps) &&
            (!s->closing ||
             next_since_ms - s->closing_since_ms < CLOSE_DELIVERY_MS)) {
            close_session(s, code);
            s->delivering = true;
        }
    }
}

// A session opened during a restart's or a network change's wait, or just
// after a network change, closes as the others did.
static void close_if_changing(session_t *s) {
    if (next_steps && closes_for(s, next_steps)) {
        close_session(s, next_code);
        s->delivering = true;
    } else if (now_ms() < settle_until_ms) {
        close_session(s, AF_CLOSE_NETWORK_SETTINGS_CHANGED);
    }
}

static void restart_soon(void) {
    restart_by_ms = 0;
    if (restart_started) {
        return;
    }
    restart_started = true;
    close_then(AF_CLOSE_GOING_AWAY, NEXT_RESTART);
}

// What follows a successful AIRFROG_CMD, from a session or over serial.
static void after_command(uint16_t cmd, const af_command_result_t *result) {
    switch (result->after) {
    case AF_AFTER_PASSWORD:
        close_all(AF_CLOSE_PASSWORD_CHANGED);
        ESP_LOGI(TAG, "Password %s", core.password.set ? "set" : "removed");
        break;
    case AF_AFTER_NETWORK:
        if (cmd == AF_CMD_SET_WIFI_STA) {
            atomic_store(&first_setup, false);
        }
        close_then(AF_CLOSE_NETWORK_SETTINGS_CHANGED,
                   cmd == AF_CMD_SET_HOSTNAME ? NEXT_HOSTNAME : NEXT_JOIN);
        break;
    case AF_AFTER_AP:
        ESP_LOGI(TAG, "Access point settings saved");
        close_then(AF_CLOSE_NETWORK_SETTINGS_CHANGED, NEXT_AP);
        break;
    case AF_AFTER_RESTART:
        if (cmd == AF_CMD_RESTART) {
            ESP_LOGI(TAG, "Restarting");
        }
        restart_soon();
        break;
    case AF_AFTER_RESTART_GRACEFUL: {
        int64_t by = now_ms() + result->restart_ms;
        if (!restart_by_ms || by < restart_by_ms) {
            restart_by_ms = by;
        }
        ESP_LOGI(TAG, "Restarting once the claim is released");
        check_claim();
        break;
    }
    case AF_AFTER_RESTART_CANCEL:
        if (restart_by_ms) {
            restart_by_ms = 0;
            ESP_LOGI(TAG, "Restart cancelled");
        }
        break;
    case AF_AFTER_NOTHING:
        break;
    }
    if (cmd == AF_CMD_SET_HOSTNAME) {
        settings_load_hostname(hostname);
        ESP_LOGI(TAG, "Hostname %s", hostname);
    }
}

static void command(session_t *s, const af_request_t *r,
                    af_interface_t interface) {
    static uint8_t msg[AF_HEADER_LEN + AF_COMMAND_REPLY_MAX];
    af_command_result_t result;
    const af_caller_t caller = {s->conn, interface, af_session_key(s->conn)};
    af_command(&core, &caller, &platform, r->payload, r->len,
               msg + AF_HEADER_LEN, &result);
    if (result.close) {
        close_session(s, AF_CLOSE_PROTOCOL_ERROR);
        return;
    }
    if (result.error) {
        send_error(s, result.error);
        return;
    }
    send_reply(s, result.msg ? result.msg : msg, AF_MSG_AIRFROG_CMD, result.len);
    free(result.msg);
    after_command(af_get16(r->payload), &result);
}

// ---------------------------------------------------------------------------
// Serial
// ---------------------------------------------------------------------------

typedef struct serial_work {
    af_serial_t *serial;
    af_serial_result_t *result;
    SemaphoreHandle_t done;
} serial_work_t;

static void serial_line(void *arg) {
    serial_work_t *w = arg;
    af_serial_request(w->serial, &core, &platform, w->result);
    if (w->result->command && !w->result->result.error) {
        after_command(w->result->command, &w->result->result);
    }
    xSemaphoreGive(w->done);
}

void server_serial(af_serial_t *serial, af_serial_result_t *result) {
    static StaticSemaphore_t sem;
    static SemaphoreHandle_t done;
    if (!done) {
        done = xSemaphoreCreateBinaryStatic(&sem);
    }
    serial_work_t w = {.serial = serial, .result = result, .done = done};
    if (httpd_queue_work(server, serial_line, &w) != ESP_OK) {
        memset(result, 0, sizeof(*result));
        serial->len = 0;
        return;
    }
    xSemaphoreTake(done, portMAX_DELAY);
}

// ---------------------------------------------------------------------------
// The target's jobs
// ---------------------------------------------------------------------------

static void job_finished(target_job_t *job) {
    session_t *s = NULL;
    for (int i = 0; i < AF_MAX_SESSIONS; i++) {
        if (sessions[i].used && sessions[i].job == job) {
            s = &sessions[i];
        }
    }
    if (s) {
        s->job = NULL;
    }
    if (s && !s->closing) {
        if (job->job.error) {
            size_t n = af_error_payload(job->msg + AF_HEADER_LEN,
                                        job->job.error, NULL);
            send_reply(s, job->msg, AF_MSG_ERROR, n);
        } else {
            send_reply(s, job->msg, job->job.type, job->job.reply_len);
        }
        check_claim();
    }
    target_job_free(job);
}

// A TARGET change is pushed before the responses of jobs that finished after
// it, as TARGET precedes a RESET's or IDENTIFY's response.
static void push_pending_target(void);

static void finish_jobs(void) {
    push_pending_target();
    taskENTER_CRITICAL(&done_lock);
    target_job_t *job = done_head;
    done_head = done_tail = NULL;
    taskEXIT_CRITICAL(&done_lock);
    while (job) {
        target_job_t *next = job->next;
        job_finished(job);
        job = next;
    }
}

static void finish_work(void *arg) {
    (void)arg;
    atomic_store(&finish_queued, false);
    finish_jobs();
}

// Queues work unless it is queued already. queued is cleared when the work
// runs, or here when the queue is full.
static void queue_once(atomic_bool *queued, httpd_work_fn_t work) {
    if (!atomic_exchange(queued, true) &&
        httpd_queue_work(server, work, NULL) != ESP_OK) {
        atomic_store(queued, false);
    }
}

static void job_done(target_job_t *job) {
    if (job->ext) {
        ext_rt_target_done(job->ext, job->job.error, job->job.reply,
                           job->job.reply_len);
        return;
    }
    job->next = NULL;
    taskENTER_CRITICAL(&done_lock);
    if (done_tail) {
        done_tail->next = job;
    } else {
        done_head = job;
    }
    done_tail = job;
    taskEXIT_CRITICAL(&done_lock);
    queue_once(&finish_queued, finish_work);
}

static void push_pending_target(void) {
    if (!atomic_exchange(&push_pending, false)) {
        return;
    }
    for (int i = 0; i < AF_MAX_SESSIONS; i++) {
        session_t *s = &sessions[i];
        if (s->used && !s->closing && s->conn->ready) {
            send_target(s, false);
        }
    }
}

static void push_target(void *arg) {
    (void)arg;
    atomic_store(&push_queued, false);
    push_pending_target();
}

static void target_changed(void) {
    atomic_store(&push_pending, true);
    queue_once(&push_queued, push_target);
    ext_rt_target_changed();
}

// ---------------------------------------------------------------------------
// Extensions' modules
// ---------------------------------------------------------------------------

// A response to EXT_CMD or an EXT_NOTIFY from the extension task.
typedef struct ext_out {
    struct ext_out *next;
    bool notify;
    // The session, or for EXT_NOTIFY the client or AFX_ALL_CLIENTS.
    int32_t to;
    af_err_t error;
    uint8_t *msg;
    size_t len;
} ext_out_t;
_Static_assert(sizeof(ext_out_t) <= EXT_HOST_QUEUE_COST,
               "ext_room() checks allow for an output's entry");

// ext_lock covers the outputs waiting for the server's task, and each
// session's number, open_ids[i] for sessions[i], and the last number issued.
static portMUX_TYPE ext_lock = portMUX_INITIALIZER_UNLOCKED;
static ext_out_t *ext_head;
static ext_out_t *ext_tail;
static uint32_t open_ids[AF_MAX_SESSIONS];
static uint32_t last_id;

static void ext_session(const session_t *s, bool open) {
    taskENTER_CRITICAL(&ext_lock);
    open_ids[af_index(&core, s->conn)] = open ? s->id : 0;
    if (open) {
        last_id = s->id;
    }
    taskEXIT_CRITICAL(&ext_lock);
}

static void ext_output(const ext_out_t *o) {
    if (o->notify) {
        for (int i = 0; i < AF_MAX_SESSIONS; i++) {
            session_t *s = &sessions[i];
            if (s->used && !s->closing && s->conn->ready &&
                (o->to == 0 || (uint32_t)o->to == s->id)) {
                size_t n = af_push(s->conn, o->msg, AF_MSG_EXT_NOTIFY, o->len);
                send_frame(s, HTTPD_WS_TYPE_BINARY, o->msg, n);
            }
        }
        return;
    }
    for (int i = 0; i < AF_MAX_SESSIONS; i++) {
        session_t *s = &sessions[i];
        if (s->used && !s->closing && s->id == (uint32_t)o->to) {
            if (o->error) {
                send_error(s, o->error);
            } else {
                send_reply(s, o->msg, AF_MSG_EXT_CMD, o->len);
            }
        }
    }
}

static void finish_ext(void) {
    taskENTER_CRITICAL(&ext_lock);
    ext_out_t *o = ext_head;
    ext_head = ext_tail = NULL;
    taskEXIT_CRITICAL(&ext_lock);
    while (o) {
        ext_out_t *next = o->next;
        ext_output(o);
        free(o->msg);
        free(o);
        o = next;
    }
}

static void ext_work(void *arg) {
    (void)arg;
    atomic_store(&ext_queued, false);
    finish_ext();
}

static void ext_queue(bool notify, int32_t to, af_err_t error, uint8_t *msg,
                      size_t len) {
    ext_out_t *o = malloc(sizeof(*o));
    if (!o) {
        free(msg);
        return;
    }
    *o = (ext_out_t){.notify = notify, .to = to, .error = error,
                     .msg = msg, .len = len};
    taskENTER_CRITICAL(&ext_lock);
    if (ext_tail) {
        ext_tail->next = o;
    } else {
        ext_head = o;
    }
    ext_tail = o;
    taskEXIT_CRITICAL(&ext_lock);
    queue_once(&ext_queued, ext_work);
}

static void ext_reply(uint32_t session, af_err_t error, uint8_t *msg,
                      size_t len) {
    ext_queue(false, (int32_t)session, error, msg, len);
}

static void ext_notify(int32_t client, uint8_t *msg, size_t len) {
    ext_queue(true, client, 0, msg, len);
}

static ext_client_t ext_client(int32_t client) {
    ext_client_t c = EXT_CLIENT_INVALID;
    taskENTER_CRITICAL(&ext_lock);
    if (client > 0 && (uint32_t)client <= last_id) {
        c = EXT_CLIENT_CLOSED;
        for (int i = 0; i < AF_MAX_SESSIONS; i++) {
            if (open_ids[i] == (uint32_t)client) {
                c = EXT_CLIENT_OPEN;
            }
        }
    }
    taskEXIT_CRITICAL(&ext_lock);
    return c;
}

typedef struct get_work {
    const uint8_t *req;
    size_t len;
    uint8_t *reply;
    af_command_result_t *result;
    SemaphoreHandle_t done;
} get_work_t;

static void airfrog_cmd_work(void *arg) {
    get_work_t *w = arg;
    // An extension module runs only get commands and SET_RGB here.
    static const af_caller_t module = {NULL, AF_INTERFACE_STATION, NULL};
    af_command(&core, &module, &platform, w->req, w->len, w->reply, w->result);
    xSemaphoreGive(w->done);
}

// The extension task waits for the server's task, which never waits for it.
static bool ext_airfrog_cmd(const uint8_t *req, size_t len, uint8_t *reply,
                            af_command_result_t *result) {
    static StaticSemaphore_t sem;
    static SemaphoreHandle_t done;
    if (!done) {
        done = xSemaphoreCreateBinaryStatic(&sem);
    }
    get_work_t w = {req, len, reply, result, done};
    if (httpd_queue_work(server, airfrog_cmd_work, &w) != ESP_OK) {
        return false;
    }
    xSemaphoreTake(done, portMAX_DELAY);
    return true;
}

_Static_assert(sizeof(target_job_t) <= EXT_HOST_JOB_COST,
               "ext_room() checks allow for a job's header");

static void *ext_target_submit(uint16_t type, const uint8_t *req, size_t len,
                               uint32_t claim, void *op) {
    target_job_t *job = target_job_new(type, req, len);
    if (!job) {
        return NULL;
    }
    job->ext = op;
    job->claim = claim;
    if (!target_submit(job)) {
        target_job_free(job);
        return NULL;
    }
    return job;
}

static void ext_target_cancel(void *job) {
    atomic_store(&((target_job_t *)job)->gone, true);
}

static void ext_target_free(void *job) {
    target_job_free(job);
}

static af_err_t ext_claim(uint32_t module, const char *name) {
    return af_claim_module(&core, module, name, now_ms());
}

static uint32_t ext_claimed(uint32_t module) {
    return af_claim_module_number(&core, module);
}

static void claim_work(void *arg) {
    (void)arg;
    atomic_store(&claim_queued, false);
    check_claim();
}

// The extension task releases the lines itself, before its module's next
// request. The server's task then starts a graceful restart waiting for the
// claim.
static bool ext_release(uint32_t module) {
    uint32_t number = af_claim_module_release(&core, module);
    if (number) {
        target_claim_ended(number);
        queue_once(&claim_queued, claim_work);
    }
    return number != 0;
}

static const ext_host_t ext_host = {
    .reply = ext_reply,
    .notify = ext_notify,
    .client = ext_client,
    .airfrog_cmd = ext_airfrog_cmd,
    .status_led_set = leds_status_set_override,
    .target_submit = ext_target_submit,
    .target_cancel = ext_target_cancel,
    .target_free = ext_target_free,
    .target_report = target_report,
    .claim = ext_claim,
    .claimed = ext_claimed,
    .release = ext_release,
};

static void ext_cmd(session_t *s, const af_request_t *r) {
    af_err_t err = af_ext_cmd(&store, r->payload);
    if (err == AF_ERR_NOT_RUNNING) {
        err = ext_rt_command(s->id, r->payload, r->len);
    }
    if (err) {
        send_error(s, err);
    }
}

// Returns true when the job has msg, which contains the request, and frees it.
static bool target_request(session_t *s, const af_request_t *r, uint8_t *msg) {
    target_job_t *job = target_job_new(r->type, r->payload, r->len);
    if (!job) {
        send_error(s, AF_ERR_INTERNAL_ERROR);
        return false;
    }
    job->request = msg;
    job->session = s->id;
    job->claim = r->claim;
    s->job = job;
    if (!target_submit(job)) {
        s->job = NULL;
        target_job_free(job);
        send_error(s, AF_ERR_INTERNAL_ERROR);
    }
    return true;
}

// ---------------------------------------------------------------------------
// The WebSocket
// ---------------------------------------------------------------------------

// Frees msg, or passes it to the target's job, which frees it.
static void message(session_t *s, uint8_t *msg, size_t len) {
    af_request_t r;
    bool kept = false;
    af_interface_t interface = session_interface(s);
    af_receive(&core, s->conn, interface, msg, len, now_ms(), &r);
    switch (r.action) {
    case AF_ACT_CLOSE:
        close_session_reason(s, r.close_code, r.close_reason);
        break;
    case AF_ACT_REPLY: {
        uint8_t out[AF_HEADER_LEN + AF_REPLY_MAX];
        memcpy(out + AF_HEADER_LEN, r.reply, r.reply_len);
        send_reply(s, out, r.reply_type, r.reply_len);
        if (r.type == AF_MSG_LOGIN) {
            send_target(s, false);
        }
        break;
    }
    case AF_ACT_TARGET:
        send_target(s, true);
        break;
    case AF_ACT_COMMAND:
        command(s, &r, interface);
        break;
    case AF_ACT_TARGET_REQUEST:
        kept = target_request(s, &r, msg);
        break;
    case AF_ACT_EXT_CMD:
        ext_cmd(s, &r);
        break;
    }
    if (!kept) {
        free(msg);
    }
    check_claim();
}

static void session_free(void *ctx) {
    session_t *s = ctx;
    af_command_closed(&core, s->conn, &platform);
    af_ext_abort(&store, s->conn);
    ext_session(s, false);
    ext_rt_disconnected();
    af_closed(&core, s->conn);
    if (s->job) {
        // The target's task stops the request.
        atomic_store(&s->job->gone, true);
    }
    memset(s, 0, sizeof(*s));
    check_claim();
}

static esp_err_t ws_pre_handshake(httpd_req_t *req) {
    httpd_resp_set_hdr(req, "Connection", "close");
    if (!guard(req)) {
        return ESP_FAIL;
    }
    if (!origin_ok(req)) {
        return respond(req, "403 Forbidden");
    }
    if (!subprotocol_offered(req)) {
        return respond(req, "400 Bad Request");
    }
    return ESP_OK;
}

// With every session open or memory low, the connection is closed with 4004 and
// no session is replaced. The client hasn't sent anything since the upgrade, so
// the socket closes without a TCP reset.
static void refuse(int fd) {
    uint8_t payload[2] = {AF_CLOSE_TOO_MANY_CONNECTIONS >> 8,
                          AF_CLOSE_TOO_MANY_CONNECTIONS & 0xFF};
    httpd_ws_frame_t f = {
        .final = true,
        .type = HTTPD_WS_TYPE_CLOSE,
        .payload = payload,
        .len = sizeof(payload),
    };
    httpd_ws_send_frame_async(server, fd, &f);
    shutdown(fd, SHUT_RDWR);
}

#if CONFIG_AIRFROG_QEMU_ETHERNET
// test/qemu_ws.py: the next session counts as over the access point.
static bool qemu_next_ap;
#endif

static esp_err_t ws_post_handshake(httpd_req_t *req) {
    int fd = httpd_req_to_sockfd(req);
    static uint8_t msg[AF_HEADER_LEN + HELLO_LEN];
    // The session, before af_open() provides its slot.
    session_t opening = {.fd = fd};
    session_local(&opening);
#if CONFIG_AIRFROG_QEMU_ETHERNET
    opening.qemu_ap = qemu_next_ap;
    qemu_next_ap = false;
#endif
    size_t n;
    int64_t now = now_ms();
    if (low_memory()) {
        refuse(fd);
        return ESP_OK;
    }
    af_conn_t *conn =
        af_open(&core, session_interface(&opening), now, msg, &n);
    if (!conn) {
        refuse(fd);
        return ESP_OK;
    }
    session_t *s = &sessions[af_index(&core, conn)];
    *s = opening;
    s->used = true;
    s->conn = conn;
    s->id = next_id++;
    ext_session(s, true);
    s->last_rx_ms = now;
    s->last_ping_ms = now;
    req->sess_ctx = s;
    req->free_ctx = session_free;
    send_frame(s, HTTPD_WS_TYPE_BINARY, msg, n);
    if (s->conn->ready) {
        send_target(s, false);
    }
    close_if_changing(s);
    return ESP_OK;
}

// Airfrog handles control frames itself. ESP-IDF answers every close frame
// with another, so a client answering Airfrog's close frame would receive a
// second one, and a browser then reports the close as 1006.
static esp_err_t control_frame(session_t *s, httpd_req_t *req,
                               httpd_ws_frame_t frame) {
    httpd_ws_frame_t *f = &frame;
    // RFC 6455 section 5.5.
    uint8_t payload[125];
    f->payload = payload;
    if (f->len > sizeof(payload) ||
        (f->len && httpd_ws_recv_frame(req, f, sizeof(payload)) != ESP_OK)) {
        // ESP-IDF closes a session that sent a close frame.
        if (f->type == HTTPD_WS_TYPE_CLOSE) {
            mark_closing(s);
            return ESP_OK;
        }
        return ESP_FAIL;
    }
    if (f->type == HTTPD_WS_TYPE_PING && !s->closing) {
        send_frame(s, HTTPD_WS_TYPE_PONG, payload, f->len);
    } else if (f->type == HTTPD_WS_TYPE_CLOSE) {
        // A client starting the close receives its own code back. A client
        // answering Airfrog's close frame receives nothing more.
        if (!s->closing) {
            send_frame(s, HTTPD_WS_TYPE_CLOSE, payload, f->len >= 2 ? 2 : 0);
            mark_closing(s);
        }
    }
    return ESP_OK;
}

static esp_err_t ws_frame(httpd_req_t *req) {
    httpd_ws_frame_t f = {0};
    // NULL on a connection refuse() has ended, whose context can be web.c's,
    // from an earlier page request.
    session_t *s = req->free_ctx == session_free ? req->sess_ctx : NULL;
    if (!s) {
        return ESP_OK;
    }
    // After a receive error the next frame's start is unknown, so ESP_FAIL
    // makes ESP-IDF close the socket. ESP-IDF closes it itself after a close
    // frame.
    if (httpd_ws_recv_frame(req, &f, 0) != ESP_OK) {
        if (f.type == HTTPD_WS_TYPE_CLOSE) {
            mark_closing(s);
            return ESP_OK;
        }
        return ESP_FAIL;
    }
    s->last_rx_ms = now_ms();
    if (f.type == HTTPD_WS_TYPE_PING || f.type == HTTPD_WS_TYPE_PONG ||
        f.type == HTTPD_WS_TYPE_CLOSE) {
        return control_frame(s, req, f);
    }
    // Unread payload bytes would be read as the next frame, and turn a close
    // into a TCP reset that loses the close frame. So the payload is read
    // first, also while the session closes. A payload over AF_MAX_REQUEST, or
    // one there isn't memory for, is read in parts and discarded.
    uint8_t *buf = NULL;
    if (f.len <= AF_MAX_REQUEST) {
        buf = malloc(f.len ? f.len : 1);
    }
    if (!buf) {
        close_session(s, f.len > AF_MAX_REQUEST ? AF_CLOSE_PROTOCOL_ERROR
                                                : AF_CLOSE_INTERNAL_ERROR);
        uint8_t part[256];
        f.payload = part;
        for (size_t n = f.len; n > 0;) {
            size_t len = n < sizeof(part) ? n : sizeof(part);
            if (httpd_ws_recv_frame_part(req, &f, len) != ESP_OK) {
                return ESP_FAIL;
            }
            n -= len;
        }
        return ESP_OK;
    }
    f.payload = buf;
    esp_err_t err = f.len ? httpd_ws_recv_frame(req, &f, f.len) : ESP_OK;
    if (err == ESP_OK && !s->closing) {
        if (f.type != HTTPD_WS_TYPE_BINARY || !f.final) {
            close_session(s, AF_CLOSE_PROTOCOL_ERROR);
        } else {
            message(s, buf, f.len);
            buf = NULL;
        }
    }
    free(buf);
    return err;
}

// Once the recovery button's 5 minutes have ended, ends a firmware update
// started during them AF_INSTALL_MS after its last request. Releases AP mode
// once no install started during them is left.
static void check_button(int64_t now) {
    if (!button_until_ms || now < button_until_ms) {
        return;
    }
    if (af_ota_expire(&core, &platform)) {
        ESP_LOGW(TAG, "Firmware update timed out");
    }
    if ((core.ota.owner && core.ota.button) ||
        (store.install.owner && store.install.button)) {
        return;
    }
    button_until_ms = 0;
    wifi_ap_hold(false);
    ESP_LOGI(TAG, "Recovery button's access point rights ended");
}

static void button_pressed(int64_t ms) {
    button_until_ms = now_ms() + ms;
    leds_button(button_until_ms);
    wifi_ap_hold(true);
    ESP_LOGW(TAG, "Recovery button: access point rights for %lld s",
             (long long)(ms / 1000));
}

static void button_work(void *arg) {
    (void)arg;
    button_pressed(BUTTON_AP_MS);
}

void server_button(void) {
    httpd_queue_work(server, button_work, NULL);
}

// Called by the WiFi task.
static void ap_changed(bool up, bool network_stored) {
    atomic_store(&first_setup, up && !network_stored && !core.password.set);
}

// Ends a lapsed claim and a timed-out extension install, pings every session,
// closes those that have stopped answering or haven't logged in in time, and
// finishes closing those that haven't answered a close frame. Marking every
// session as used makes ESP-IDF close an idle HTTP connection before a
// session when it needs a socket. Closes HTTP connections the client hasn't.
static void ping(void *arg) {
    (void)arg;
    atomic_store(&ping_queued, false);
    finish_jobs();
    finish_ext();
    web_close_idle();
    int64_t now = now_ms();
    check_claim();
    if (af_ext_expire(&store)) {
        ESP_LOGW(TAG, "Extension install timed out");
    }
    check_button(now);
    unsigned stalled, closed;
    low_memory_ended(&stalled, &closed);
    if (stalled) {
        ESP_LOGW(TAG, "Memory very low. Ended %u stalled connections",
                 stalled);
    }
    if (closed) {
        ESP_LOGW(TAG, "Memory low. Freed %u closed connections", closed);
    }
    for (int i = 0; i < AF_MAX_SESSIONS; i++) {
        session_t *s = &sessions[i];
        if (!s->used) {
            continue;
        }
        httpd_sess_update_lru_counter(server, s->fd);
        if (s->closing) {
            // ESP-IDF closes a session whose socket has ended. One whose
            // close frame or socket end it has read is closing already.
            if (now - s->closing_since_ms >= CLOSE_WAIT_MS &&
                !s->delivering &&
                httpd_ws_get_fd_info(server, s->fd) ==
                    HTTPD_WS_CLIENT_WEBSOCKET) {
                shutdown(s->fd, SHUT_RDWR);
            }
        } else if (now - s->last_rx_ms >= PING_TIMEOUT_MS) {
            close_session(s, AF_CLOSE_GOING_AWAY);
        } else if (af_login_overdue(s->conn, now)) {
            close_session(s, AF_CLOSE_LOGIN_TIMEOUT);
        } else if (now - s->last_ping_ms >= PING_MS) {
            s->last_ping_ms = now;
            send_frame(s, HTTPD_WS_TYPE_PING, NULL, 0);
        }
    }
}

static void ping_timer(void *arg) {
    (void)arg;
    queue_once(&ping_queued, ping);
}

// ---------------------------------------------------------------------------
// Airfrog's home page
// ---------------------------------------------------------------------------

#if CONFIG_AIRFROG_QEMU_ETHERNET
// test/qemu_home_page.py: the next page request counts as over the access
// point.
static bool qemu_next_page_ap;
#endif

// The home page's ACCESS_POINT, false as built. Over the access point it is
// served as true.
#define PAGE_AP_MARK "/*ACCESS_POINT*/false"

static esp_err_t page_get(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html");
    // The page differs between the access point and the station.
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    // Only these sites can frame the home page, as airfrog.org/web does.
    httpd_resp_set_hdr(req, "Content-Security-Policy", "frame-ancestors " AF_FRAME_ANCESTORS);
    session_t client = {.fd = httpd_req_to_sockfd(req)};
    session_local(&client);
#if CONFIG_AIRFROG_QEMU_ETHERNET
    client.qemu_ap = qemu_next_page_ap;
    qemu_next_page_ap = false;
#endif
    const char *mark = memmem(page_start, page_end - page_start, PAGE_AP_MARK,
                              strlen(PAGE_AP_MARK));
    if (!over_ap(&client) || !mark) {
        return httpd_resp_send(req, page_start, page_end - page_start);
    }
    const char *rest = mark + strlen(PAGE_AP_MARK);
    esp_err_t err = httpd_resp_send_chunk(req, page_start, mark - page_start);
    if (err == ESP_OK) {
        err = httpd_resp_send_chunk(req, "true", 4);
    }
    if (err == ESP_OK) {
        err = httpd_resp_send_chunk(req, rest, page_end - rest);
    }
    return err == ESP_OK ? httpd_resp_send_chunk(req, NULL, 0) : err;
}

// Airfrog's internal JS setup module, from ci/vendor-setup.sh. Airfrog's
// setup and Airfrog's full user interface import it.
static esp_err_t setup_get(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/javascript");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_send(req, setup_start, setup_end - setup_start);
}

#if CONFIG_AIRFROG_QEMU_ETHERNET
// test/qemu_ws.py: keeps the server's task, above the extension task on its
// core, running for ms milliseconds.
static esp_err_t busy_get(httpd_req_t *req) {
    char query[16] = "";
    char ms[8] = "0";
    httpd_req_get_url_query_str(req, query, sizeof(query));
    httpd_query_key_value(query, "ms", ms, sizeof(ms));
    int64_t end = esp_timer_get_time() + (int64_t)atoi(ms) * 1000;
    while (esp_timer_get_time() < end) {
    }
    return httpd_resp_send(req, NULL, 0);
}
#endif

#if CONFIG_AIRFROG_QEMU_ETHERNET
// test/qemu_ws.py: /qemu-heap?below=N allocates memory until no free block has
// N bytes, leaving up to HEAP_HOLES blocks just under N for the network. N 0
// frees it. The response is the size of the largest free block WiFi can use.
#define HEAP_HOLES 6

// Each block starts with the address of the one allocated before it.
static void *heap_held;

static void heap_hold(void **block) {
    if (block) {
        *block = heap_held;
        heap_held = block;
    }
}

static void heap_fill(size_t below) {
    size_t largest;
    while ((largest = heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT)) >=
           below) {
        // Leaves a block just under below.
        void **block = malloc(largest - below + 256);
        if (!block) {
            break;
        }
        heap_hold(block);
    }
}

static esp_err_t qemu_heap_get(httpd_req_t *req) {
    char query[16] = "";
    char value[8] = "";
    httpd_req_get_url_query_str(req, query, sizeof(query));
    httpd_query_key_value(query, "below", value, sizeof(value));
    size_t below = (size_t)atoi(value);
    while (heap_held) {
        void *next = *(void **)heap_held;
        free(heap_held);
        heap_held = next;
    }
    if (below) {
        void *holes[HEAP_HOLES];
        for (int i = 0; i < HEAP_HOLES; i++) {
            holes[i] = malloc(below - 256);
            // Keeps the holes apart, as freed blocks next to each other make
            // one block.
            heap_hold(malloc(below - 256));
        }
        heap_fill(below);
        for (int i = 0; i < HEAP_HOLES; i++) {
            free(holes[i]);
        }
        // Any holes that did make one block.
        heap_fill(below);
    }
    char out[12];
    int n = snprintf(out, sizeof(out), "%u",
                     (unsigned)heap_caps_get_largest_free_block(
                         MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
    return httpd_resp_send(req, out, n);
}

// test/qemu_ws.py: /qemu-free?bytes=N has low_memory.c act on N bytes of free
// RAM, or with N 0 on the real figure.
static esp_err_t qemu_free_get(httpd_req_t *req) {
    char query[16] = "";
    char value[8] = "";
    httpd_req_get_url_query_str(req, query, sizeof(query));
    httpd_query_key_value(query, "bytes", value, sizeof(value));
    low_memory_pretend((size_t)atoi(value));
    return httpd_resp_send(req, NULL, 0);
}

// test/qemu_ws.py: /qemu-download?bytes=N sends N bytes, as a response under way
// when memory runs very low.
static esp_err_t qemu_download_get(httpd_req_t *req) {
    char query[24] = "";
    char value[12] = "";
    httpd_req_get_url_query_str(req, query, sizeof(query));
    httpd_query_key_value(query, "bytes", value, sizeof(value));
    esp_err_t err = ESP_OK;
    for (size_t left = strtoul(value, NULL, 10); left && err == ESP_OK;) {
        size_t n = page_end - page_start;
        n = n < left ? n : left;
        err = httpd_resp_send_chunk(req, page_start, n);
        left -= n;
    }
    return err == ESP_OK ? httpd_resp_send_chunk(req, NULL, 0) : err;
}

// test/qemu_ws.py: /qemu-drop?port=N,N...&mode=M drops what the clients at
// those ports send (qemu_drop_t). Port 0 ends every drop.
static esp_err_t qemu_drop_get(httpd_req_t *req) {
    char query[128] = "";
    char ports[112] = "";
    char mode[4] = "";
    httpd_req_get_url_query_str(req, query, sizeof(query));
    httpd_query_key_value(query, "port", ports, sizeof(ports));
    httpd_query_key_value(query, "mode", mode, sizeof(mode));
    for (char *port = ports; port;) {
        char *next = strchr(port, ',');
        qemu_eth_drop((uint16_t)atoi(port), (qemu_drop_t)atoi(mode));
        port = next ? next + 1 : NULL;
    }
    return httpd_resp_send(req, NULL, 0);
}

// test/qemu_ws.py's test routes. /qemu-ap and /qemu-button stand in for the
// access point and the recovery button, which QEMU doesn't have:
// - /qemu-ap?session=1: the next WebSocket session counts as over the access
//   point.
// - /qemu-ap?page=1: the next home page request counts as over the access
//   point.
// - /qemu-ap?mode=1 or 0: AP mode starts or ends.
// - /qemu-button?ms=N: the recovery button is pressed, with N ms of rights.
// - /qemu-leds: what the status LED displays and the colours last sent to the
//   RGB LED's driver, as "PATTERN LIT COUNT RRGGBB...", for example
//   "locate 1 2 ff000000ff00". PATTERN is one of qemu_patterns.
static esp_err_t qemu_ap_get(httpd_req_t *req) {
    char query[32] = "";
    char value[8] = "";
    httpd_req_get_url_query_str(req, query, sizeof(query));
    if (httpd_query_key_value(query, "session", value, sizeof(value)) ==
        ESP_OK) {
        qemu_next_ap = atoi(value) != 0;
    }
    if (httpd_query_key_value(query, "page", value, sizeof(value)) == ESP_OK) {
        qemu_next_page_ap = atoi(value) != 0;
    }
    if (httpd_query_key_value(query, "mode", value, sizeof(value)) == ESP_OK) {
        ap_changed(atoi(value) != 0, wifi_network_saved());
        leds_qemu_ap(atoi(value) != 0);
    }
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t qemu_button_get(httpd_req_t *req) {
    char query[32] = "";
    char ms[12] = "";
    httpd_req_get_url_query_str(req, query, sizeof(query));
    httpd_query_key_value(query, "ms", ms, sizeof(ms));
    button_pressed(ms[0] ? atoll(ms) : BUTTON_AP_MS);
    return httpd_resp_send(req, NULL, 0);
}

static const char *const qemu_patterns[] = {
    [AF_STATUS_PATTERN_OFF] = "off",
    [AF_STATUS_PATTERN_ON] = "on",
    [AF_STATUS_PATTERN_JOINING] = "joining",
    [AF_STATUS_PATTERN_AP] = "ap",
    [AF_STATUS_PATTERN_BUTTON_AP] = "button-ap",
    [AF_STATUS_PATTERN_LOCATE] = "locate",
    [AF_STATUS_PATTERN_UPDATE] = "update",
};

static esp_err_t qemu_leds_get(httpd_req_t *req) {
    static uint8_t colours[AF_RGB_MAX][AF_RGB_COLOUR_LEN];
    static char out[32 + 2 * sizeof(colours)];
    af_status_pattern_t pattern;
    bool lit;
    leds_qemu_status(&pattern, &lit);
    uint16_t count = leds_qemu_sent(colours[0]);
    int n = snprintf(out, sizeof(out), "%s %d %u ", qemu_patterns[pattern],
                     lit, (unsigned)count);
    for (unsigned i = 0; i < count * AF_RGB_COLOUR_LEN; i++) {
        n += snprintf(out + n, sizeof(out) - (size_t)n, "%02x",
                      colours[0][i]);
    }
    return httpd_resp_send(req, out, n);
}
#endif

static const web_route_t routes[] = {
    {"/", HTTP_GET, page_get},
    {"/setup.js", HTTP_GET, setup_get},
#if CONFIG_AIRFROG_QEMU_ETHERNET
    {"/qemu-busy", HTTP_GET, busy_get},
    {"/qemu-ap", HTTP_GET, qemu_ap_get},
    {"/qemu-button", HTTP_GET, qemu_button_get},
    {"/qemu-leds", HTTP_GET, qemu_leds_get},
    {"/qemu-heap", HTTP_GET, qemu_heap_get},
    {"/qemu-free", HTTP_GET, qemu_free_get},
    {"/qemu-drop", HTTP_GET, qemu_drop_get},
    {"/qemu-download", HTTP_GET, qemu_download_get},
#endif
};

static void random_bytes(void *buf, size_t len) {
    esp_fill_random(buf, len);
}

static void claim_enter(void) {
    taskENTER_CRITICAL(&claim_lock);
}

static void claim_exit(void) {
    taskEXIT_CRITICAL(&claim_lock);
}

const char *server_hostname(void) {
    return hostname;
}

esp_err_t server_start(bool recovery_boot) {
    core.keys = release_keys;
    core.key_count = AF_RELEASE_KEY_COUNT;
    core.manifest_url = AF_MANIFEST_URL;
    core.random = random_bytes;
    core.lock = claim_enter;
    core.unlock = claim_exit;
    settings_load_password(&core.password);
    settings_load_host_aliases(&host_aliases);
    settings_load_hostname(hostname);
    settings_load(&settings);
    settings_sync_recovery(&settings);
    wifi_set_ap_callback(ap_changed);
    wifi_set_power_save(settings.flags & AF_SETTINGS_FLAG_WIFI_POWER_SAVE);
    wifi_set_rescan(settings.wifi_rescan_s, settings.wifi_rescan_db);
    ESP_LOGI(TAG, "Password %s", core.password.set ? "set" : "not set");
    esp_err_t err = af_ext_storage_start(&store);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Extensions start failed (%s)", esp_err_to_name(err));
    }
    if (recovery_boot) {
        ext_rt_recovery_boot();
    }
    // Before the server's task, which calls it from then on, starts.
    ext_rt_sync(&store);

    // Before the server starts, as serial commands can run from then.
    const esp_timer_create_args_t delivery = {
        .callback = delivery_poll,
        .name = "ws_delivery",
    };
    ESP_ERROR_CHECK(esp_timer_create(&delivery, &delivery_timer));

    const web_config_t cfg = {
        .routes = routes,
        .route_count = sizeof(routes) / sizeof(routes[0]),
        .guard = page_guard,
        .extra_handlers = 1,
        .max_open_sockets = AF_MAX_SESSIONS + HTTP_SOCKETS,
    };
    err = web_start(&cfg, &server);
    if (err != ESP_OK) {
        return err;
    }
    low_memory_start(((httpd_config_t)HTTPD_DEFAULT_CONFIG()).server_port);
    const httpd_uri_t ws = {
        .uri = AF_WS_PATH,
        .method = HTTP_GET,
        .handler = ws_frame,
        .is_websocket = true,
        .handle_ws_control_frames = true,
        .supported_subprotocol = AF_SUBPROTOCOL,
        .ws_pre_handshake_cb = ws_pre_handshake,
        .ws_post_handshake_cb = ws_post_handshake,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &ws));

    const esp_timer_create_args_t timer = {
        .callback = ping_timer,
        .name = "ws_ping",
    };
    esp_timer_handle_t handle;
    ESP_ERROR_CHECK(esp_timer_create(&timer, &handle));
    ESP_ERROR_CHECK(esp_timer_start_periodic(handle, CLOSE_WAIT_MS * 1000));

    err = ext_rt_start(&ext_host);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Extension task start failed (%s)", esp_err_to_name(err));
    }

    return target_start(&settings, job_done, target_changed);
}
