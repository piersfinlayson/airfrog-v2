// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The network functions. The network task, started at an open, does every
// socket's I/O with lwIP sockets that don't block, watched by select(), and
// mbedTLS. It stops STOP_MS after the last socket has been freed. lwIP's DNS
// client resolves host names on lwIP's own task, which passes each result
// back on a queue. The extension task and the network task share net under
// lock, and each wakes the network task with kick(). Events reach a module
// through deliver(), one per post to the extension task.
//
// Received data isn't checked as it arrives, so each socket sets aside with
// ext_reserve() the most its received data can use, from the open until the
// socket is freed: lwIP's receive buffers and the pieces waiting for the
// module. A TLS socket also sets aside, from the open, its budget for
// mbedTLS's memory less what mbedTLS has allocated for it: the handshake's
// peak, then after the handshake what it kept, a record buffer and a send
// buffer.
//
// io[i] belongs to the network task while net.socks[i] isn't free. The
// extension task sets it up while the socket is free. The network task
// releases it before it moves a socket to AF_SOCK_ENDED or AF_SOCK_FREE.

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_mem.h"
#include "esp_log.h"
#include "esp_vfs_eventfd.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/dns.h"
#include "lwip/inet.h"
#include "lwip/tcpip.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/platform.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"
#include "native.h"
#include "net.h"
#include "sdkconfig.h"

#ifdef CONFIG_MBEDTLS_HAVE_TIME_DATE
#error "airfrog_ext.h specifies that certificate validity dates aren't checked"
#endif

#define TASK_STACK 8192
// Below the extension task, so the network task doesn't delay a callback.
// The extension task lets it run between callbacks that run back to back
// (runtime.c YIELD_MS).
#define TASK_PRIORITY 3
#define STOP_MS 1000
// A lookup that lwIP's full DNS table stopped, a read that memory stopped
// and a post to the extension task's full queue are tried again after this.
#define RETRY_MS 50
// The time a socket the module has closed has to send the rest of its send
// buffer.
#define LINGER_MS 5000
// A lookup, TCP connect or TLS handshake that hasn't completed in this time
// fails. A lookup has lwIP's longest: DNS_MAX_RETRIES tries at each of
// DNS_MAX_SERVERS servers, 1, 1, 2, 3 ... DNS_TMR_INTERVAL apart
// (lwip/src/core/dns.c dns_check_entry()), and an interval for the timer's
// phase.
#define RESOLVE_MS                                                       \
    ((DNS_MAX_SERVERS * (1 + DNS_MAX_RETRIES * (DNS_MAX_RETRIES - 1) / 2) + \
      1) *                                                               \
     DNS_TMR_INTERVAL)
#define CONNECT_MS 10000
#define HANDSHAKE_MS 10000

// Internal RAM lwIP's socket uses, and a TLS connection at the peak of its
// handshake, measured on the Mini in QEMU and rounded up.
#define COST_LWIP_SOCKET 576u
#define COST_TLS 35840u
// A frame lwIP holds for a socket, besides its data: the frame's headers,
// lwIP's and the network driver's records and the heap's.
#define COST_FRAME 192u
#ifdef CONFIG_LWIP_TCP_QUEUE_OOSEQ
#define TCP_OOSEQ_FRAMES CONFIG_LWIP_TCP_OOSEQ_MAX_PBUFS
#else
#define TCP_OOSEQ_FRAMES 0
#endif
// UDP datagrams lwIP holds for a socket, at most, besides the frames.
#define UDP_RCVBUF (2 * AFX_UDP_DATAGRAM_MAX)
// The memory a socket's received data can use while the module hasn't read it.
// TCP: lwIP's receive window, in frames in the receive mailbox, a refused
// segment and out-of-order segments, and one piece. UDP: lwIP's receive
// mailbox, the datagrams waiting for the module and one being read. TLS sets
// aside the piece and its record buffer once the handshake has completed.
#define HOLD_LWIP_TCP                                                  \
    (CONFIG_LWIP_TCP_WND_DEFAULT +                                     \
     (CONFIG_LWIP_TCP_RECVMBOX_SIZE + 1 + TCP_OOSEQ_FRAMES) * COST_FRAME)
#define HOLD_PIECE (AFX_TRANSFER_MAX + AF_NET_PIECE_COST)
#define HOLD_UDP                                                  \
    (UDP_RCVBUF + CONFIG_LWIP_UDP_RECVMBOX_SIZE * COST_FRAME +    \
     AF_NET_UDP_HELD_MAX + AFX_UDP_DATAGRAM_MAX + AF_NET_PIECE_COST)
// A TLS connection's largest received record, with mbedTLS's header, MAC and
// padding.
// It and the send buffer below are counted as the heap allocates them,
// rounded up to the heap's size class (measured in QEMU).
#define COST_RECORD (CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN + 1024u)
// ESP-IDF's send buffer (port/dynamic), allocated at each write, and for an
// alert or close_notify, until the record is sent, with its header, MAC and
// padding.
#define COST_SEND (CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN + 512u)

static const char *TAG = "ext_net";

typedef struct tls {
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_x509_crt ca;
} tls_t;

