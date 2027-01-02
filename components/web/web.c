// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Every handler runs in the HTTP server's task, pinned to core 0, because
// swdhost's ESP-IDF port must be used from the core that set it up.

#include "web.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "lwip/sockets.h"
#include "wifi.h"

#define BUILTIN_ROUTES 2
// How long after a response web_close_idle() leaves a connection for the
// browser to close.
#define CLOSE_AFTER_MS 1000

// The Mini is short of RAM.
#if defined(AF_MODEL_MINI)
#define STACK 5120
#else
#define STACK 8192
#endif

static const char *TAG = "web";

extern const char logo_start[] asm("_binary_logo_png_start");
extern const char logo_end[] asm("_binary_logo_png_end");
extern const char favicon_start[] asm("_binary_favicon_png_start");
extern const char favicon_end[] asm("_binary_favicon_png_end");

static web_guard_t guard;

// An HTTP connection, the session context of each connection a response was
// sent on.
typedef struct conn {
    bool used;
    bool ended;
    int fd;
    int64_t response_ms;
} conn_t;

static conn_t *conns;
static size_t conn_count;

static int64_t now_ms(void) {
    return esp_timer_get_time() / 1000;
}

static esp_err_t send_png(httpd_req_t *req, const char *start,
                          const char *end) {
    httpd_resp_set_type(req, "image/png");
    httpd_resp_set_hdr(req, "Cache-Control", "max-age=86400");
    return httpd_resp_send(req, start, end - start);
}

static esp_err_t logo_get(httpd_req_t *req) {
    return send_png(req, logo_start, logo_end);
}

static esp_err_t favicon_get(httpd_req_t *req) {
    return send_png(req, favicon_start, favicon_end);
}

static const web_route_t builtin[BUILTIN_ROUTES] = {
    {"/logo.png", HTTP_GET, logo_get},
    {"/favicon.png", HTTP_GET, favicon_get},
};

static void conn_free(void *ctx) {
    ((conn_t *)ctx)->used = false;
}

// The browser closes each HTTP connection after its response, so idle
// connections don't hold the server's sockets and TIME-WAIT is on the browser.
// web_close_idle() closes the connections of other clients.
static void close_after_response(httpd_req_t *req) {
    httpd_resp_set_hdr(req, "Connection", "close");
    conn_t *c = req->sess_ctx;
    for (size_t i = 0; !c && i < conn_count; i++) {
        if (!conns[i].used) {
            c = &conns[i];
            *c = (conn_t){.used = true, .fd = httpd_req_to_sockfd(req)};
            req->sess_ctx = c;
            req->free_ctx = conn_free;
        }
    }
}

// After the handler, once the response is queued in lwIP.
static void responded(httpd_req_t *req) {
    conn_t *c = req->sess_ctx;
    if (c) {
        c->response_ms = now_ms();
    }
}

void web_close_idle(void) {
    int64_t now = now_ms();
    for (size_t i = 0; i < conn_count; i++) {
        conn_t *c = &conns[i];
        if (c->used && !c->ended && now - c->response_ms >= CLOSE_AFTER_MS) {
            c->ended = true;
            // ESP-IDF closes the session when it reads the end of the socket.
            shutdown(c->fd, SHUT_RDWR);
        }
    }
}

static esp_err_t guarded(httpd_req_t *req) {
    const web_route_t *route = req->user_ctx;
    close_after_response(req);
    esp_err_t err = !guard || guard(req) ? route->handler(req) : ESP_OK;
    responded(req);
    return err;
}

static esp_err_t not_found_response(httpd_req_t *req) {
    if (strncmp(req->uri, "/api/", 5) == 0) {
        httpd_resp_set_status(req, "404 Not Found");
        return httpd_resp_send(req, NULL, 0);
    }
    // The access point's DNS sends every name here, so a phone or laptop
    // checking for a captive portal is redirected to the page.
    wifi_status_t wifi;
    wifi_get_status(&wifi);
    char location[32] = "/";
    if (wifi.ap_up) {
        snprintf(location, sizeof(location), "http://%s/", wifi.ap_ip);
    }
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", location);
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t not_found(httpd_req_t *req, httpd_err_code_t code) {
    (void)code;
    close_after_response(req);
    esp_err_t err = !guard || guard(req) ? not_found_response(req) : ESP_OK;
    responded(req);
    return err;
}

static void add(httpd_handle_t server, const web_route_t *route) {
    const httpd_uri_t uri = {
        .uri = route->uri,
        .method = route->method,
        .handler = guarded,
        .user_ctx = (void *)route,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &uri));
}

esp_err_t web_start(const web_config_t *cfg, httpd_handle_t *server) {
    guard = cfg->guard;
    httpd_config_t hcfg = HTTPD_DEFAULT_CONFIG();
    hcfg.core_id = 0;
    hcfg.stack_size = STACK;
    hcfg.max_uri_handlers =
        BUILTIN_ROUTES + cfg->route_count + cfg->extra_handlers;
    if (cfg->max_open_sockets) {
        hcfg.max_open_sockets = cfg->max_open_sockets;
    }
    hcfg.lru_purge_enable = true;
    conns = calloc(hcfg.max_open_sockets, sizeof(conn_t));
    if (!conns) {
        return ESP_ERR_NO_MEM;
    }
    conn_count = hcfg.max_open_sockets;
    esp_err_t err = httpd_start(server, &hcfg);
    if (err != ESP_OK) {
        return err;
    }
    for (size_t i = 0; i < BUILTIN_ROUTES; i++) {
        add(*server, &builtin[i]);
    }
    for (size_t i = 0; i < cfg->route_count; i++) {
        add(*server, &cfg->routes[i]);
    }
    ESP_ERROR_CHECK(
        httpd_register_err_handler(*server, HTTPD_404_NOT_FOUND, not_found));
    ESP_LOGI(TAG, "Serving on port %d", hcfg.server_port);
    return ESP_OK;
}
