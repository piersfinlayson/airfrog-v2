// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The HTTP server, with the Airfrog logo at /logo.png and favicon at
// /favicon.png.

#ifndef WEB_H
#define WEB_H

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"
#include "esp_http_server.h"

typedef struct web_route {
    const char *uri;
    httpd_method_t method;
    esp_err_t (*handler)(httpd_req_t *req);
} web_route_t;

// Runs before every handler, the logo's, favicon's and not-found handler's
// included. It returns false when it has sent the response itself.
typedef bool (*web_guard_t)(httpd_req_t *req);

typedef struct web_config {
    const web_route_t *routes;
    size_t route_count;
    // NULL runs every handler.
    web_guard_t guard;
    // Handlers the caller registers itself after web_start().
    size_t extra_handlers;
    // 0 for ESP-IDF's default.
    size_t max_open_sockets;
} web_config_t;

// Any other URI gets 404 under /api/ and otherwise a redirect to the page, at
// the access point's address while it is up. Every response contains
// Connection: close.
esp_err_t web_start(const web_config_t *cfg, httpd_handle_t *server);

// Closes each HTTP connection whose client hasn't closed it CLOSE_AFTER_MS
// (web.c) after its last response. Runs on the server's task.
void web_close_idle(void);

#endif