typedef struct io {
    int fd;
    tls_t *tls;
    // From malloc(). ca_pem is NULL except for TLS before the handshake,
    // and empty for the bundle.
    char *host;
    char *ca_pem;
    uint16_t port;
    // A lookup is in progress.
    bool dns_started;
    // A lookup, or a read, waits until then.
    int64_t retry_ms;
    // The handshake waits to read, not to write.
    bool want_read;
    // The handshake's next step can run without waiting.
    bool step_due;
    // The length of an mbedtls_ssl_write() to be repeated, or 0.
    uint32_t tls_write;
    // The handshake has completed.
    bool connected;
    // When a socket the module has closed stops sending, or 0.
    int64_t linger_ms;
    // A TLS socket's budget for mbedTLS's memory, and the part of it set
    // aside now (tls_track()).
    size_t tls_budget;
    size_t tls_set_aside;
    // mbedTLS has used more than the budget. Logged once.
    bool tls_over;
} io_t;

typedef enum dns_status {
    DNS_FOUND,
    DNS_NOT_FOUND,
    DNS_RETRY,
} dns_status_t;

typedef struct dns_request {
    uint8_t index;
    uint32_t gen;
    char host[];
} dns_request_t;

typedef struct dns_result {
    uint8_t index;
    uint32_t gen;
    dns_status_t status;
    uint32_t addr;
} dns_result_t;

// Results waiting at once: each socket's lookup, and those of sockets freed
// while lwIP still had their lookup. lwIP holds at most DNS_TABLE_SIZE
// lookups (dns.c's DNS_MAX_REQUESTS is the same size).
#define DNS_RESULTS (AF_NET_SLOTS + DNS_TABLE_SIZE)


// Created at the first open and kept. Under lock: net, running, whether the
// network task runs, and for each socket:
// - reserved_by, the memory it sets aside
// - in_use, the part of it allocated now, which ext_reserve() doesn't count
//   twice
// - lwip_used, the received data lwIP holds for it
static SemaphoreHandle_t lock;
static af_net_t net;
static size_t reserved_by[AF_NET_SLOTS];
static size_t in_use[AF_NET_SLOTS];
static size_t lwip_used[AF_NET_SLOTS];
static bool running;
static io_t io[AF_NET_SLOTS];
static QueueHandle_t dns_results;
static bool efd_registered;
static int efd = -1;
static atomic_bool posted;

// The memory the network functions have set aside, which is 0 when every
// socket is free. Logged when the network task stops.
static atomic_size_t set_aside;

static bool net_reserve(size_t len) {
    bool ok = ext_reserve(len);
    if (ok) {
        atomic_fetch_add(&set_aside, len);
    }
    return ok;
}

static void net_unreserve(size_t len) {
    ext_unreserve(len);
    atomic_fetch_sub(&set_aside, len);
}

static void net_rereserve(size_t len) {
    ext_rereserve(len);
    atomic_fetch_add(&set_aside, len);
}

// mbedTLS's allocations for each TLS socket, counted while the network task
// runs mbedTLS for it (tls_owner).
static TaskHandle_t net_task;
static int tls_owner = -1;
static size_t tls_allocated[AF_NET_SLOTS];

static bool counting(void) {
    return tls_owner >= 0 && xTaskGetCurrentTaskHandle() == net_task;
}

// Sets aside the socket's budget less what mbedTLS has allocated for it.
// It runs after each allocation and before each free, so memory is either
// allocated or set aside throughout and another task can't use it between.
static void tls_track(size_t i) {
    io_t *o = &io[i];
    size_t used = tls_allocated[i];
    size_t want = o->tls_budget > used ? o->tls_budget - used : 0;
    if (want > o->tls_set_aside) {
        net_rereserve(want - o->tls_set_aside);
    } else {
        net_unreserve(o->tls_set_aside - want);
    }
    o->tls_set_aside = want;
    if (used > o->tls_budget && !o->tls_over) {
        o->tls_over = true;
        ESP_LOGW(TAG, "Socket to %s: mbedTLS uses %u bytes, over the %u set aside "
                 "for it", o->host ? o->host : "", (unsigned)used,
                 (unsigned)o->tls_budget);
    }
}

static void *tls_calloc(size_t n, size_t size) {
    void *p = esp_mbedtls_mem_calloc(n, size);
    if (p && counting()) {
        tls_allocated[tls_owner] += heap_caps_get_allocated_size(p);
        tls_track((size_t)tls_owner);
    }
    return p;
}

static void tls_mem_free(void *p) {
    if (p && counting()) {
        size_t n = heap_caps_get_allocated_size(p);
        size_t *a = &tls_allocated[tls_owner];
        // A block allocated before the socket's own, for example mbedTLS's
        // shared state.
        *a = *a > n ? *a - n : 0;
        tls_track((size_t)tls_owner);
    }
    esp_mbedtls_mem_free(p);
}

static void kick(void) {
    uint64_t one = 1;
    write(efd, &one, sizeof(one));
}

static void take(void) {
    xSemaphoreTake(lock, portMAX_DELAY);
}

static void give(void) {
    xSemaphoreGive(lock);
}

// Frees the socket and returns its set-aside memory. Under lock.
static void sock_free(size_t i) {
    net_unreserve(reserved_by[i] - in_use[i]);
    reserved_by[i] = 0;
    in_use[i] = 0;
    lwip_used[i] = 0;
    af_net_free(&net.socks[i]);
}

// Sets in_use to rx, the memory of the socket's pieces, plus lwip_used.
// Called before a piece is freed. Under lock.
static void settle(size_t i, size_t rx) {
    size_t used = rx + lwip_used[i];
    if (used > reserved_by[i]) {
        used = reserved_by[i];
    }
    if (used > in_use[i]) {
        net_unreserve(used - in_use[i]);
    } else {
        net_rereserve(in_use[i] - used);
    }
    in_use[i] = used;
}

