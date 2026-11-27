// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Host tests of components/extensions/net.c: the extensions' sockets, their
// limits, send buffers, received data and events.

#include <stdlib.h>
#include <string.h>

#include "airfrog_ext.h"
#include "check.h"
#include "net.h"

int failures;
int checks;
const char *current;

static af_net_t n;

static void reset(void) {
    for (size_t i = 0; i < AF_NET_SLOTS; i++) {
        if (n.socks[i].state != AF_SOCK_FREE) {
            af_net_free(&n.socks[i]);
        }
    }
    n.next = 0;
}

static af_sock_t *open_sock(uint32_t module, int32_t handle,
                            af_sock_kind_t kind) {
    af_sock_t *s = NULL;
    afx_err_t err = af_net_open(&n, module, handle, kind, (af_mod_fn_t){1, 2},
                                malloc(AF_NET_TX_MAX), &s);
    return err == AFX_OK ? s : NULL;
}

static af_piece_t *piece(uint32_t len, uint8_t fill) {
    af_piece_t *p = malloc(sizeof(*p) + len);
    p->len = len;
    memset(p->data, fill, len);
    return p;
}

static void test_limits(void) {
    reset();
    for (int32_t h = 1; h <= (int32_t)AF_NET_TLS; h++) {
        CHECK(open_sock(1, h, AF_SOCK_TLS) != NULL);
    }
    af_sock_t *s;
    uint8_t *tx = malloc(AF_NET_TX_MAX);
    CHECK(af_net_open(&n, 2, 1, AF_SOCK_TLS, (af_mod_fn_t){0, 0}, tx, &s) ==
          AFX_ERR_LIMIT);
    for (int32_t h = AF_NET_TLS + 1; h <= (int32_t)AF_NET_SOCKETS; h++) {
        CHECK(open_sock(2, h, h % 2 ? AF_SOCK_TCP : AF_SOCK_UDP) != NULL);
    }
    CHECK(af_net_open(&n, 3, 1, AF_SOCK_TCP, (af_mod_fn_t){0, 0}, tx, &s) ==
          AFX_ERR_LIMIT);
    // A socket the module has closed doesn't count, although the network
    // task keeps its slot until it has finished with it.
    af_net_close(af_net_find(&n, 1, 1));
    CHECK(af_net_find(&n, 1, 1) == NULL);
    s = open_sock(3, 1, AF_SOCK_TLS);
    CHECK(s == &n.socks[AF_NET_SOCKETS] && s->state == AF_SOCK_RESOLVING);
    for (int32_t h = 2; h <= (int32_t)(AF_NET_SLOTS - AF_NET_SOCKETS); h++) {
        af_net_close(af_net_find(&n, 3, h - 1));
        CHECK(open_sock(3, h, AF_SOCK_TLS) != NULL);
    }
    // Every slot is in use.
    af_net_close(af_net_find(&n, 2, AF_NET_TLS + 1));
    CHECK(af_net_open(&n, 4, 1, AF_SOCK_TCP, (af_mod_fn_t){0, 0}, tx, &s) ==
          AFX_ERR_LIMIT);
    af_net_free(&n.socks[0]);
    CHECK(af_net_open(&n, 4, 1, AF_SOCK_TCP, (af_mod_fn_t){0, 0}, tx, &s) ==
          AFX_OK);
    CHECK(s == &n.socks[0] && s->gen == 2 && s->state == AF_SOCK_RESOLVING);
    reset();
}

static void test_find(void) {
    reset();
    af_sock_t *a = open_sock(1, 1, AF_SOCK_TCP);
    af_sock_t *b = open_sock(2, 1, AF_SOCK_TCP);
    CHECK(af_net_find(&n, 1, 1) == a);
    CHECK(af_net_find(&n, 2, 1) == b);
    CHECK(af_net_find(&n, 1, 2) == NULL);
    // A socket that has ended stays until its module is told.
    af_net_opened(a);
    af_net_end(a, AFX_ERR_CLOSED);
    CHECK(af_net_find(&n, 1, 1) == a);
    reset();
}

