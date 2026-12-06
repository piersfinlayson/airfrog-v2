// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// A task owns the WiFi mode. The event handler and the functions that change
// the network or hostname send it events so that mode changes don't run in
// the event loop.

#include "wifi.h"

#include "airfrog_lwip_hooks.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dns.h"
#include "esp_event.h"
#include "esp_system.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/dhcp.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/prot/ip4.h"
#include "mdns.h"
#include "nvs.h"

#define NVS_NAMESPACE "wifi"
#define AP_CHANNEL 1
#define AP_MAX_CLIENTS 4

// Joining scans every channel, which interrupts the access point, so attempts
// are further apart while it is up.
#define RETRY_MS 2000
#define RETRY_AP_UP_MS 30000


// How long the access point stays up after Airfrog joins its network, while
// a station is on the access point, so Airfrog's setup can display Airfrog's
// new address. wifi_ap_stop() stops it sooner.
#define AP_KEEP_MS 120000

#define EV_DISCONNECTED (1u << 1)
#define EV_GOT_IP (1u << 2)
#define EV_CREDENTIALS (1u << 3)
#define EV_SCAN (1u << 4)
#define EV_SCAN_DONE (1u << 5)
#define EV_AP_STOP (1u << 6)
#define EV_RESCAN (1u << 7)
// A new network was saved, as opposed to the hostname.
#define EV_NETWORK (1u << 8)
#define EV_AP_HOLD (1u << 9)
#define EV_AP_CONFIG (1u << 10)
// mDNS changed the hostname in use.
#define EV_HOSTNAME (1u << 11)

// How long wifi_lookup_hostname() waits for an answer.
#define LOOKUP_MS 1000

// The scan records read, of every network found.
#define SCAN_RECORDS 32
// How long a scan waits for an attempt to join to stop.
#define SCAN_START_TRIES 10
#define SCAN_START_RETRY_MS 200

static const char *TAG = "wifi";

static esp_netif_t *ap_netif;
static esp_netif_t *sta_netif;
static TaskHandle_t task;
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static wifi_status_t status = {.state = WIFI_STATE_OFF};
static uint32_t ap_after_ms;
static uint32_t got_ip;
static char hostname[WIFI_HOSTNAME_MAX + 1];
// The hostname mDNS advertises, empty until mDNS starts. Under lock.
static char in_use[WIFI_HOSTNAME_IN_USE_MAX + 1];
static bool power_save;
static wifi_scan_t scan;
static uint32_t rescan_s;
static uint16_t rescan_db;
static bool rescan_held;
// The reason in the last WIFI_EVENT_STA_DISCONNECTED.
static uint8_t disconnect_reason;
// The task's: why the last attempt to join failed, or WIFI_FAIL_NONE while
// the first attempt since a network was saved or Airfrog started runs.
static wifi_fail_reason_t failure;
// The task's: the station is leaving its network or stopping an attempt to
// join at the task's own request, so the next disconnect isn't a failure.
static bool leaving;
static bool ap_held;
static void (*ap_callback)(bool up, bool network_stored);
// The access point's and the station's lwIP interfaces, which
// wifi_ip4_input() reads.
static struct netif *volatile ap_lwip;
static struct netif *volatile sta_lwip;

void wifi_get_status(wifi_status_t *out) {
    taskENTER_CRITICAL(&lock);
    *out = status;
    taskEXIT_CRITICAL(&lock);
    esp_ip6_addr_t ip6;
    if (out->state == WIFI_STATE_CONNECTED && sta_netif &&
        esp_netif_get_ip6_linklocal(sta_netif, &ip6) == ESP_OK) {
        memcpy(out->ipv6, ip6.addr, sizeof(out->ipv6));
    }
    if (out->ap_up && ap_netif &&
        esp_netif_get_ip6_linklocal(ap_netif, &ip6) == ESP_OK) {
        memcpy(out->ap_ipv6, ip6.addr, sizeof(out->ap_ipv6));
    }
}

int8_t wifi_rssi(void) {
    wifi_ap_record_t ap;
    wifi_status_t st;
    wifi_get_status(&st);
    if (st.state != WIFI_STATE_CONNECTED ||
        esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
        return 0;
    }
    return ap.rssi;
}

uint16_t wifi_ap_stations(void) {
    wifi_sta_list_t list;
    wifi_status_t st;
    wifi_get_status(&st);
    if (!st.ap_up || esp_wifi_ap_get_sta_list(&list) != ESP_OK) {
        return 0;
    }
    return (uint16_t)list.num;
}

