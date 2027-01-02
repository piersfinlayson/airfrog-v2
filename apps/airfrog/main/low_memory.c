// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Every connection's data is in RAM until the client acknowledges it, and
// WiFi receives nothing without a free block for a packet. So when memory is
// very low, Airfrog ends the connections whose clients have stopped
// receiving. They include connections whose sockets have closed, which only
// lwIP still has. When memory is low it also frees what lwIP keeps of the
// connections Airfrog closed, about 200 bytes each for 2 minutes. Extensions'
// connections have other local ports and are left alone.

#include "low_memory.h"

#include <stdatomic.h>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/tcpip.h"
#include "sdkconfig.h"

// Free RAM that WiFi's buffers can come from. Memory is also very low when no
// free block has room for a packet.
#define LOW_BYTES 16384
#define VERY_LOW_BYTES 8192
#define PACKET_BYTES 1700
#define CAPS (MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA)
#define STALL_MS 8000
#define CHECK_MS 250

static uint16_t server_port;
static struct tcpip_callback_msg *check_msg;
static atomic_uint stalled_ended;
static atomic_uint closed_freed;

#if CONFIG_AIRFROG_QEMU_ETHERNET
static atomic_size_t pretended;

void low_memory_pretend(size_t bytes) {
    atomic_store(&pretended, bytes);
}
#endif

static size_t free_bytes(void) {
#if CONFIG_AIRFROG_QEMU_ETHERNET
    size_t bytes = atomic_load(&pretended);
    if (bytes) {
        return bytes;
    }
#endif
    return heap_caps_get_free_size(CAPS);
}

// Whether the client has stopped receiving.
static bool stalled(const struct tcp_pcb *pcb) {
    // It answers, but has had no room for data the last 3 times lwIP asked,
    // over 10.5 s, or hasn't acknowledged data sent again 4 times.
    if (pcb->persist_backoff > 3 || pcb->nrtx > 3) {
        return true;
    }
    // Data for it is unacknowledged for long enough to be sent again, and
    // nothing has arrived from it for STALL_MS.
    return (pcb->nrtx || pcb->rtime >= pcb->rto) &&
           tcp_ticks - pcb->tmr >= STALL_MS / TCP_SLOW_INTERVAL;
}

// The stalled connection that has been silent for longest, or NULL.
static struct tcp_pcb *longest_stalled(void) {
    struct tcp_pcb *longest = NULL;
    for (struct tcp_pcb *pcb = tcp_active_pcbs; pcb; pcb = pcb->next) {
        if (pcb->local_port == server_port && stalled(pcb) &&
            (!longest || tcp_ticks - pcb->tmr > tcp_ticks - longest->tmr)) {
            longest = pcb;
        }
    }
    return longest;
}

// Runs in lwIP's task.
static void check(void *arg) {
    (void)arg;
    struct tcp_pcb *pcb;
    if (free_bytes() < LOW_BYTES) {
        for (struct tcp_pcb *next = tcp_tw_pcbs; (pcb = next);) {
            next = pcb->next;
            if (pcb->local_port == server_port) {
                tcp_abandon(pcb, 0);
                atomic_fetch_add(&closed_freed, 1);
            }
        }
    }
    while ((pcb = longest_stalled()) && very_low_memory()) {
        // Frees the connection's data and sends nothing, as a reset would
        // require RAM. The socket, if it is still open, fails its next read.
        tcp_abandon(pcb, 0);
        atomic_fetch_add(&stalled_ended, 1);
    }
}

static void timer(void *arg) {
    (void)arg;
    // The message is allocated once, as there may be no memory for one now.
    // A full queue leaves the check to the next tick.
    tcpip_callbackmsg_trycallback(check_msg);
}

void low_memory_start(uint16_t port) {
    server_port = port;
    check_msg = tcpip_callbackmsg_new(check, NULL);
    ESP_ERROR_CHECK(check_msg ? ESP_OK : ESP_ERR_NO_MEM);
    const esp_timer_create_args_t args = {
        .callback = timer,
        .name = "low_memory",
    };
    esp_timer_handle_t handle;
    ESP_ERROR_CHECK(esp_timer_create(&args, &handle));
    ESP_ERROR_CHECK(esp_timer_start_periodic(handle, CHECK_MS * 1000));
}

bool low_memory(void) {
    return free_bytes() < LOW_BYTES || very_low_memory();
}

bool very_low_memory(void) {
    return free_bytes() < VERY_LOW_BYTES ||
           heap_caps_get_largest_free_block(CAPS) < PACKET_BYTES;
}

void low_memory_ended(unsigned *stalled, unsigned *closed) {
    *stalled = atomic_exchange(&stalled_ended, 0);
    *closed = atomic_exchange(&closed_freed, 0);
}
