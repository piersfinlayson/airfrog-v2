// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

#include "dns.h"

#include <stdatomic.h>
#include <string.h>
#include <unistd.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

#define DNS_PORT 53
#define HEADER_LEN 12
#define ANSWER_LEN 16
#define TTL_S 60
// How often the task checks whether to stop.
#define STOP_CHECK_MS 200

static const char *TAG = "dns";

static TaskHandle_t task;
static atomic_bool stopping;
static StaticSemaphore_t stopped_buf;
static SemaphoreHandle_t stopped;

static uint16_t get16(const uint8_t *p) {
    return (uint16_t)(p[0] << 8 | p[1]);
}

static void put16(uint8_t *p, uint16_t v) {
    p[0] = v >> 8;
    p[1] = v & 0xff;
}

// Builds the answer to the first question in buf in place and returns its
// length, or 0 to send nothing.
static size_t answer(uint8_t *buf, size_t len, size_t size, uint32_t ip) {
    // Only standard queries are answered.
    if (len < HEADER_LEN || (buf[2] & 0xf8) || get16(buf + 4) == 0) {
        return 0;
    }
    size_t pos = HEADER_LEN;
    while (pos < len && buf[pos] != 0) {
        if (buf[pos] & 0xc0) {
            return 0;
        }
        pos += buf[pos] + 1u;
    }
    pos++;
    if (pos + 4 > len) {
        return 0;
    }
    uint16_t qtype = get16(buf + pos);
    pos += 4;

    // A response with only the first question, recursion available, no error.
    buf[2] = 0x80 | (buf[2] & 0x01);
    buf[3] = 0x80;
    put16(buf + 4, 1);
    put16(buf + 8, 0);
    put16(buf + 10, 0);
    if (qtype != 1 || pos + ANSWER_LEN > size) {
        put16(buf + 6, 0);
        return pos;
    }
    put16(buf + 6, 1);
    uint8_t *a = buf + pos;
    put16(a, 0xc000 | HEADER_LEN);
    put16(a + 2, 1);
    put16(a + 4, 1);
    put16(a + 6, 0);
    put16(a + 8, TTL_S);
    put16(a + 10, 4);
    memcpy(a + 12, &ip, 4);
    return pos + ANSWER_LEN;
}

static void dns_task(void *arg) {
    uint32_t ip = (uint32_t)(uintptr_t)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(DNS_PORT),
        .sin_addr.s_addr = ip,
    };
    struct timeval wait = {.tv_usec = STOP_CHECK_MS * 1000};
    if (sock < 0 || bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait)) < 0) {
        ESP_LOGE(TAG, "DNS server start failed (port %d)", DNS_PORT);
        atomic_store(&stopping, true);
    }
    uint8_t buf[512];
    while (!atomic_load(&stopping)) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        int n = recvfrom(sock, buf, sizeof(buf), 0, (struct sockaddr *)&from,
                         &from_len);
        if (n <= 0) {
            continue;
        }
        size_t out = answer(buf, (size_t)n, sizeof(buf), ip);
        if (out) {
            sendto(sock, buf, out, 0, (struct sockaddr *)&from, from_len);
        }
    }
    if (sock >= 0) {
        close(sock);
    }
    xSemaphoreGive(stopped);
    vTaskDelete(NULL);
}

void dns_start(uint32_t ip) {
    if (!stopped) {
        stopped = xSemaphoreCreateBinaryStatic(&stopped_buf);
    }
    if (!task) {
        atomic_store(&stopping, false);
        if (xTaskCreate(dns_task, "dns", 3072, (void *)(uintptr_t)ip, 4,
                        &task) != pdPASS) {
            task = NULL;
        }
    }
}

void dns_stop(void) {
    if (task) {
        atomic_store(&stopping, true);
        xSemaphoreTake(stopped, portMAX_DELAY);
        task = NULL;
    }
}
