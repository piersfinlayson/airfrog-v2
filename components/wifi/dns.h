// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Captive DNS for AP mode. Every A query is answered with the access point's
// address, so a phone or laptop opens Airfrog's home page when it joins.

#ifndef DNS_H
#define DNS_H

#include <stdint.h>

// Answers on ip, in network byte order. A second call does nothing.
void dns_start(uint32_t ip);
// Stops it and frees its task. From the task that started it.
void dns_stop(void);

#endif
