// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

#include "qemu_eth.h"

#include <stdatomic.h>

#include "esp_eth.h"
#include "esp_eth_mac_openeth.h"
#include "esp_event.h"
#include "esp_netif.h"

static atomic_bool joined;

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