static void set_state(wifi_state_t state, const char *ssid, uint32_t ip) {
    esp_ip4_addr_t addr = {.addr = ip};
    esp_netif_ip_info_t info = {0};
    esp_netif_dns_info_t dns = {0};
    if (ip) {
        esp_netif_get_ip_info(sta_netif, &info);
        esp_netif_get_dns_info(sta_netif, ESP_NETIF_DNS_MAIN, &dns);
    }
    taskENTER_CRITICAL(&lock);
    if (!status.ipv4.fixed) {
        status.ipv4.addr = ip;
        status.ipv4.netmask = info.netmask.addr;
        status.ipv4.gateway = info.gw.addr;
        status.ipv4.dns = ip ? dns.ip.u_addr.ip4.addr : 0;
    }
    status.state = state;
    status.reason = state == WIFI_STATE_FAILED ? failure : WIFI_FAIL_NONE;
    if (ssid) {
        strlcpy(status.ssid, ssid, sizeof(status.ssid));
    }
    status.ip_addr = ip;
    if (ip) {
        esp_ip4addr_ntoa(&addr, status.ip, sizeof(status.ip));
    } else {
        status.ip[0] = '\0';
    }
    taskEXIT_CRITICAL(&lock);
}

static void set_ap(bool up, uint32_t ip) {
    esp_ip4_addr_t addr = {.addr = ip};
    taskENTER_CRITICAL(&lock);
    status.ap_up = up;
    status.ap_ip_addr = up ? ip : 0;
    if (up) {
        esp_ip4addr_ntoa(&addr, status.ap_ip, sizeof(status.ap_ip));
    } else {
        status.ap_ip[0] = '\0';
        memset(status.ap_ipv6, 0, sizeof(status.ap_ipv6));
    }
    taskEXIT_CRITICAL(&lock);
}

static void dhcp_use_hostname(void);
static void dhcp_renew_if_renamed(void);

static void send_event(uint32_t ev) {
    xTaskNotify(task, ev, eSetBits);
}

static void leave(void) {
    leaving = true;
    esp_wifi_disconnect();
}

static wifi_fail_reason_t fail_reason(uint8_t reason) {
    switch (reason) {
    case WIFI_REASON_NO_AP_FOUND:
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
        return WIFI_FAIL_NETWORK_NOT_FOUND;
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
        return WIFI_FAIL_WRONG_PASSWORD;
    default:
        return WIFI_FAIL_OTHER;
    }
}

static void load_ipv4(nvs_handle_t nvs, wifi_ipv4_t *ipv4) {
    uint8_t fixed = 0;
    memset(ipv4, 0, sizeof(*ipv4));
    if (nvs_get_u8(nvs, "ip4_fixed", &fixed) != ESP_OK || !fixed) {
        return;
    }
    ipv4->fixed = true;
    nvs_get_u32(nvs, "ip4_addr", &ipv4->addr);
    nvs_get_u32(nvs, "ip4_mask", &ipv4->netmask);
    nvs_get_u32(nvs, "ip4_gw", &ipv4->gateway);
    nvs_get_u32(nvs, "ip4_dns", &ipv4->dns);
}

static bool load_credentials(wifi_config_t *cfg, wifi_ipv4_t *ipv4) {
    memset(cfg, 0, sizeof(*cfg));
    memset(ipv4, 0, sizeof(*ipv4));
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) {
        return false;
    }
    char ssid[sizeof(cfg->sta.ssid) + 1];
    char pass[sizeof(cfg->sta.password) + 1];
    size_t ssid_len = sizeof(ssid);
    size_t pass_len = sizeof(pass);
    bool ok = nvs_get_str(nvs, "ssid", ssid, &ssid_len) == ESP_OK &&
              nvs_get_str(nvs, "pass", pass, &pass_len) == ESP_OK &&
              ssid[0] != '\0';
    load_ipv4(nvs, ipv4);
    nvs_close(nvs);
    if (ok) {
        // wifi_config_t's fields don't have to be null-terminated.
        memcpy(cfg->sta.ssid, ssid, strlen(ssid));
        memcpy(cfg->sta.password, pass, strlen(pass));
    }
    return ok;
}

static void set_saved(const char *ssid, bool password,
                      const wifi_ipv4_t *ipv4) {
    taskENTER_CRITICAL(&lock);
    strlcpy(status.ssid, ssid, sizeof(status.ssid));
    status.password = password;
    if (ipv4->fixed) {
        status.ipv4 = *ipv4;
    } else {
        memset(&status.ipv4, 0, sizeof(status.ipv4));
    }
    taskEXIT_CRITICAL(&lock);
}

// wifi_save_credentials() stored a network that wifi_join_saved() hasn't
// joined yet.
static bool join_pending;

