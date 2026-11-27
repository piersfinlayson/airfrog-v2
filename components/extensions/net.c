// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

#include "net.h"

#include <stdlib.h>
#include <string.h>

afx_err_t af_net_limit(const af_net_t *n, af_sock_kind_t kind) {
    unsigned used = 0;
    unsigned tls = 0;
    for (size_t i = 0; i < AF_NET_SLOTS; i++) {
        const af_sock_t *s = &n->socks[i];
        bool held = s->state != AF_SOCK_FREE && s->state != AF_SOCK_CLOSING;
        used += held;
        tls += held && s->kind == AF_SOCK_TLS;
    }
    return used >= AF_NET_SOCKETS || (kind == AF_SOCK_TLS && tls >= AF_NET_TLS)
               ? AFX_ERR_LIMIT
               : AFX_OK;
}

afx_err_t af_net_open(af_net_t *n, uint32_t module, int32_t handle,
                      af_sock_kind_t kind, af_mod_fn_t fn, uint8_t *tx,
                      af_sock_t **sock) {
    afx_err_t err = af_net_limit(n, kind);
    if (err != AFX_OK) {
        return err;
    }
    af_sock_t *free_sock = NULL;
    for (size_t i = AF_NET_SLOTS; i-- > 0;) {
        if (n->socks[i].state == AF_SOCK_FREE) {
            free_sock = &n->socks[i];
        }
    }
    if (!free_sock) {
        return AFX_ERR_LIMIT;
    }
    uint32_t gen = free_sock->gen + 1;
    memset(free_sock, 0, sizeof(*free_sock));
    free_sock->state = AF_SOCK_RESOLVING;
    free_sock->kind = kind;
    free_sock->gen = gen;
    free_sock->module = module;
    free_sock->handle = handle;
    free_sock->fn = fn;
    free_sock->tx = tx;
    *sock = free_sock;
    return AFX_OK;
}

af_sock_t *af_net_find(af_net_t *n, uint32_t module, int32_t handle) {
    for (size_t i = 0; i < AF_NET_SLOTS; i++) {
        af_sock_t *s = &n->socks[i];
        if (s->state != AF_SOCK_FREE && s->state != AF_SOCK_CLOSING &&
            s->module == module && s->handle == handle) {
            return s;
        }
    }
    return NULL;
}

afx_err_t af_net_send(af_sock_t *s, const uint8_t *data, uint32_t len,
                      uint32_t *sent) {
    *sent = 0;
    if (s->state == AF_SOCK_ENDED) {
        return AFX_ERR_CLOSED;
    }
    if (s->state != AF_SOCK_OPEN) {
        return AFX_ERR_NOT_NOW;
    }
    if (s->kind == AF_SOCK_UDP) {
        if (len > AFX_UDP_DATAGRAM_MAX) {
            return AFX_ERR_OUT_OF_RANGE;
        }
        if (s->tx_datagram) {
            s->writable_wanted = true;
            return AFX_ERR_AGAIN;
        }
        memcpy(s->tx, data, len);
        s->tx_len = len;
        s->tx_datagram = true;
        *sent = len;
        return AFX_OK;
    }
    uint32_t room = AF_NET_TX_MAX - s->tx_len;
    if (len && !room) {
        s->writable_wanted = true;
        return AFX_ERR_AGAIN;
    }
    uint32_t n = len < room ? len : room;
    memcpy(s->tx + s->tx_len, data, n);
    s->tx_len += n;
    s->writable_wanted = s->writable_wanted || n < len;
    *sent = n;
    return AFX_OK;
}

void af_net_sent(af_sock_t *s, uint32_t n) {
    if (s->kind == AF_SOCK_UDP) {
        s->tx_datagram = false;
        s->tx_len = 0;
    } else {
        memmove(s->tx, s->tx + n, s->tx_len - n);
        s->tx_len -= n;
    }
    if (!af_net_tx_pending(s) && s->writable_wanted &&
        s->state == AF_SOCK_OPEN) {
        s->writable_wanted = false;
        s->writable_due = true;
    }
}