// ---------------------------------------------------------------------------
// Host names, on lwIP's task
// ---------------------------------------------------------------------------

static void dns_send(dns_request_t *r, dns_status_t status,
                     const ip_addr_t *addr) {
    dns_result_t res = {.index = r->index, .gen = r->gen, .status = status};
    if (addr) {
        res.addr = ip_2_ip4(addr)->addr;
    }
    // A result that doesn't fit is lost, and its socket ends at its
    // deadline.
    xQueueSend(dns_results, &res, 0);
    free(r);
    kick();
}

static void dns_found(const char *name, const ip_addr_t *addr, void *arg) {
    (void)name;
    dns_send(arg, addr ? DNS_FOUND : DNS_NOT_FOUND, addr);
}

static void dns_start(void *arg) {
    dns_request_t *r = arg;
    ip_addr_t addr;
    err_t err = dns_gethostbyname_addrtype(r->host, &addr, dns_found, r,
                                           LWIP_DNS_ADDRTYPE_IPV4);
    if (err == ERR_INPROGRESS) {
        return;
    }
    dns_send(r, err == ERR_OK ? DNS_FOUND : err == ERR_MEM ? DNS_RETRY : DNS_NOT_FOUND,
             err == ERR_OK ? &addr : NULL);
}

// ---------------------------------------------------------------------------
// The network task
// ---------------------------------------------------------------------------

static int bio_send(void *ctx, const unsigned char *buf, size_t len) {
    int n = send(((io_t *)ctx)->fd, buf, len, MSG_DONTWAIT);
    if (n < 0) {
        return errno == EAGAIN ? MBEDTLS_ERR_SSL_WANT_WRITE
                               : MBEDTLS_ERR_NET_SEND_FAILED;
    }
    return n;
}

static int bio_recv(void *ctx, unsigned char *buf, size_t len) {
    int n = recv(((io_t *)ctx)->fd, buf, len, MSG_DONTWAIT);
    if (n < 0) {
        return errno == EAGAIN ? MBEDTLS_ERR_SSL_WANT_READ
                               : MBEDTLS_ERR_NET_RECV_FAILED;
    }
    return n;
}

static void tls_free(tls_t *t) {
    mbedtls_ssl_free(&t->ssl);
    mbedtls_ssl_config_free(&t->conf);
    mbedtls_x509_crt_free(&t->ca);
    free(t);
}

// Closes the socket and frees its network state.
static void release(io_t *o) {
    size_t i = (size_t)(o - io);
    if (o->tls) {
        tls_owner = (int)i;
        if (o->connected) {
            mbedtls_ssl_close_notify(&o->tls->ssl);
        }
        tls_free(o->tls);
        tls_owner = -1;
    }
    if (o->fd >= 0) {
        close(o->fd);
    }
    free(o->host);
    free(o->ca_pem);
    net_unreserve(o->tls_set_aside);
    tls_allocated[i] = 0;
    *o = (io_t){.fd = -1};
}

// Moves the socket from state from to state to, unless the module has closed
// it. A step of the open that follows fails after ms.
static bool advance(size_t i, af_sock_state_t from, af_sock_state_t to,
                    int64_t ms) {
    take();
    bool ok = net.socks[i].state == from;
    if (ok) {
        if (to == AF_SOCK_OPEN) {
            af_net_opened(&net.socks[i]);
        } else {
            net.socks[i].state = to;
            af_net_wait(&net.socks[i], ext_now_ms() + ms);
        }
    }
    give();
    return ok;
}

// The socket has failed to open with status, or has been closed by the
// peer.
static void end(size_t i, afx_err_t status) {
    release(&io[i]);
    take();
    if (net.socks[i].state != AF_SOCK_CLOSING) {
        af_net_end(&net.socks[i], status);
    }
    lwip_used[i] = 0;
    settle(i, net.socks[i].rx_held);
    give();
}

// Reads what lwIP holds for the open socket. The network task's, under lock.
static void account(size_t i) {
    int avail = 0;
    if (ioctl(io[i].fd, FIONREAD, &avail) != 0 || avail < 0) {
        avail = 0;
    }
    lwip_used[i] = (size_t)avail;
    settle(i, net.socks[i].rx_held);
}