esp_err_t wifi_save_credentials(const char *ssid, const char *password,
                                const wifi_ipv4_t *ipv4) {
    size_t ssid_len = strlen(ssid);
    size_t pass_len = password ? strlen(password) : 0;
    if (ssid_len == 0 || ssid_len > WIFI_SSID_MAX ||
        pass_len > WIFI_PASSWORD_MAX || (pass_len > 0 && pass_len < 8)) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    char kept[WIFI_PASSWORD_MAX + 1] = "";
    if (!password) {
        size_t kept_len = sizeof(kept);
        if (nvs_get_str(nvs, "pass", kept, &kept_len) != ESP_OK) {
            kept[0] = '\0';
        }
        password = kept;
    }
    err = nvs_set_str(nvs, "ssid", ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(nvs, "pass", password);
    }
    if (err == ESP_OK) {
        err = nvs_set_u8(nvs, "ip4_fixed", ipv4->fixed);
    }
    if (err == ESP_OK) {
        err = nvs_set_u32(nvs, "ip4_addr", ipv4->addr);
    }
    if (err == ESP_OK) {
        err = nvs_set_u32(nvs, "ip4_mask", ipv4->netmask);
    }
    if (err == ESP_OK) {
        err = nvs_set_u32(nvs, "ip4_gw", ipv4->gateway);
    }
    if (err == ESP_OK) {
        err = nvs_set_u32(nvs, "ip4_dns", ipv4->dns);
    }
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    if (err == ESP_OK) {
        set_saved(ssid, password[0] != '\0', ipv4);
    }
    // Without WiFi, in QEMU, the network is only saved. With it, a read after
    // this returns Airfrog joining the new network, not connected to the old
    // one, also while it is still on the old one.
    if (err == ESP_OK && task) {
        taskENTER_CRITICAL(&lock);
        join_pending = true;
        taskEXIT_CRITICAL(&lock);
        set_state(WIFI_STATE_CONNECTING, ssid, 0);
    }
    return err;
}

void wifi_join_saved(void) {
    taskENTER_CRITICAL(&lock);
    bool pending = join_pending;
    join_pending = false;
    taskEXIT_CRITICAL(&lock);
    if (pending) {
        send_event(EV_CREDENTIALS | EV_NETWORK);
    }
}

// The saved SSID, or airfrog-XXXX from the access point's MAC address.
static void load_ap_ssid(char *ssid) {
    nvs_handle_t nvs;
    size_t len = WIFI_SSID_MAX + 1;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
        esp_err_t err = nvs_get_str(nvs, "ap_ssid", ssid, &len);
        nvs_close(nvs);
        if (err == ESP_OK && ssid[0] != '\0') {
            return;
        }
    }
    wifi_default_name(ssid);
}

void wifi_default_name(char *name) {
    uint8_t mac[6];
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP));
    snprintf(name, WIFI_SSID_MAX + 1, "airfrog-%02x%02x", mac[4], mac[5]);
}

// The saved password, or WIFI_AP_PASSWORD.
static void load_ap_password(char *password) {
    nvs_handle_t nvs;
    size_t len = WIFI_PASSWORD_MAX + 1;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
        esp_err_t err = nvs_get_str(nvs, "ap_pass", password, &len);
        nvs_close(nvs);
        if (err == ESP_OK && password[0] != '\0') {
            return;
        }
    }
    strlcpy(password, WIFI_AP_PASSWORD, WIFI_PASSWORD_MAX + 1);
}

// The access point accepts WPA2 and WPA3.
static void ap_config(void) {
    wifi_config_t cfg = {
        .ap =
            {
                .channel = AP_CHANNEL,
                .max_connection = AP_MAX_CLIENTS,
                .authmode = WIFI_AUTH_WPA2_WPA3_PSK,
                .sae_pwe_h2e = WPA3_SAE_PWE_BOTH,
            },
    };
    char ssid[WIFI_SSID_MAX + 1];
    char password[WIFI_PASSWORD_MAX + 1];
    load_ap_ssid(ssid);
    load_ap_password(password);
    taskENTER_CRITICAL(&lock);
    strlcpy(status.ap_ssid, ssid, sizeof(status.ap_ssid));
    taskEXIT_CRITICAL(&lock);
    cfg.ap.ssid_len = strlen(ssid);
    memcpy(cfg.ap.ssid, ssid, cfg.ap.ssid_len);
    memcpy(cfg.ap.password, password, strlen(password));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &cfg));
}

// The station interface stays on with the access point so that a scan can
// run.
static void ap_up(bool network_stored) {
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ap_config();
    sta_lwip = esp_netif_get_netif_impl(sta_netif);
    ap_lwip = esp_netif_get_netif_impl(ap_netif);

    esp_netif_ip_info_t info;
    ESP_ERROR_CHECK(esp_netif_get_ip_info(ap_netif, &info));
    dns_start(info.ip.addr);
    esp_netif_create_ip6_linklocal(ap_netif);
    set_ap(true, info.ip.addr);
    wifi_status_t now;
    wifi_get_status(&now);
    ESP_LOGI(TAG, "AP mode on, %s at " IPSTR ". Free heap %u bytes",
             now.ap_ssid, IP2STR(&info.ip), (unsigned)esp_get_free_heap_size());
    if (ap_callback) {
        ap_callback(true, network_stored);
    }
}

static void ap_down(void) {
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    dns_stop();
    set_ap(false, 0);
    ESP_LOGI(TAG, "AP mode off. Free heap %u bytes",
             (unsigned)esp_get_free_heap_size());
    if (ap_callback) {
        ap_callback(false, false);
    }
}

static bool held(void) {
    taskENTER_CRITICAL(&lock);
    bool h = ap_held;
    taskEXIT_CRITICAL(&lock);
    return h;
}