static void test_send_tcp(void) {
    reset();
    af_sock_t *s = open_sock(1, 1, AF_SOCK_TCP);
    uint8_t data[AF_NET_TX_MAX + 100];
    for (size_t i = 0; i < sizeof(data); i++) {
        data[i] = (uint8_t)i;
    }
    uint32_t sent = 99;
    CHECK(af_net_send(s, data, 10, &sent) == AFX_ERR_NOT_NOW && sent == 0);
    s->state = AF_SOCK_CONNECTING;
    CHECK(af_net_send(s, data, 10, &sent) == AFX_ERR_NOT_NOW);
    af_net_opened(s);
    CHECK(af_net_send(s, data, 0, &sent) == AFX_OK && sent == 0);
    CHECK(!af_net_tx_pending(s));
    CHECK(af_net_send(s, data, 100, &sent) == AFX_OK && sent == 100);
    CHECK(!s->writable_wanted);
    CHECK(af_net_send(s, data + 100, AF_NET_TX_MAX, &sent) == AFX_OK &&
          sent == AF_NET_TX_MAX - 100);
    CHECK(s->writable_wanted && memcmp(s->tx, data, AF_NET_TX_MAX) == 0);
    CHECK(af_net_send(s, data, 1, &sent) == AFX_ERR_AGAIN && sent == 0);
    // Part sent: not writable until the buffer is empty.
    af_net_sent(s, 40);
    CHECK(s->tx_len == AF_NET_TX_MAX - 40 && s->tx[0] == 40 && !s->writable_due);
    af_net_sent(s, AF_NET_TX_MAX - 40);
    CHECK(s->writable_due && !s->writable_wanted && !af_net_tx_pending(s));
    af_net_event_t e;
    CHECK(af_net_event(&n, &e) && e.event == AFX_SOCKET_OPEN && e.status == AFX_OK && !e.last);
    CHECK(af_net_event(&n, &e) && e.event == AFX_SOCKET_WRITABLE && e.sock == s);
    CHECK(!af_net_event(&n, &e));
    // Sent without filling the buffer: no WRITABLE.
    CHECK(af_net_send(s, data, 5, &sent) == AFX_OK);
    af_net_sent(s, 5);
    CHECK(!af_net_due(&n));
    af_net_end(s, AFX_ERR_CLOSED);
    CHECK(af_net_send(s, data, 5, &sent) == AFX_ERR_CLOSED);
    reset();
}

static void test_send_udp(void) {
    reset();
    af_sock_t *s = open_sock(1, 1, AF_SOCK_UDP);
    af_net_opened(s);
    uint8_t data[AFX_UDP_DATAGRAM_MAX + 1] = {0};
    uint32_t sent;
    CHECK(af_net_send(s, data, AFX_UDP_DATAGRAM_MAX + 1, &sent) ==
          AFX_ERR_OUT_OF_RANGE);
    CHECK(af_net_send(s, data, 0, &sent) == AFX_OK && sent == 0);
    CHECK(af_net_tx_pending(s));
    CHECK(af_net_send(s, data, 1, &sent) == AFX_ERR_AGAIN);
    af_net_sent(s, 0);
    CHECK(!af_net_tx_pending(s) && s->writable_due);
    CHECK(af_net_send(s, data, AFX_UDP_DATAGRAM_MAX, &sent) == AFX_OK &&
          sent == AFX_UDP_DATAGRAM_MAX && s->tx_len == AFX_UDP_DATAGRAM_MAX);
    reset();
}

static void test_receive(void) {
    reset();
    af_sock_t *t = open_sock(1, 1, AF_SOCK_TCP);
    af_net_opened(t);
    CHECK(af_net_rx_room(t));
    CHECK(af_net_rx_add(t, piece(AFX_TRANSFER_MAX, 1)));
    CHECK(!af_net_rx_room(t));

    af_sock_t *u = open_sock(1, 2, AF_SOCK_UDP);
    af_net_opened(u);
    uint32_t held = 0;
    uint32_t cost = AFX_UDP_DATAGRAM_MAX + AF_NET_PIECE_COST;
    while (held + cost <= AF_NET_UDP_HELD_MAX) {
        CHECK(af_net_rx_room(u) && af_net_rx_add(u, piece(AFX_UDP_DATAGRAM_MAX, 2)));
        held += cost;
    }
    af_piece_t *p = piece(AFX_UDP_DATAGRAM_MAX, 3);
    CHECK(af_net_rx_room(u) && !af_net_rx_add(u, p));
    free(p);
    CHECK(af_net_rx_add(u, piece(AF_NET_UDP_HELD_MAX - held - AF_NET_PIECE_COST, 4)));

    // Each socket in turn, OPEN first.
    af_net_event_t e;
    CHECK(af_net_event(&n, &e) && e.sock == t && e.event == AFX_SOCKET_OPEN);
    CHECK(af_net_event(&n, &e) && e.sock == u && e.event == AFX_SOCKET_OPEN);
    CHECK(af_net_event(&n, &e) && e.sock == t && e.event == AFX_SOCKET_DATA &&
          e.piece->len == AFX_TRANSFER_MAX);
    free(e.piece);
    CHECK(af_net_rx_room(t));
    CHECK(af_net_event(&n, &e) && e.sock == u && e.event == AFX_SOCKET_DATA &&
          e.piece->data[0] == 2);
    free(e.piece);

    // Closed by the peer: CLOSED after the data.
    CHECK(af_net_rx_add(t, piece(10, 5)));
    af_net_end(t, AFX_ERR_CLOSED);
    CHECK(af_net_event(&n, &e) && e.sock == t && e.event == AFX_SOCKET_DATA &&
          !e.last);
    free(e.piece);
    while (af_net_event(&n, &e) && e.sock == u) {
        free(e.piece);
    }
    CHECK(e.sock == t && e.event == AFX_SOCKET_CLOSED &&
          e.status == AFX_ERR_CLOSED && e.last);
    while (af_net_event(&n, &e)) {
        CHECK(e.sock == u && e.event == AFX_SOCKET_DATA);
        free(e.piece);
    }
    CHECK(u->rx_held == 0);
    reset();
}