// Uses the memory the open set aside for the handshake.
static afx_err_t tls_start(io_t *o) {
    tls_t *t = calloc(1, sizeof(*t));
    if (!t) {
        return AFX_ERR_NO_MEMORY;
    }
    o->tls = t;
    mbedtls_ssl_init(&t->ssl);
    mbedtls_ssl_config_init(&t->conf);
    mbedtls_x509_crt_init(&t->ca);
    if (mbedtls_ssl_config_defaults(&t->conf, MBEDTLS_SSL_IS_CLIENT,
                                    MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
        return AFX_ERR_TLS_FAILED;
    }
    mbedtls_ssl_conf_authmode(&t->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
#if defined(MBEDTLS_SSL_SESSION_TICKETS) && defined(MBEDTLS_SSL_CLI_C)
    // Airfrog doesn't resume sessions, so a ticket would be memory kept for
    // nothing.
    mbedtls_ssl_conf_session_tickets(&t->conf, MBEDTLS_SSL_SESSION_TICKETS_DISABLED);
#endif
    if (o->ca_pem[0] == '\0') {
        if (esp_crt_bundle_attach(&t->conf) != ESP_OK) {
            return AFX_ERR_TLS_FAILED;
        }
    } else {
        if (mbedtls_x509_crt_parse(&t->ca, (const unsigned char *)o->ca_pem,
                                   strlen(o->ca_pem) + 1) < 0) {
            ESP_LOGW(TAG, "Socket to %s: the CA certificate isn't valid PEM",
                     o->host);
            return AFX_ERR_TLS_FAILED;
        }
        mbedtls_ssl_conf_ca_chain(&t->conf, &t->ca, NULL);
    }
    free(o->ca_pem);
    o->ca_pem = NULL;
    if (mbedtls_ssl_setup(&t->ssl, &t->conf) != 0 ||
        mbedtls_ssl_set_hostname(&t->ssl, o->host) != 0) {
        return AFX_ERR_TLS_FAILED;
    }
    mbedtls_ssl_set_bio(&t->ssl, o, bio_send, bio_recv, NULL);
    return AFX_OK;
}

// One step at a time, as a step can compute for long, so the task's loop
// runs between steps (ext_idle_time()).
static void handshake(size_t i) {
    io_t *o = &io[i];
    tls_owner = (int)i;
    int r = mbedtls_ssl_handshake_step(&o->tls->ssl);
    tls_owner = -1;
    o->step_due = r == 0 && !mbedtls_ssl_is_handshake_over(&o->tls->ssl);
    if (o->step_due) {
        return;
    }
    if (r == 0) {
        // The socket then sets aside a piece and, beside what the handshake
        // kept, a record buffer and a send buffer. More than the handshake
        // had set aside is checked first, and the rest returned after.
        size_t need = COST_RECORD + COST_SEND + HOLD_PIECE;
        if (need > o->tls_set_aside) {
            if (!net_reserve(need - o->tls_set_aside)) {
                ESP_LOGW(TAG, "Socket to %s: not enough memory after the TLS "
                         "handshake, which kept %u bytes", o->host,
                         (unsigned)tls_allocated[i]);
                end(i, AFX_ERR_NO_MEMORY);
                return;
            }
        } else {
            net_unreserve(o->tls_set_aside - need);
        }
        o->tls_budget = tls_allocated[i] + COST_RECORD + COST_SEND;
        o->tls_set_aside = COST_RECORD + COST_SEND;
        o->connected = true;
        take();
        reserved_by[i] += HOLD_PIECE;
        give();
        advance(i, AF_SOCK_HANDSHAKE, AF_SOCK_OPEN, 0);
    } else if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
        o->want_read = r == MBEDTLS_ERR_SSL_WANT_READ;
    } else {
        ESP_LOGW(TAG, "Socket to %s: TLS handshake failed, -0x%04x", o->host,
                 (unsigned)-r);
        end(i, AFX_ERR_TLS_FAILED);
    }
}

// The TCP connection or UDP socket has connected.
static void connected(size_t i, af_sock_state_t from) {
    if (net.socks[i].kind != AF_SOCK_TLS) {
        io[i].connected = true;
        advance(i, from, AF_SOCK_OPEN, 0);
        return;
    }
    if (!advance(i, from, AF_SOCK_HANDSHAKE, HANDSHAKE_MS)) {
        return;
    }
    tls_owner = (int)i;
    afx_err_t err = tls_start(&io[i]);
    tls_owner = -1;
    if (err != AFX_OK) {
        end(i, err);
        return;
    }
    handshake(i);
}

// Ends the socket the module closed longest ago that still has an lwIP
// socket, when extensions have AF_NET_SOCKETS lwIP sockets.
static void socket_room(void) {
    unsigned fds = 0;
    size_t oldest = AF_NET_SLOTS;
    take();
    for (size_t i = 0; i < AF_NET_SLOTS; i++) {
        if (io[i].fd < 0) {
            continue;
        }
        fds++;
        if (net.socks[i].state == AF_SOCK_CLOSING &&
            (oldest == AF_NET_SLOTS ||
             io[i].linger_ms < io[oldest].linger_ms)) {
            oldest = i;
        }
    }
    give();
    if (fds >= AF_NET_SOCKETS && oldest < AF_NET_SLOTS) {
        release(&io[oldest]);
        take();
        sock_free(oldest);
        give();
    }
}

static void resolved(size_t i, uint32_t addr) {
    io_t *o = &io[i];
    bool udp = net.socks[i].kind == AF_SOCK_UDP;
    socket_room();
    o->fd = socket(AF_INET, udp ? SOCK_DGRAM : SOCK_STREAM, 0);
    if (o->fd < 0) {
        ESP_LOGW(TAG, "Socket to %s: socket() failed, errno %d", o->host, errno);
        end(i, AFX_ERR_CONNECT_FAILED);
        return;
    }
    fcntl(o->fd, F_SETFL, fcntl(o->fd, F_GETFL) | O_NONBLOCK);
    if (udp) {
        int size = UDP_RCVBUF;
        setsockopt(o->fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
    }
    struct sockaddr_in sa = {
        .sin_family = AF_INET,
        .sin_port = htons(o->port),
        .sin_addr.s_addr = addr,
    };
    if (connect(o->fd, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
        connected(i, AF_SOCK_RESOLVING);
    } else if (errno == EINPROGRESS) {
        advance(i, AF_SOCK_RESOLVING, AF_SOCK_CONNECTING, CONNECT_MS);
    } else {
        end(i, AFX_ERR_CONNECT_FAILED);
    }
}

static void dns_done(const dns_result_t *r) {
    size_t i = r->index;
    take();
    af_sock_state_t state = net.socks[i].state;
    bool current = net.socks[i].gen == r->gen &&
                   (state == AF_SOCK_RESOLVING || state == AF_SOCK_CLOSING);
    if (current) {
        io[i].dns_started = false;
    }
    give();
    if (!current || state == AF_SOCK_CLOSING) {
        return;
    }
    switch (r->status) {
    case DNS_FOUND:
        resolved(i, r->addr);
        break;
    case DNS_RETRY:
        io[i].retry_ms = ext_now_ms() + RETRY_MS;
        break;
    default:
        end(i, AFX_ERR_NOT_FOUND);
        break;
    }
}

// The request comes out of the memory the socket has set aside for the data
// it receives once open. ext_room() would count that memory against the
// request, so sockets near the 48 KB floor could keep each other from
// resolving.
static void dns_lookup(size_t i, uint32_t gen) {
    io_t *o = &io[i];
#if CONFIG_AIRFROG_QEMU_ETHERNET
    // test/qemu_ws.py: a lookup that never completes.
    if (strcmp(o->host, "lookup-hangs.invalid") == 0) {
        return;
    }
#endif
    size_t len = strlen(o->host) + 1;
    dns_request_t *r = malloc(sizeof(*r) + len);
    if (!r) {
        take();
        o->dns_started = false;
        give();
        o->retry_ms = ext_now_ms() + RETRY_MS;
        return;
    }
    r->index = (uint8_t)i;
    r->gen = gen;
    memcpy(r->host, o->host, len);
    if (tcpip_callback(dns_start, r) != ERR_OK) {
        free(r);
        take();
        o->dns_started = false;
        give();
        o->retry_ms = ext_now_ms() + RETRY_MS;
    }
}

// Reads the next part of the stream or the next datagram, into memory the
// socket has set aside. If the heap can't provide it anyway, the read waits
// RETRY_MS. TCP's window and lwIP's receive mailbox hold what follows.
static void receive(size_t i) {
    io_t *o = &io[i];
    af_sock_kind_t kind = net.socks[i].kind;
    uint32_t size = kind == AF_SOCK_UDP ? AFX_UDP_DATAGRAM_MAX : AFX_TRANSFER_MAX;
    af_piece_t *p = malloc(sizeof(*p) + size);
    if (!p) {
        o->retry_ms = ext_now_ms() + RETRY_MS;
        return;
    }
    int n;
    if (o->tls) {
        tls_owner = (int)i;
        n = mbedtls_ssl_read(&o->tls->ssl, p->data, size);
        tls_owner = -1;
        if (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE) {
            free(p);
            return;
        }
    } else {
        n = recv(o->fd, p->data, size, MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || kind == AF_SOCK_UDP)) {
            free(p);
            return;
        }
    }
    if (n < 0 || (n == 0 && kind != AF_SOCK_UDP)) {
        free(p);
        end(i, AFX_ERR_CLOSED);
        return;
    }
    af_piece_t *q = realloc(p, sizeof(*p) + (size_t)n);
    p = q ? q : p;
    p->len = (uint32_t)n;
    take();
    bool added = net.socks[i].state == AF_SOCK_OPEN && af_net_rx_add(&net.socks[i], p);
    if (added) {
        account(i);
    }
    give();
    if (!added) {
        free(p);
    }
}

// Sends from the send buffer.
static void transmit(size_t i) {
    io_t *o = &io[i];
    af_sock_t *s = &net.socks[i];
    take();
    uint32_t len = s->tx_len;
    bool closing = s->state == AF_SOCK_CLOSING;
    give();
    // The extension task only appends to the send buffer, after len.
    int n;
    if (o->tls) {
        uint32_t want = o->tls_write ? o->tls_write : len;
        tls_owner = (int)i;
        n = mbedtls_ssl_write(&o->tls->ssl, s->tx, want);
        tls_owner = -1;
        if (n == MBEDTLS_ERR_SSL_WANT_WRITE || n == MBEDTLS_ERR_SSL_WANT_READ) {
            o->tls_write = want;
            return;
        }
        o->tls_write = 0;
    } else {
        n = send(o->fd, s->tx, len, MSG_DONTWAIT);
        if (n < 0 && errno == EAGAIN && s->kind != AF_SOCK_UDP) {
            return;
        }
        // A datagram that can't be sent is dropped.
        if (s->kind == AF_SOCK_UDP) {
            n = (int)len;
        }
    }
    if (n < 0) {
        if (closing) {
            release(o);
        } else {
            end(i, AFX_ERR_CLOSED);
        }
        return;
    }
    take();
    af_net_sent(s, (uint32_t)n);
    give();
}

static void deliver(void *arg);

// Shortens select()'s timeout, wait ms or -1 for none, to ms.
static void sooner(int64_t *wait, int64_t ms) {
    if (*wait < 0 || ms < *wait) {
        *wait = ms;
    }
}

static void task(void *arg) {
    (void)arg;
    net_task = xTaskGetCurrentTaskHandle();
    int64_t idle_since_ms = ext_now_ms();
    int64_t idle_retry_ms = 0;
    for (;;) {
        ext_idle_time(&idle_retry_ms);
        fd_set rs, ws;
        FD_ZERO(&rs);
        FD_ZERO(&ws);
        FD_SET(efd, &rs);
        int max = efd;
        int64_t now = ext_now_ms();
        int64_t wait = -1;
        bool lookup[AF_NET_SLOTS] = {0};
        uint32_t gen[AF_NET_SLOTS];
        bool finish[AF_NET_SLOTS] = {0};
        afx_err_t expired[AF_NET_SLOTS] = {0};
        // A socket's fd when select() watches it. An fd closed meanwhile can
        // be another socket's when select() returns.
        int watched[AF_NET_SLOTS];

        bool used = false;
        take();
        for (size_t i = 0; i < AF_NET_SLOTS; i++) {
            af_sock_t *s = &net.socks[i];
            io_t *o = &io[i];
            fd_set *watch = NULL;
            watched[i] = -1;
            used = used || s->state != AF_SOCK_FREE;
            if (af_net_overdue(s, now)) {
                expired[i] = s->state == AF_SOCK_RESOLVING    ? AFX_ERR_NOT_FOUND
                             : s->state == AF_SOCK_CONNECTING ? AFX_ERR_CONNECT_FAILED
                                                              : AFX_ERR_TLS_FAILED;
                // Its OPEN event is then due.
                sooner(&wait, 0);
                continue;
            }
            switch (s->state) {
            case AF_SOCK_RESOLVING:
                sooner(&wait, s->deadline_ms - now);
                if (!o->dns_started && o->retry_ms <= now) {
                    o->dns_started = true;
                    lookup[i] = true;
                    gen[i] = s->gen;
                } else if (!o->dns_started) {
                    sooner(&wait, o->retry_ms - now);
                }
                break;
            case AF_SOCK_CONNECTING:
            case AF_SOCK_HANDSHAKE:
                sooner(&wait, o->step_due ? 0 : s->deadline_ms - now);
                watch = s->state == AF_SOCK_HANDSHAKE && o->want_read ? &rs
                                                                      : &ws;
                break;
            case AF_SOCK_OPEN:
                account(i);
                if (af_net_rx_room(s) && o->retry_ms > now) {
                    sooner(&wait, o->retry_ms - now);
                } else if (af_net_rx_room(s)) {
                    watch = &rs;
                    if (o->tls && mbedtls_ssl_get_bytes_avail(&o->tls->ssl)) {
                        sooner(&wait, 0);
                    }
                }
                if (af_net_tx_pending(s)) {
                    FD_SET(o->fd, &ws);
                    max = o->fd > max ? o->fd : max;
                    watched[i] = o->fd;
                }
                break;
            case AF_SOCK_CLOSING:
                // A lookup in progress is waited for until its deadline. A
                // later result is ignored by gen.
                if (o->dns_started && now < s->deadline_ms) {
                    sooner(&wait, s->deadline_ms - now);
                    break;
                }
                if (!o->linger_ms) {
                    o->linger_ms = now + LINGER_MS;
                }
                if (o->fd >= 0 && af_net_tx_pending(s) && now < o->linger_ms) {
                    watch = &ws;
                    sooner(&wait, o->linger_ms - now);
                } else {
                    finish[i] = true;
                }
                break;
            default:
                break;
            }
            if (watch) {
                FD_SET(o->fd, watch);
                max = o->fd > max ? o->fd : max;
                watched[i] = o->fd;
            }
        }
        bool due = af_net_due(&net);
        if (used) {
            idle_since_ms = now;
        } else if (now - idle_since_ms >= STOP_MS) {
            running = false;
            size_t left = atomic_load(&set_aside);
            give();
            ESP_LOGI(TAG, "Network task stopped, %u bytes set aside",
                     (unsigned)left);
            vTaskDelete(NULL);
        }
        give();
        if (!used) {
            sooner(&wait, idle_since_ms + STOP_MS - now);
        }

        for (size_t i = 0; i < AF_NET_SLOTS; i++) {
            if (finish[i]) {
                release(&io[i]);
                take();
                sock_free(i);
                give();
                // This pass counted the socket as in use, so the next pass
                // checks for the stop.
                sooner(&wait, STOP_MS);
            } else if (expired[i]) {
                ESP_LOGW(TAG, "Socket to %s: %s timed out", io[i].host,
                         expired[i] == AFX_ERR_TLS_FAILED   ? "TLS handshake"
                         : expired[i] == AFX_ERR_NOT_FOUND ? "lookup"
                                                            : "connect");
                end(i, expired[i]);
            } else if (lookup[i]) {
                dns_lookup(i, gen[i]);
            }
        }
        if (due && !atomic_exchange(&posted, true) && !ext_post(deliver, NULL)) {
            atomic_store(&posted, false);
            sooner(&wait, RETRY_MS);
        }

        struct timeval tv = {.tv_sec = wait / 1000, .tv_usec = (wait % 1000) * 1000};
        if (select(max + 1, &rs, &ws, NULL, wait < 0 ? NULL : &tv) < 0) {
            continue;
        }
        if (FD_ISSET(efd, &rs)) {
            uint64_t v;
            read(efd, &v, sizeof(v));
        }
        dns_result_t r;
        while (xQueueReceive(dns_results, &r, 0) == pdTRUE) {
            dns_done(&r);
        }
        for (size_t i = 0; i < AF_NET_SLOTS; i++) {
            io_t *o = &io[i];
            take();
            af_sock_state_t state = net.socks[i].state;
            bool same = o->fd >= 0 && o->fd == watched[i];
            bool readable = same && FD_ISSET(o->fd, &rs);
            bool writable = same && FD_ISSET(o->fd, &ws);
            bool buffered = state == AF_SOCK_OPEN && o->tls &&
                            af_net_rx_room(&net.socks[i]) &&
                            o->retry_ms <= ext_now_ms() &&
                            mbedtls_ssl_get_bytes_avail(&o->tls->ssl);
            give();
            if (state == AF_SOCK_CONNECTING && writable) {
                int err = 0;
                socklen_t len = sizeof(err);
                getsockopt(o->fd, SOL_SOCKET, SO_ERROR, &err, &len);
                if (err == 0) {
                    connected(i, AF_SOCK_CONNECTING);
                } else {
                    end(i, AFX_ERR_CONNECT_FAILED);
                }
            } else if (state == AF_SOCK_HANDSHAKE &&
                       (readable || writable || o->step_due)) {
                handshake(i);
            } else if (state == AF_SOCK_OPEN || state == AF_SOCK_CLOSING) {
                if (writable) {
                    transmit(i);
                }
                if (state == AF_SOCK_OPEN && o->fd >= 0 && (readable || buffered)) {
                    receive(i);
                }
            }
        }
    }
}

// Creates what the network task and the extension task share. Each part is
// tried again at the next open until it has been created.
static bool net_init(void) {
    if (!lock) {
        lock = xSemaphoreCreateMutex();
        for (size_t i = 0; i < AF_NET_SLOTS; i++) {
            io[i].fd = -1;
        }
    }
    if (!dns_results) {
        dns_results = xQueueCreate(DNS_RESULTS, sizeof(dns_result_t));
        mbedtls_platform_set_calloc_free(tls_calloc, tls_mem_free);
    }
    if (!efd_registered) {
        const esp_vfs_eventfd_config_t cfg = {.max_fds = 1};
        efd_registered = esp_vfs_eventfd_register(&cfg) == ESP_OK;
    }
    if (efd_registered && efd < 0) {
        efd = eventfd(0, 0);
    }
    return lock && dns_results && efd >= 0;
}

// Starts the network task unless it runs. Under lock.
static bool task_start(void) {
    if (running) {
        return true;
    }
    if (!net_reserve(TASK_STACK)) {
        return false;
    }
    running = xTaskCreate(task, "ext_net", TASK_STACK, NULL, TASK_PRIORITY,
                          NULL) == pdPASS;
    net_unreserve(TASK_STACK);
    if (!running) {
        ESP_LOGE(TAG, "The network task didn't start");
    }
    return running;
}

// ---------------------------------------------------------------------------
// The extension task
// ---------------------------------------------------------------------------

// Passes the next event due to its module.
static void deliver(void *arg) {
    (void)arg;
    atomic_store(&posted, false);
    af_net_event_t e = {0};
    ext_module_t *m = NULL;
    af_mod_fn_t fn = {0};
    int32_t handle = 0;
    take();
    bool got = af_net_event(&net, &e);
    if (got) {
        m = ext_module_by_id(e.sock->module);
        fn = e.sock->fn;
        handle = e.sock->handle;
        size_t i = (size_t)(e.sock - net.socks);
        if (e.last) {
            sock_free(i);
        } else {
            settle(i, e.sock->rx_held);
        }
    }
    give();
    if (m) {
        if (e.last) {
            m->mod.sockets--;
        }
        uint32_t len = e.piece ? e.piece->len : 0;
        uint32_t argv[7] = {fn.fn, fn.ctx, (uint32_t)handle, (uint32_t)e.event,
                            (uint32_t)e.status, 0, len};
        ext_call(m, EXT_CALL_SOCKET, argv, e.piece ? e.piece->data : NULL,
                 len, 5);
    }
    if (got) {
        free(e.piece);
        kick();
    }
}

// The error for a handle that doesn't identify an open socket of the
// module.
static afx_err_t gone(const ext_module_t *m, int32_t handle) {
    return handle > 0 && handle <= m->mod.sockets_issued ? AFX_ERR_CLOSED
                                                        : AFX_ERR_INVALID_HANDLE;
}

static int32_t open_socket(wasm_exec_env_t env, af_sock_kind_t kind,
                           const char *host, uint32_t port, const char *ca_pem,
                           uint32_t fn, uint32_t ctx, uint32_t socket_out) {
    ext_module_t *m = ext_module(env);
    int32_t *out = ext_ptr(m, socket_out, sizeof(*out));
    if (!out) {
        return AFX_ERR_OUT_OF_RANGE;
    }
    if (!net_init()) {
        return AFX_ERR_NO_MEMORY;
    }
    // The socket keeps hold set aside, and a TLS socket the memory of its
    // handshake: its peak and the CA certificates it parses, about the size
    // of their PEM. A TLS open that can't have it fails here, before any
    // network traffic. The copies are allocated here.
    size_t hold = kind == AF_SOCK_UDP   ? HOLD_UDP
                  : kind == AF_SOCK_TCP ? HOLD_LWIP_TCP + HOLD_PIECE
                                        : HOLD_LWIP_TCP;
    hold += COST_LWIP_SOCKET;
    size_t handshake = kind == AF_SOCK_TLS ? COST_TLS + strlen(ca_pem) : 0;
    size_t copies = AF_NET_TX_MAX + strlen(host) + 1 + (ca_pem ? strlen(ca_pem) + 1 : 0);
    // The lock is held until the socket is open or its memory is returned, so
    // the network task doesn't count part of an open when it stops.
    take();
    afx_err_t err = af_net_limit(&net, kind);
    if (err == AFX_OK && !net_reserve(hold + handshake + copies)) {
        err = AFX_ERR_NO_MEMORY;
    }
    if (err != AFX_OK) {
        give();
        return err;
    }
    uint8_t *tx = malloc(AF_NET_TX_MAX);
    char *h = strdup(host);
    char *ca = ca_pem ? strdup(ca_pem) : NULL;
    net_unreserve(copies);
    err = AFX_ERR_NO_MEMORY;
    af_sock_t *s;
    int32_t handle = m->mod.sockets_issued + 1;
    if (tx && h && (ca || !ca_pem) && task_start()) {
        err = af_net_open(&net, m->id, handle, kind, (af_mod_fn_t){fn, ctx},
                          tx, &s);
    }
    if (err == AFX_OK) {
        af_net_wait(s, ext_now_ms() + RESOLVE_MS);
        // release() returns the handshake's memory on every way the socket
        // ends.
        io[s - net.socks] = (io_t){.fd = -1, .host = h, .ca_pem = ca,
                                   .port = (uint16_t)port,
                                   .tls_budget = handshake,
                                   .tls_set_aside = handshake};
        reserved_by[s - net.socks] = hold;
    } else {
        net_unreserve(hold + handshake);
    }
    give();
    if (err != AFX_OK) {
        free(tx);
        free(h);
        free(ca);
        return err;
    }
    m->mod.sockets_issued = handle;
    m->mod.sockets++;
    memcpy(out, &handle, sizeof(handle));
    kick();
    return AFX_OK;
}

static int32_t native_tcp_connect(wasm_exec_env_t env, const char *host,
                                  uint32_t port, uint32_t fn, uint32_t ctx,
                                  uint32_t socket) {
    return open_socket(env, AF_SOCK_TCP, host, port, NULL, fn, ctx, socket);
}

static int32_t native_tls_connect(wasm_exec_env_t env, const char *host,
                                  uint32_t port, const char *ca_pem,
                                  uint32_t fn, uint32_t ctx, uint32_t socket) {
    return open_socket(env, AF_SOCK_TLS, host, port, ca_pem, fn, ctx, socket);
}

static int32_t native_udp_open(wasm_exec_env_t env, const char *host,
                               uint32_t port, uint32_t fn, uint32_t ctx,
                               uint32_t socket) {
    return open_socket(env, AF_SOCK_UDP, host, port, NULL, fn, ctx, socket);
}

static int32_t native_socket_send(wasm_exec_env_t env, int32_t socket,
                                  uint32_t data, uint32_t len,
                                  uint32_t sent_out) {
    ext_module_t *m = ext_module(env);
    const uint8_t *p = ext_ptr(m, data, len);
    uint32_t *sent_p = p ? ext_ptr(m, sent_out, sizeof(*sent_p)) : NULL;
    if (!sent_p) {
        return AFX_ERR_OUT_OF_RANGE;
    }
    uint32_t sent = 0;
    afx_err_t err = gone(m, socket);
    if (lock) {
        take();
        af_sock_t *s = af_net_find(&net, m->id, socket);
        if (s) {
            err = af_net_send(s, p, len, &sent);
        }
        give();
    }
    memcpy(sent_p, &sent, sizeof(sent));
    if (err == AFX_OK) {
        kick();
    }
    return err;
}

static int32_t native_socket_close(wasm_exec_env_t env, int32_t socket) {
    ext_module_t *m = ext_module(env);
    if (!lock) {
        return gone(m, socket);
    }
    take();
    af_sock_t *s = af_net_find(&net, m->id, socket);
    bool ended = s && s->state == AF_SOCK_ENDED;
    if (ended) {
        sock_free((size_t)(s - net.socks));
    } else if (s) {
        settle((size_t)(s - net.socks), 0);
        af_net_close(s);
    }
    give();
    if (!s) {
        return gone(m, socket);
    }
    m->mod.sockets--;
    kick();
    return ended ? AFX_ERR_CLOSED : AFX_OK;
}

static void net_stop(ext_module_t *m) {
    if (!lock) {
        return;
    }
    take();
    for (size_t i = 0; i < AF_NET_SLOTS; i++) {
        af_sock_t *s = &net.socks[i];
        if (s->module != m->id) {
            continue;
        }
        if (s->state == AF_SOCK_ENDED) {
            sock_free(i);
        } else if (s->state != AF_SOCK_FREE && s->state != AF_SOCK_CLOSING) {
            settle(i, 0);
            af_net_close(s);
        }
    }
    give();
    kick();
}

static NativeSymbol natives[] = {
    {"afx_tcp_connect", native_tcp_connect, "($iiii)i", NULL},
    {"afx_tls_connect", native_tls_connect, "($i$iii)i", NULL},
    {"afx_udp_open", native_udp_open, "($iiii)i", NULL},
    {"afx_socket_send", native_socket_send, "(iiii)i", NULL},
    {"afx_socket_close", native_socket_close, "(i)i", NULL},
};

const ext_api_t ext_api_net = {
    .natives = natives,
    .count = sizeof(natives) / sizeof(natives[0]),
    .stop = net_stop,
};