int wifi_ip4_input(struct pbuf *p, struct netif *inp) {
    struct netif *ap = ap_lwip;
    struct netif *sta = sta_lwip;
    if (ap == NULL || sta == NULL || p->len < IP_HLEN) {
        return 0;
    }
    // Over the access point, the station's address. Over any other
    // interface, the access point's.
    const ip4_addr_t *other = netif_ip4_addr(inp == ap ? sta : ap);
    const struct ip_hdr *header = p->payload;
    ip4_addr_t dest;
    ip4_addr_copy(dest, header->dest);
    if (ip4_addr_isany(other) || !ip4_addr_eq(&dest, other)) {
        return 0;
    }
    pbuf_free(p);
    return 1;
}

// DHCP, or the stored address.
static void apply_ipv4(const wifi_ipv4_t *ipv4) {
    if (!ipv4->fixed) {
        esp_netif_dhcpc_start(sta_netif);
        return;
    }
    esp_netif_dhcpc_stop(sta_netif);
    esp_netif_ip_info_t info = {
        .ip = {.addr = ipv4->addr},
        .netmask = {.addr = ipv4->netmask},
        .gw = {.addr = ipv4->gateway},
    };
    esp_netif_set_ip_info(sta_netif, &info);
    esp_netif_dns_info_t dns = {0};
    dns.ip.type = ESP_IPADDR_TYPE_V4;
    dns.ip.u_addr.ip4.addr = ipv4->dns;
    esp_netif_set_dns_info(sta_netif, ESP_NETIF_DNS_MAIN, &dns);
}

