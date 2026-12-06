// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// WiFi station, Airfrog's AP mode and mDNS as <hostname>.local.
//
// In AP mode Airfrog runs its access point, airfrog-XXXX unless another SSID
// is saved. AP mode starts when Airfrog doesn't have a network stored, has
// failed to join it for the time provided to wifi_start(), or wifi_ap_hold()
// holds it. In AP mode Airfrog keeps trying to join. Once Airfrog has joined,
// AP mode ends unless it is held. With a station on the access point it ends
// 2 minutes later, or at wifi_ap_stop(), so Airfrog's setup can display
// Airfrog's new address.
//
// A packet for the access point's IPv4 address that arrives on another
// interface, or for the station's that arrives on the access point, is
// dropped (LWIP_HOOK_IP4_INPUT, lwip/airfrog_lwip_hooks.h). IPv6 doesn't need
// it: Airfrog's IPv6 addresses are link-local, which lwIP accepts only on
// their own interface.

#ifndef WIFI_H
#define WIFI_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#define WIFI_AP_PASSWORD "airfrogx"
#define WIFI_SSID_MAX 32
#define WIFI_PASSWORD_MAX 63

typedef enum wifi_state {
    WIFI_STATE_OFF,
    WIFI_STATE_CONNECTING,
    WIFI_STATE_CONNECTED,
    // An attempt to join the stored network failed and Airfrog hasn't joined
    // it since. Airfrog keeps trying.
    WIFI_STATE_FAILED,
    // A network isn't stored.
    WIFI_STATE_NOT_SET,
} wifi_state_t;

// Why the last attempt to join failed.
typedef enum wifi_fail_reason {
    WIFI_FAIL_NONE,
    WIFI_FAIL_NETWORK_NOT_FOUND,
    WIFI_FAIL_WRONG_PASSWORD,
    WIFI_FAIL_OTHER,
} wifi_fail_reason_t;

// ESP-IDF's limit for the hostname sent to the DHCP server
// (ESP_NETIF_HOSTNAME_MAX_SIZE).
#define WIFI_HOSTNAME_MAX 32

// The station's IPv4 settings. Addresses are in network byte order.
typedef struct wifi_ipv4 {
    bool fixed;
    uint32_t addr;
    uint32_t netmask;
    uint32_t gateway;
    uint32_t dns;
} wifi_ipv4_t;

// Addresses are in network byte order. ip_addr and ipv6 are 0 when not
// joined, and the ap_ ones when the access point is down.
typedef struct wifi_status {
    wifi_state_t state;
    // WIFI_FAIL_NONE unless state is WIFI_STATE_FAILED.
    wifi_fail_reason_t reason;
    char ssid[WIFI_SSID_MAX + 1];
    char ip[16];
    uint32_t ip_addr;
    // The stored settings when fixed. With DHCP the network's while joined.
    wifi_ipv4_t ipv4;
    // A WiFi password is stored.
    bool password;
    uint8_t ipv6[16];
    bool ap_up;
    char ap_ssid[WIFI_SSID_MAX + 1];
    char ap_ip[16];
    uint32_t ap_ip_addr;
    uint8_t ap_ipv6[16];
} wifi_status_t;

// Call esp_netif_init(), esp_event_loop_create_default() and nvs_flash_init()
// first.
esp_err_t wifi_start(uint32_t ap_after_ms, const char *hostname);

void wifi_get_status(wifi_status_t *status);

// The signal strength in dBm while joined, otherwise 0.
int8_t wifi_rssi(void);

// The number of stations joined to the access point.
uint16_t wifi_ap_stations(void);

// Stores the station's network and IPv4 settings in NVS and sets the status to
// joining the new network. An empty password joins an open network. A NULL
// password keeps the stored one. The station stays on its current network until
// wifi_join_saved().
esp_err_t wifi_save_credentials(const char *ssid, const char *password,
                                const wifi_ipv4_t *ipv4);
