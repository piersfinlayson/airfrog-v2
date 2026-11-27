// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// lwIP's hooks, included by ESP-IDF's lwip_default_hooks.h
// (ESP_IDF_LWIP_HOOK_FILENAME, components/wifi/CMakeLists.txt).

#ifndef AIRFROG_LWIP_HOOKS_H
#define AIRFROG_LWIP_HOOKS_H

struct pbuf;
struct netif;

// Drops, and returns 1 for, a packet for the access point's IPv4 address that
// arrived on another interface, or for the station's that arrived on the
// access point. lwIP otherwise accepts a packet for any of Airfrog's addresses
// on any interface. Returns 0 for any other packet.
int wifi_ip4_input(struct pbuf *p, struct netif *inp);

#define LWIP_HOOK_IP4_INPUT(p, inp) wifi_ip4_input(p, inp)

#endif
