// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

#include "qemu_eth.h"

#include <stdatomic.h>
#include <stdlib.h>

#include "esp_eth.h"
#include "esp_eth_mac_openeth.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_timer.h"

static atomic_bool joined;

// Each entry is a port and its mode, port << 8 | mode, or 0.
#define DROPS 20
static atomic_uint drops[DROPS];
// When QEMU_DROP_SLOW last let a segment through, used only by input().
static int64_t passed_us[DROPS];

void qemu_eth_drop(uint16_t port, qemu_drop_t mode) {
    int free_entry = -1;
    for (int i = 0; i < DROPS; i++) {
        unsigned entry = atomic_load(&drops[i]);
        if (!port || entry >> 8 == port) {
            atomic_store(&drops[i], 0);
        }
        if (!atomic_load(&drops[i]) && free_entry < 0) {
            free_entry = i;
        }
    }
    if (port && mode != QEMU_DROP_NONE && free_entry >= 0) {
        atomic_store(&drops[free_entry], (unsigned)port << 8 | mode);
    }
}

// Whether the frame is a TCP segment over IPv4 that is to be dropped.
static bool dropped(const uint8_t *frame, uint32_t length) {
    const uint8_t *ip = frame + 14;
    if (length < 54 || frame[12] != 0x08 || frame[13] != 0x00 || ip[9] != 6) {
        return false;
    }
    unsigned ip_header = (ip[0] & 0x0Fu) * 4;
    const uint8_t *tcp = ip + ip_header;
    unsigned port = (unsigned)tcp[0] << 8 | tcp[1];
    unsigned data = ((unsigned)ip[2] << 8 | ip[3]) - ip_header -
                    (tcp[12] >> 4) * 4u;
    for (int i = 0; i < DROPS; i++) {
        unsigned entry = atomic_load(&drops[i]);
        if (entry >> 8 != port) {
            continue;
        }
        if ((entry & 0xFF) == QEMU_DROP_ALL) {
            return true;
        }
        // Flags of 0x10 are an ACK alone.
        if (data || tcp[13] != 0x10) {
            return false;
        }
        if ((entry & 0xFF) == QEMU_DROP_SLOW &&
            esp_timer_get_time() - passed_us[i] >= 1000000) {
            passed_us[i] = esp_timer_get_time();
            return false;
        }
        return true;
    }
    return false;
}

static esp_err_t input(esp_eth_handle_t eth, uint8_t *buffer, uint32_t length,
                       void *netif) {
    (void)eth;
    if (dropped(buffer, length)) {
        free(buffer);
        return ESP_OK;
    }
    return esp_netif_receive(netif, buffer, length, NULL);
}

static void ip_event(void *arg, esp_event_base_t base, int32_t id,
                     void *data) {
    (void)arg;
    (void)base;
    (void)data;
    atomic_store(&joined, id == IP_EVENT_ETH_GOT_IP);
}

bool qemu_eth_joined(void) {
    return atomic_load(&joined);
}

esp_err_t qemu_eth_start(void) {
    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    // ESP-IDF's interrupt handler wakes the receive task, then clears the
    // status it read. On the other core the task can empty the buffers in
    // between, and a frame received then is cleared without a wake-up. With
    // the buffers full, later frames are dropped without an interrupt, and
    // receiving stops for good. The task runs on this core, as the handler
    // does, so it runs only once the handler has cleared the status.
    mac_cfg.flags |= ETH_MAC_FLAG_PIN_TO_CORE;
    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.autonego_timeout_ms = 100;
    esp_eth_mac_t *mac = esp_eth_mac_new_openeth(&mac_cfg);
    esp_eth_phy_t *phy = esp_eth_phy_new_generic(&phy_cfg);
    esp_eth_config_t cfg = ETH_DEFAULT_CONFIG(mac, phy);
    esp_eth_handle_t eth;
    esp_err_t err = esp_eth_driver_install(&cfg, &eth);
    if (err != ESP_OK) {
        return err;
    }
    esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
    esp_netif_t *netif = esp_netif_new(&netif_cfg);
    err = esp_netif_attach(netif, esp_eth_new_netif_glue(eth));
    if (err == ESP_OK) {
        // In place of the glue's, which the attach set.
        err = esp_eth_update_input_path(eth, input, netif);
    }
    if (err == ESP_OK) {
        err = esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP,
                                         ip_event, NULL);
    }
    if (err == ESP_OK) {
        err = esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_LOST_IP,
                                         ip_event, NULL);
    }
    if (err != ESP_OK) {
        return err;
    }
    return esp_eth_start(eth);
}