// Joins the stored network. Returns whether one is stored.
static bool station_begin(bool ap) {
    wifi_config_t cfg;
    wifi_ipv4_t ipv4;
    bool stored = load_credentials(&cfg, &ipv4);
    taskENTER_CRITICAL(&lock);
    status.ipv4 = ipv4;
    status.password = stored && cfg.sta.password[0] != 0;
    taskEXIT_CRITICAL(&lock);
    if (!stored) {
        leave();
        set_state(WIFI_STATE_NOT_SET, "", 0);
        if (!ap) {
            ap_up(false);
        }
        return false;
    }
    // The default fast scan stops at the first access point with the network's
    // name. sort_method applies only to an all-channel scan.
    cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    char ssid[WIFI_SSID_MAX + 1] = {0};
    memcpy(ssid, cfg.sta.ssid, WIFI_SSID_MAX);
    leave();
    ESP_ERROR_CHECK(
        esp_wifi_set_mode(ap ? WIFI_MODE_APSTA : WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
    apply_ipv4(&ipv4);
    set_state(failure ? WIFI_STATE_FAILED : WIFI_STATE_CONNECTING, ssid, 0);
    ESP_LOGI(TAG, "Joining %s", ssid);
    esp_wifi_connect();
    return true;
}

static int64_t now_ms(void) {
    return esp_timer_get_time() / 1000;
}

// Assigns the station an IPv6 link-local address. Without an IPv6 address mDNS
// can't answer an IPv6 lookup of Airfrog's name, and macOS waits 5 s for the
// answer. lwIP would also accept a global address from a router advertisement,
// which makes Airfrog reachable from beyond the local network, so that is
// turned off.
static void ipv6_link_local(void) {
    netif_set_ip6_autoconfig_enabled(
        (struct netif *)esp_netif_get_netif_impl(sta_netif), 0);
    esp_netif_create_ip6_linklocal(sta_netif);
}

static void on_event(void *arg, esp_event_base_t base, int32_t id,
                     void *data) {
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        ipv6_link_local();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *left = data;
        taskENTER_CRITICAL(&lock);
        disconnect_reason = left->reason;
        taskEXIT_CRITICAL(&lock);
        send_event(EV_DISCONNECTED);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        send_event(EV_SCAN_DONE);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *got = data;
        got_ip = got->ip_info.ip.addr;
        send_event(EV_GOT_IP);
    }
}

static void set_scan_state(wifi_scan_state_t state) {
    taskENTER_CRITICAL(&lock);
    scan.state = state;
    taskEXIT_CRITICAL(&lock);
}

void wifi_ap_stop(void) {
    if (task) {
        send_event(EV_AP_STOP);
    }
}

void wifi_set_ap_callback(void (*on_ap)(bool up, bool network_stored)) {
    ap_callback = on_ap;
}

void wifi_ap_hold(bool hold) {
    taskENTER_CRITICAL(&lock);
    ap_held = hold;
    taskEXIT_CRITICAL(&lock);
    if (task) {
        send_event(EV_AP_HOLD);
    }
}

bool wifi_network_saved(void) {
    wifi_config_t cfg;
    wifi_ipv4_t ipv4;
    return load_credentials(&cfg, &ipv4);
}

esp_err_t wifi_save_ap(const char *ssid, const char *password) {
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(nvs, "ap_ssid", ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(nvs, "ap_pass", password);
    }
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    if (err == ESP_OK) {
        taskENTER_CRITICAL(&lock);
        strlcpy(status.ap_ssid, ssid, sizeof(status.ap_ssid));
        taskEXIT_CRITICAL(&lock);
    }
    return err;
}

void wifi_ap_apply(void) {
    if (task) {
        send_event(EV_AP_CONFIG);
    }
}

void wifi_scan_results(wifi_scan_t *out) {
    taskENTER_CRITICAL(&lock);
    *out = scan;
    taskEXIT_CRITICAL(&lock);
}

void wifi_scan(void) {
    taskENTER_CRITICAL(&lock);
    bool running = scan.state == WIFI_SCAN_RUNNING;
    if (!running) {
        scan.state = task ? WIFI_SCAN_RUNNING : WIFI_SCAN_FAILED;
    }
    taskEXIT_CRITICAL(&lock);
    if (!running && task) {
        send_event(EV_SCAN);
    }
}

// Stops an attempt to join, which fails a scan with ESP_ERR_WIFI_STATE,
// and starts the scan.
static bool scan_start(bool joined) {
    if (!joined) {
        leave();
    }
    wifi_scan_config_t cfg = {.scan_type = WIFI_SCAN_TYPE_ACTIVE};
    for (int i = 0; i < SCAN_START_TRIES; i++) {
        esp_err_t err = esp_wifi_scan_start(&cfg, false);
        if (err == ESP_OK) {
            return true;
        }
        if (err != ESP_ERR_WIFI_STATE) {
            ESP_LOGW(TAG, "WiFi scan start failed (%s)", esp_err_to_name(err));
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(SCAN_START_RETRY_MS));
    }
    ESP_LOGW(TAG, "WiFi scan start failed (station busy)");
    return false;
}

static wifi_security_t security(wifi_auth_mode_t mode) {
    switch (mode) {
    case WIFI_AUTH_OPEN:
        return WIFI_SECURITY_OPEN;
    case WIFI_AUTH_WPA_PSK:
    case WIFI_AUTH_WPA2_PSK:
    case WIFI_AUTH_WPA_WPA2_PSK:
    case WIFI_AUTH_WPA3_PSK:
    case WIFI_AUTH_WPA2_WPA3_PSK:
        return WIFI_SECURITY_PASSWORD;
    default:
        return WIFI_SECURITY_OTHER;
    }
}

// Stores networks with a name in scan, each once with its strongest signal,
// strongest first.
static void scan_store(const wifi_ap_record_t *records, uint16_t n) {
    wifi_scan_t found = {.state = WIFI_SCAN_DONE};
    for (uint16_t i = 0; i < n; i++) {
        const char *ssid = (const char *)records[i].ssid;
        if (ssid[0] == '\0') {
            continue;
        }
        unsigned at = 0;
        while (at < found.count && strcmp(found.networks[at].ssid, ssid) != 0) {
            at++;
        }
        if (at < found.count) {
            if (records[i].rssi <= found.networks[at].rssi) {
                continue;
            }
        } else if (found.count < WIFI_SCAN_MAX) {
            found.count++;
        } else {
            continue;
        }
        wifi_network_t *net = &found.networks[at];
        net->rssi = records[i].rssi;
        net->security = security(records[i].authmode);
        net->channel = records[i].primary;
        strlcpy(net->ssid, ssid, sizeof(net->ssid));
    }
    // Insertion sort, strongest first.
    for (unsigned i = 1; i < found.count; i++) {
        wifi_network_t net = found.networks[i];
        unsigned j = i;
        while (j > 0 && found.networks[j - 1].rssi < net.rssi) {
            found.networks[j] = found.networks[j - 1];
            j--;
        }
        found.networks[j] = net;
    }
    taskENTER_CRITICAL(&lock);
    scan = found;
    taskEXIT_CRITICAL(&lock);
}

// Whether an access point of the joined network is at least db stronger than
// the one joined.
static bool stronger_found(const wifi_ap_record_t *records, uint16_t n,
                           uint16_t db) {
    wifi_ap_record_t joined;
    if (esp_wifi_sta_get_ap_info(&joined) != ESP_OK) {
        return false;
    }
    int now = joined.rssi;
    int best = INT_MIN;
    for (uint16_t i = 0; i < n; i++) {
        if (strcmp((const char *)records[i].ssid,
                   (const char *)joined.ssid) != 0) {
            continue;
        }
        if (memcmp(records[i].bssid, joined.bssid, sizeof(joined.bssid)) == 0) {
            now = records[i].rssi;
        } else if (records[i].rssi > best) {
            best = records[i].rssi;
        }
    }
    if (best == INT_MIN || best - now < db) {
        return false;
    }
    ESP_LOGI(TAG, "Access point %d dBm, joined %d dBm. Rejoining %s", best,
             now, (const char *)joined.ssid);
    return true;
}

// Reads the scan's records. For a scan WIFI_SCAN started they are stored, and
// for a rescan they are checked for a stronger access point. Returns whether
// one was found.
static bool scan_read(bool store, bool rescan) {
    uint16_t n = SCAN_RECORDS;
    wifi_ap_record_t *records = calloc(SCAN_RECORDS, sizeof(*records));
    if (!records || esp_wifi_scan_get_ap_records(&n, records) != ESP_OK) {
        esp_wifi_clear_ap_list();
        free(records);
        if (store) {
            set_scan_state(WIFI_SCAN_FAILED);
        }
        return false;
    }
    esp_wifi_clear_ap_list();
    if (store) {
        scan_store(records, n);
    }
    uint16_t db;
    taskENTER_CRITICAL(&lock);
    db = rescan_db;
    taskEXIT_CRITICAL(&lock);
    bool found = rescan && stronger_found(records, n, db);
    free(records);
    return found;
}

// The rescan interval in ms, or 0 when rescans are off.
static int64_t rescan_ms(void) {
    taskENTER_CRITICAL(&lock);
    int64_t ms = (int64_t)rescan_s * 1000;
    taskEXIT_CRITICAL(&lock);
    return ms;
}

// A rescan that comes due or ends while held or in AP mode is skipped.
static bool rescan_skipped(const wifi_status_t *st) {
    taskENTER_CRITICAL(&lock);
    bool held = rescan_held;
    taskEXIT_CRITICAL(&lock);
    return held || st->ap_up;
}

static void wifi_task(void *arg) {
    (void)arg;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(
        esp_wifi_set_ps(power_save ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE));
    bool stored = station_begin(false);
    bool joined = false;
    bool scanning = false;
    // The running scan's results go to WIFI_SCAN, or are checked for a
    // stronger access point, or both.
    bool scan_wanted = false;
    bool rescanning = false;
    // When the next rescan is due, or 0.
    int64_t rescan_at = 0;
    int64_t failing_since = now_ms();
    int64_t retry_at = 0;
    // When the access point kept up after joining stops, or 0.
    int64_t ap_until = 0;

    for (;;) {
        wifi_status_t st;
        wifi_get_status(&st);
        int64_t now = now_ms();
        int64_t wake = INT64_MAX;
        if (ap_until && joined && st.ap_up) {
            if (now >= ap_until) {
                ap_until = 0;
                if (!held()) {
                    ap_down();
                }
                continue;
            }
            wake = ap_until;
        }
        if (joined && rescan_at) {
            if (now >= rescan_at) {
                int64_t ms = rescan_ms();
                rescan_at = ms ? now + ms : 0;
                if (rescan_skipped(&st)) {
                    ESP_LOGI(TAG, "Rescan skipped");
                } else if (scanning) {
                    rescanning = true;
                } else {
                    scanning = rescanning = scan_start(true);
                }
                continue;
            }
            if (rescan_at < wake) {
                wake = rescan_at;
            }
        }
        if (stored && !joined) {
            if (!st.ap_up) {
                int64_t ap_at = failing_since + ap_after_ms;
                if (now >= ap_at) {
                    ap_up(true);
                    continue;
                }
                wake = ap_at;
            }
            if (retry_at && !scanning) {
                if (now >= retry_at) {
                    retry_at = 0;
                    esp_wifi_connect();
                } else if (retry_at < wake) {
                    wake = retry_at;
                }
            }
        }
        TickType_t ticks = wake == INT64_MAX
                               ? portMAX_DELAY
                               : pdMS_TO_TICKS(wake - now) + 1;
        uint32_t ev = 0;
        xTaskNotifyWait(0, UINT32_MAX, &ev, ticks);

        wifi_get_status(&st);
        if (ev & EV_AP_HOLD) {
            // Without the hold, AP mode is on without a network, after
            // failing to join for ap_after_ms, or for a while after joining.
            bool needed = !stored ||
                          (!joined && now_ms() >= failing_since + ap_after_ms) ||
                          (joined && ap_until);
            if (held() && !st.ap_up) {
                ap_up(stored);
            } else if (!held() && st.ap_up && !needed) {
                ap_down();
            }
            wifi_get_status(&st);
        }
        if ((ev & EV_AP_CONFIG) && st.ap_up) {
            ap_config();
        }
        if (ev & EV_HOSTNAME) {
            dhcp_use_hostname();
        }
        if (ev & EV_SCAN) {
            if (!scanning) {
                scanning = scan_start(joined);
            }
            scan_wanted = scanning;
            if (!scanning) {
                set_scan_state(WIFI_SCAN_FAILED);
            }
        }
        if (ev & EV_RESCAN) {
            int64_t ms = rescan_ms();
            rescan_at = joined && ms ? now_ms() + ms : 0;
        }
        if ((ev & EV_SCAN_DONE) && scanning) {
            bool rescan = rescanning && joined && !rescan_skipped(&st);
            bool stronger = scan_read(scan_wanted, rescan);
            scanning = scan_wanted = rescanning = false;
            if (stored && !joined && !retry_at) {
                retry_at = now_ms();
            }
            if (stronger) {
                // The retry after the disconnect joins the strongest access
                // point.
                leave();
            }
        }
        if (ev & EV_CREDENTIALS) {
            if (scanning) {
                esp_wifi_scan_stop();
                if (scan_wanted) {
                    set_scan_state(WIFI_SCAN_FAILED);
                }
                scanning = scan_wanted = rescanning = false;
            }
            rescan_at = 0;
            vTaskDelay(pdMS_TO_TICKS(WIFI_SWITCH_DELAY_MS));
            joined = false;
            retry_at = 0;
            failing_since = now_ms();
            if (ev & EV_NETWORK) {
                failure = WIFI_FAIL_NONE;
            }
            // A disconnect pending now ended an attempt to join with the old
            // settings.
            ulTaskNotifyValueClear(NULL, EV_DISCONNECTED);
            stored = station_begin(st.ap_up);
            continue;
        }
        if (ev & EV_GOT_IP) {
            joined = true;
            retry_at = 0;
            failure = WIFI_FAIL_NONE;
            leaving = false;
            int64_t ms = rescan_ms();
            rescan_at = ms ? now_ms() + ms : 0;
            // Rejoining the old network before wifi_join_saved() leaves the
            // status joining the new one.
            taskENTER_CRITICAL(&lock);
            bool pending = join_pending;
            taskEXIT_CRITICAL(&lock);
            if (!pending) {
                set_state(WIFI_STATE_CONNECTED, NULL, got_ip);
            }
            wifi_get_status(&st);
            ESP_LOGI(TAG, "Joined %s as %s. Free heap %u bytes", st.ssid,
                     st.ip, (unsigned)esp_get_free_heap_size());
            dhcp_renew_if_renamed();
            if (st.ap_up && wifi_ap_stations() > 0) {
                ap_until = now_ms() + AP_KEEP_MS;
            } else if (st.ap_up && !held()) {
                vTaskDelay(pdMS_TO_TICKS(WIFI_SWITCH_DELAY_MS));
                ap_down();
            }
        }
        if ((ev & EV_AP_STOP) && ap_until && joined && st.ap_up && !held()) {
            ap_until = 0;
            // Lets the response reach the browser first.
            vTaskDelay(pdMS_TO_TICKS(WIFI_SWITCH_DELAY_MS));
            ap_down();
        }
        if ((ev & EV_DISCONNECTED) && stored) {
            taskENTER_CRITICAL(&lock);
            uint8_t reason = disconnect_reason;
            taskEXIT_CRITICAL(&lock);
            if (joined) {
                joined = false;
                ap_until = 0;
                rescan_at = 0;
                failing_since = now_ms();
                ESP_LOGW(TAG, "Left %s", st.ssid);
            }
            if (!leaving || reason != WIFI_REASON_ASSOC_LEAVE) {
                wifi_fail_reason_t was = failure;
                failure = fail_reason(reason);
                if (failure != was) {
                    ESP_LOGW(TAG, "Not joined to %s (reason %u)", st.ssid,
                             reason);
                }
            }
            leaving = false;
            set_state(failure ? WIFI_STATE_FAILED : WIFI_STATE_CONNECTING,
                      NULL, 0);
            retry_at = now_ms() + (st.ap_up ? RETRY_AP_UP_MS : RETRY_MS);
        }
    }
}

// Runs in mDNS's task, at mdns_hostname_set() and when a clash changes the
// hostname.
static void hostname_changed(const char *name, void *arg) {
    (void)arg;
    char configured[sizeof(hostname)];
    taskENTER_CRITICAL(&lock);
    strlcpy(in_use, name ? name : "", sizeof(in_use));
    strcpy(configured, hostname);
    taskEXIT_CRITICAL(&lock);
    if (name && strcmp(name, configured) != 0) {
        ESP_LOGW(TAG, "Hostname %s.local is in use. Using %s.local",
                 configured, name);
    }
    if (task) {
        send_event(EV_HOSTNAME);
    }
}

bool wifi_hostname_in_use(const char *configured, char *name) {
    taskENTER_CRITICAL(&lock);
    bool started = in_use[0] != '\0' && strcmp(configured, hostname) == 0;
    if (started) {
        strcpy(name, in_use);
    }
    taskEXIT_CRITICAL(&lock);
    return started;
}

uint32_t wifi_lookup_hostname(const char *name) {
    esp_ip4_addr_t addr = {0};
    if (mdns_query_a(name, LOOKUP_MS, &addr) != ESP_OK) {
        return 0;
    }
    taskENTER_CRITICAL(&lock);
    bool own = addr.addr == status.ip_addr || addr.addr == status.ap_ip_addr;
    taskEXIT_CRITICAL(&lock);
    return own ? 0 : addr.addr;
}

// Runs in lwIP's task, where esp_netif_set_hostname() runs too, so the
// hostname esp_netif_get_hostname() points to isn't freed meanwhile.
static esp_err_t dhcp_use_hostname_now(void *ctx) {
    const char *name = ctx;
    const char *current = NULL;
    if (esp_netif_get_hostname(sta_netif, &current) == ESP_OK && current &&
        strcmp(current, name) == 0) {
        return ESP_OK;
    }
    esp_err_t err = esp_netif_set_hostname(sta_netif, name);
    struct netif *netif = esp_netif_get_netif_impl(sta_netif);
    if (err == ESP_OK && netif && dhcp_supplied_address(netif)) {
        dhcp_renew(netif);
    }
    return err;
}

// Sends the DHCP server the hostname in use, without leaving the network.
static void dhcp_use_hostname(void) {
    char name[WIFI_HOSTNAME_IN_USE_MAX + 1];
    taskENTER_CRITICAL(&lock);
    strcpy(name, in_use);
    taskEXIT_CRITICAL(&lock);
    if (name[0] == '\0') {
        return;
    }
    // The configured hostname is the other device's. With "" lwIP leaves
    // DHCP's hostname option out.
    if (strlen(name) > WIFI_HOSTNAME_MAX) {
        ESP_LOGW(TAG, "Hostname %s is over %d characters. DHCP hostname not "
                      "set", name, WIFI_HOSTNAME_MAX);
        name[0] = '\0';
    }
    esp_netif_tcpip_exec(dhcp_use_hostname_now, name);
}

// Runs in lwIP's task, like dhcp_use_hostname_now().
static esp_err_t dhcp_renew_if_renamed_now(void *ctx) {
    const char *configured = ctx;
    const char *current = NULL;
    esp_netif_get_hostname(sta_netif, &current);
    struct netif *netif = esp_netif_get_netif_impl(sta_netif);
    if (strcmp(current ? current : "", configured) != 0 && netif &&
        dhcp_supplied_address(netif)) {
        dhcp_renew(netif);
    }
    return ESP_OK;
}

// A clash while DHCP is getting an address can rename the interface after its
// request contained the configured hostname, when dhcp_use_hostname() can't
// renew. This renews once DHCP has the address.
static void dhcp_renew_if_renamed(void) {
    char configured[sizeof(hostname)];
    taskENTER_CRITICAL(&lock);
    strcpy(configured, hostname);
    taskEXIT_CRITICAL(&lock);
    esp_netif_tcpip_exec(dhcp_renew_if_renamed_now, configured);
}

static void start_mdns(void) {
    esp_err_t err = mdns_init();
    if (err == ESP_OK) {
        err = mdns_register_hostname_changed_callback(hostname_changed, NULL);
    }
    if (err == ESP_OK) {
        err = mdns_hostname_set(hostname);
    }
    if (err == ESP_OK) {
        err = mdns_instance_name_set("Airfrog");
    }
    if (err == ESP_OK) {
        mdns_txt_item_t txt = {"hostname", hostname};
        err = mdns_service_add(NULL, "_http", "_tcp", 80, &txt, 1);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mDNS start failed (%s)", esp_err_to_name(err));
    }
}

void wifi_set_power_save(bool on) {
    power_save = on;
    if (task) {
        esp_err_t err = esp_wifi_set_ps(on ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "WiFi power save setting failed (%s)", esp_err_to_name(err));
        }
    }
}