static void test_failed(void) {
    reset();
    af_sock_t *s = open_sock(1, 1, AF_SOCK_TLS);
    s->state = AF_SOCK_HANDSHAKE;
    af_net_end(s, AFX_ERR_TLS_FAILED);
    af_net_event_t e;
    CHECK(af_net_event(&n, &e) && e.event == AFX_SOCKET_OPEN &&
          e.status == AFX_ERR_TLS_FAILED && e.last);
    CHECK(!af_net_event(&n, &e));
    reset();
}

static void test_close(void) {
    reset();
    af_sock_t *s = open_sock(1, 1, AF_SOCK_TCP);
    af_net_opened(s);
    uint32_t sent;
    CHECK(af_net_send(s, (const uint8_t *)"abc", 3, &sent) == AFX_OK);
    CHECK(af_net_rx_add(s, piece(10, 1)));
    af_net_close(s);
    // Its events are dropped. The data it has to send is kept.
    CHECK(!af_net_due(&n) && s->rx == NULL && s->rx_held == 0);
    CHECK(s->state == AF_SOCK_CLOSING && af_net_tx_pending(s));
    af_net_sent(s, 3);
    CHECK(!af_net_due(&n));
    reset();
}

// A TLS socket still opening at its deadline ends, and its slot is freed
// once its OPEN event is passed on, so further TLS sockets can open.
static void test_deadline(void) {
    reset();
    af_sock_t *a = open_sock(1, 1, AF_SOCK_TLS);
    af_sock_t *b = open_sock(1, 2, AF_SOCK_TLS);
    af_net_wait(a, 1000);
    af_net_wait(b, 1000);
    CHECK(af_net_limit(&n, AF_SOCK_TLS) == AFX_ERR_LIMIT);
    CHECK(!af_net_overdue(a, 999) && af_net_overdue(a, 1000));
    b->state = AF_SOCK_CONNECTING;
    af_net_wait(b, 2000);
    CHECK(!af_net_overdue(b, 1999) && af_net_overdue(b, 2000));
    b->state = AF_SOCK_HANDSHAKE;
    CHECK(af_net_overdue(b, 2000));
    for (af_sock_t *s = a; s; s = s == a ? b : NULL) {
        af_net_end(s, AFX_ERR_NOT_FOUND);
        CHECK(!af_net_overdue(s, 3000));
    }
    af_net_event_t e;
    for (int i = 0; i < 2; i++) {
        CHECK(af_net_event(&n, &e) && e.event == AFX_SOCKET_OPEN &&
              e.status == AFX_ERR_NOT_FOUND && e.last);
        af_net_free(e.sock);
    }
    CHECK(af_net_limit(&n, AF_SOCK_TLS) == AFX_OK);
    // Neither an open socket nor one the module has closed is overdue.
    af_sock_t *c = open_sock(1, 3, AF_SOCK_TCP);
    af_sock_t *d = open_sock(1, 4, AF_SOCK_TCP);
    af_net_wait(c, 1000);
    af_net_wait(d, 1000);
    af_net_opened(c);
    af_net_close(d);
    CHECK(!af_net_overdue(c, 5000) && !af_net_overdue(d, 5000));
}

int main(void) {
    RUN(test_limits);
    RUN(test_find);
    RUN(test_send_tcp);
    RUN(test_send_udp);
    RUN(test_receive);
    RUN(test_failed);
    RUN(test_close);
    RUN(test_deadline);
    printf("extensions net: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