bool af_net_tx_pending(const af_sock_t *s) {
    return s->kind == AF_SOCK_UDP ? s->tx_datagram : s->tx_len > 0;
}

bool af_net_rx_room(const af_sock_t *s) {
    return s->kind == AF_SOCK_UDP || s->rx_held == 0;
}

bool af_net_rx_add(af_sock_t *s, af_piece_t *p) {
    uint32_t cost = p->len + AF_NET_PIECE_COST;
    if (s->kind == AF_SOCK_UDP && s->rx_held + cost > AF_NET_UDP_HELD_MAX) {
        return false;
    }
    p->next = NULL;
    if (s->rx_last) {
        s->rx_last->next = p;
    } else {
        s->rx = p;
    }
    s->rx_last = p;
    s->rx_held += cost;
    return true;
}

void af_net_wait(af_sock_t *s, int64_t deadline_ms) {
    s->deadline_ms = deadline_ms;
}

bool af_net_overdue(const af_sock_t *s, int64_t now_ms) {
    bool opening = s->state == AF_SOCK_RESOLVING ||
                   s->state == AF_SOCK_CONNECTING ||
                   s->state == AF_SOCK_HANDSHAKE;
    return opening && now_ms >= s->deadline_ms;
}

void af_net_opened(af_sock_t *s) {
    s->state = AF_SOCK_OPEN;
    s->open_due = true;
    s->open_status = AFX_OK;
}

void af_net_end(af_sock_t *s, afx_err_t status) {
    if (s->state == AF_SOCK_OPEN) {
        s->closed_due = true;
    } else {
        s->open_due = true;
        s->open_status = status;
    }
    s->state = AF_SOCK_ENDED;
    s->writable_due = false;
}

static void drop_rx(af_sock_t *s) {
    while (s->rx) {
        af_piece_t *p = s->rx;
        s->rx = p->next;
        free(p);
    }
    s->rx_last = NULL;
    s->rx_held = 0;
}

void af_net_close(af_sock_t *s) {
    drop_rx(s);
    s->state = AF_SOCK_CLOSING;
    s->module = 0;
    s->open_due = false;
    s->writable_due = false;
    s->closed_due = false;
}

void af_net_free(af_sock_t *s) {
    drop_rx(s);
    free(s->tx);
    uint32_t gen = s->gen;
    memset(s, 0, sizeof(*s));
    s->gen = gen;
}

static bool sock_due(const af_sock_t *s) {
    return s->open_due || s->rx || s->writable_due || s->closed_due;
}

bool af_net_due(const af_net_t *n) {
    for (size_t i = 0; i < AF_NET_SLOTS; i++) {
        if (sock_due(&n->socks[i])) {
            return true;
        }
    }
    return false;
}

bool af_net_event(af_net_t *n, af_net_event_t *e) {
    for (size_t k = 0; k < AF_NET_SLOTS; k++) {
        size_t i = (n->next + k) % AF_NET_SLOTS;
        af_sock_t *s = &n->socks[i];
        if (!sock_due(s)) {
            continue;
        }
        n->next = (i + 1) % AF_NET_SLOTS;
        *e = (af_net_event_t){.sock = s};
        if (s->open_due) {
            s->open_due = false;
            e->event = AFX_SOCKET_OPEN;
            e->status = s->open_status;
            e->last = s->open_status != AFX_OK;
        } else if (s->rx) {
            e->event = AFX_SOCKET_DATA;
            e->piece = s->rx;
            s->rx = e->piece->next;
            if (!s->rx) {
                s->rx_last = NULL;
            }
            s->rx_held -= e->piece->len + AF_NET_PIECE_COST;
        } else if (s->writable_due) {
            s->writable_due = false;
            e->event = AFX_SOCKET_WRITABLE;
        } else {
            s->closed_due = false;
            e->event = AFX_SOCKET_CLOSED;
            e->status = AFX_ERR_CLOSED;
            e->last = true;
        }
        return true;
    }
    return false;
}
