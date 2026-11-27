// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The sockets every extension shares: the limits, the handles, each socket's
// send buffer and the events and data waiting for its module. It doesn't
// depend on ESP-IDF or WAMR. Its caller serialises every call.

#ifndef AF_NET_H
#define AF_NET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "airfrog_ext.h"
#include "module.h"

// The most sockets, and TLS connections, extensions have open at once. A
// socket the module has closed doesn't count.
#define AF_NET_SOCKETS 17u
#define AF_NET_TLS 2u

// A socket the module has closed keeps its slot until the network task has
// finished with it.
#define AF_NET_SLOTS (2u * AF_NET_SOCKETS)

// A socket's send buffer holds one UDP datagram, or that much of a TCP
// stream.
#define AF_NET_TX_MAX AFX_UDP_DATAGRAM_MAX

// UDP doesn't have flow control. A datagram that would use the memory of
// the datagrams waiting for the module over this is dropped.
#define AF_NET_UDP_HELD_MAX AFX_TRANSFER_MAX

typedef enum af_sock_kind {
    AF_SOCK_TCP,
    AF_SOCK_TLS,
    AF_SOCK_UDP,
} af_sock_kind_t;

typedef enum af_sock_state {
    AF_SOCK_FREE,
    AF_SOCK_RESOLVING,
    AF_SOCK_CONNECTING,
    AF_SOCK_HANDSHAKE,
    AF_SOCK_OPEN,
    // Failed to open, or closed by the peer. Its events wait for the module.
    AF_SOCK_ENDED,
    // Closed by the module. The network task sends what is left of the send
    // buffer, then frees it.
    AF_SOCK_CLOSING,
} af_sock_state_t;

// Data received, waiting for the module.
typedef struct af_piece {
    struct af_piece *next;
    uint32_t len;
    uint8_t data[];
} af_piece_t;

// A piece's memory besides its data: its header and the heap's.
#define AF_NET_PIECE_COST (sizeof(af_piece_t) + 16u)

typedef struct af_sock {
    af_sock_state_t state;
    af_sock_kind_t kind;
    // Changes at each open, so a result for an earlier use is ignored.
    uint32_t gen;
    // When the step of the open in progress fails, set with af_net_wait().
    int64_t deadline_ms;
    uint32_t module;
    int32_t handle;
    af_mod_fn_t fn;
    // AF_NET_TX_MAX bytes from malloc(). For UDP it holds one datagram when
    // tx_datagram is set.
    uint8_t *tx;
    uint32_t tx_len;
    bool tx_datagram;
    // af_net_send() didn't accept everything.
    bool writable_wanted;
    // Events due to the module.
    bool open_due;
    afx_err_t open_status;
    bool writable_due;
    bool closed_due;
    af_piece_t *rx;
    af_piece_t *rx_last;
    // The memory of the pieces in rx.
    uint32_t rx_held;
} af_sock_t;

typedef struct af_net {
    af_sock_t socks[AF_NET_SLOTS];
    // Where af_net_event() looks first.
    size_t next;
} af_net_t;

typedef struct af_net_event {
    af_sock_t *sock;
    afx_socket_event_t event;
    afx_err_t status;
    // AFX_SOCKET_DATA's data. The caller frees it.
    af_piece_t *piece;
    // The socket's last event. The caller frees the socket with
    // af_net_free().
    bool last;
} af_net_event_t;

// Returns AFX_ERR_LIMIT when no socket, or for TLS no TLS socket, is free.
afx_err_t af_net_limit(const af_net_t *n, af_sock_kind_t kind);

// Allocates a free slot for the module, in state AF_SOCK_RESOLVING with send
// buffer tx. Returns AFX_ERR_LIMIT when no socket, or for TLS no TLS socket,
// is free, or every slot is in use.
afx_err_t af_net_open(af_net_t *n, uint32_t module, int32_t handle,
                      af_sock_kind_t kind, af_mod_fn_t fn, uint8_t *tx,
                      af_sock_t **sock);

// The module's socket with that handle that it hasn't closed and hasn't been
// reported as ended, or NULL.
af_sock_t *af_net_find(af_net_t *n, uint32_t module, int32_t handle);

// afx_socket_send(): copies data into the send buffer.
afx_err_t af_net_send(af_sock_t *s, const uint8_t *data, uint32_t len,
                      uint32_t *sent);

// Removes n bytes from the start of the send buffer, or its datagram, once
// they are sent. AFX_SOCKET_WRITABLE is due when the buffer is empty and
// af_net_send() didn't accept everything.
void af_net_sent(af_sock_t *s, uint32_t n);

// Whether there is send buffer data for the network task to send.
bool af_net_tx_pending(const af_sock_t *s);

// Whether the network task reads the socket. A TCP or TLS socket is read
// only while none of its data waits for the module.
bool af_net_rx_room(const af_sock_t *s);

// Queues data received for the module. Returns false, without taking it,
// for a UDP datagram that doesn't fit AF_NET_UDP_HELD_MAX.
bool af_net_rx_add(af_sock_t *s, af_piece_t *p);

// The step of the open in progress, the lookup, the connect or the TLS
// handshake, fails at deadline_ms.
void af_net_wait(af_sock_t *s, int64_t deadline_ms);
// Whether the socket is still opening at its deadline. Its caller then ends
// it with af_net_end(), so its slot is freed when its OPEN event is passed
// on.
bool af_net_overdue(const af_sock_t *s, int64_t now_ms);
// The socket has connected.
void af_net_opened(af_sock_t *s);

// The socket has failed to open with status, or has been closed by the
// peer.
void af_net_end(af_sock_t *s, afx_err_t status);

// afx_socket_close(), or the module has stopped. Drops the socket's events.
void af_net_close(af_sock_t *s);

// Frees the send buffer and the data received, and the socket.
void af_net_free(af_sock_t *s);

// Whether an event is due to a module.
bool af_net_due(const af_net_t *n);

// Removes the next event due, from each socket in turn. Returns false when
// none is due.
bool af_net_event(af_net_t *n, af_net_event_t *e);

#endif