void wifi_set_rescan(uint32_t interval_s, uint16_t threshold_db) {
    taskENTER_CRITICAL(&lock);
    rescan_s = interval_s;
    rescan_db = threshold_db;
    taskEXIT_CRITICAL(&lock);
    if (task) {
        send_event(EV_RESCAN);
    }
}

void wifi_hold_rescan(bool hold) {
    taskENTER_CRITICAL(&lock);
    rescan_held = hold;
    taskEXIT_CRITICAL(&lock);
}

esp_err_t wifi_set_hostname(const char *name) {
    taskENTER_CRITICAL(&lock);
    strlcpy(hostname, name, sizeof(hostname));
    // mDNS reports a clash, if any, once it has probed the new name.
    if (in_use[0] != '\0') {
        strcpy(in_use, hostname);
    }
    taskEXIT_CRITICAL(&lock);
    if (!task) {
        return ESP_OK;
    }
    esp_err_t err = esp_netif_set_hostname(sta_netif, hostname);
    if (err == ESP_OK) {
        err = mdns_hostname_set(hostname);
    }
    if (err == ESP_OK) {
        err = mdns_service_txt_item_set("_http", "_tcp", "hostname", hostname);
    }
    if (err == ESP_OK) {
        send_event(EV_CREDENTIALS);
    }
    return err;
}

esp_err_t wifi_start(uint32_t ap_after, const char *name) {
    ap_after_ms = ap_after;
    strlcpy(hostname, name, sizeof(hostname));
    sta_netif = esp_netif_create_default_wifi_sta();
    ap_netif = esp_netif_create_default_wifi_ap();
    ESP_ERROR_CHECK(esp_netif_set_hostname(sta_netif, hostname));

    load_ap_ssid(status.ap_ssid);

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_wifi_init(&init);
    if (err != ESP_OK) {
        return err;
    }
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                               on_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                               on_event, NULL));
    start_mdns();

    if (xTaskCreate(wifi_task, "wifi_mode", 4096, NULL, 5, &task) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