// Joins the network wifi_save_credentials() stored, if it stored one since
// the last call.
void wifi_join_saved(void);

// Lets an HTTP response reach the browser before the access point goes down
// or the station leaves its network.
#define WIFI_SWITCH_DELAY_MS 1000

#define WIFI_SCAN_MAX 20

typedef enum wifi_scan_state {
    WIFI_SCAN_NONE,
    WIFI_SCAN_RUNNING,
    WIFI_SCAN_DONE,
    WIFI_SCAN_FAILED,
} wifi_scan_state_t;

typedef enum wifi_security {
    WIFI_SECURITY_OPEN,
    // WPA, WPA2 or WPA3 with a password.
    WIFI_SECURITY_PASSWORD,
    // A network Airfrog can't join, for example WPA2 Enterprise or WEP.
    WIFI_SECURITY_OTHER,
} wifi_security_t;

typedef struct wifi_network {
    int8_t rssi;
    wifi_security_t security;
    uint8_t channel;
    char ssid[WIFI_SSID_MAX + 1];
} wifi_network_t;

// Networks with a name, each once with its strongest signal, strongest
// first.
typedef struct wifi_scan {
    wifi_scan_state_t state;
    uint16_t count;
    wifi_network_t networks[WIFI_SCAN_MAX];
} wifi_scan_t;

// Starts a scan, unless one is running. A scan stops any attempt to join
// the stored network, which starts again when the scan ends.
void wifi_scan(void);

// The last scan's results.
void wifi_scan_results(wifi_scan_t *scan);

// Stops the access point kept up after joining. Otherwise nothing changes.
void wifi_ap_stop(void);

// Called by the WiFi task when AP mode starts, with whether a network is
// stored, and when it ends. Set before wifi_start().
void wifi_set_ap_callback(void (*on_ap)(bool up, bool network_stored));

// While held, AP mode stays on. Once released it ends unless Airfrog would be
// in AP mode without the hold.
void wifi_ap_hold(bool hold);

// Whether a network is stored.
bool wifi_network_saved(void);

// Saves the access point's SSID and password. wifi_ap_apply() applies them.
esp_err_t wifi_save_ap(const char *ssid, const char *password);

// Restarts the access point with the saved settings, if AP mode is on.
void wifi_ap_apply(void);

// Uses hostname for DHCP and mDNS, and joins the network again so that
// DHCP has it.
esp_err_t wifi_set_hostname(const char *hostname);

// The longest hostname mDNS can use: WIFI_HOSTNAME_MAX with a suffix from
// clashes.
#define WIFI_HOSTNAME_IN_USE_MAX (WIFI_HOSTNAME_MAX + 4)

// Copies the hostname mDNS advertises to name, which holds
// WIFI_HOSTNAME_IN_USE_MAX + 1 bytes. After a clash it differs from
// configured, the saved hostname, until wifi_set_hostname() or a restart.
// Returns false without copying when mDNS hasn't started, or when configured
// isn't yet the hostname wifi_set_hostname() applied.
bool wifi_hostname_in_use(const char *configured, char *name);

// The IPv4 address, network byte order, of another device that answers to
// name.local over mDNS within 1 s, or 0. Blocks until then.
uint32_t wifi_lookup_hostname(const char *name);

// airfrog-XXXX from the access point's MAC address: the default access point
// SSID and hostname. name holds WIFI_SSID_MAX + 1 bytes.
void wifi_default_name(char *name);

// While joined, Airfrog scans every interval_s and rejoins when an access
// point of its network is at least threshold_db stronger than the one joined.
// 0 turns rescans off. A rescan that comes due in AP mode or while held is
// skipped.
void wifi_set_rescan(uint32_t interval_s, uint16_t threshold_db);

// Holds rescans while a firmware update runs.
void wifi_hold_rescan(bool hold);

// Turns ESP-IDF's minimum modem sleep on, or off for the shortest response
// times. It is off until this is called, and takes effect at once.
void wifi_set_power_save(bool on);

#endif
