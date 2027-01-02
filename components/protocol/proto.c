// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

#include "proto.h"

#include <stdio.h>
#include <string.h>

#include "sha256.h"

// A failed login blocks the next for 1 s, doubling with each failure in a
// row up to a minute.
#define LOGIN_BLOCK_MS 1000
#define LOGIN_BLOCK_MAX_MS 60000

#define PICOBOOT_CMD_ID 8u
#define PICOBOOT_TRANSFER_LEN 12u
#define PICOBOOT_DIR_IN 0x80u

// An RBCP frame is at least its GROUP and CMD bytes.
#define RBCP_FRAME_MIN 2u

// memcpy's pointers must be valid even when n is 0.
static void copy(void *dst, const void *src, size_t n) {
    if (n > 0) {
        memcpy(dst, src, n);
    }
}

uint16_t af_get16(const uint8_t *p) {
    return (uint16_t)(p[0] | p[1] << 8);
}

void af_put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

uint32_t af_get32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

void af_put32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

size_t af_put_text(uint8_t *p, const char *s) {
    size_t n = strlen(s);
    af_put16(p, (uint16_t)n);
    memcpy(p + 2, s, n);
    return 2 + n;
}

static uint64_t get64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) {
        v = v << 8 | p[i];
    }
    return v;
}

static void put64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

// HMAC-SHA256(key, label ‖ ns ‖ nc)
static void derive(const uint8_t *key, const char *label, const uint8_t *ns,
                   const uint8_t *nc, uint8_t out[AF_SHA256_LEN]) {
    af_hmac_t h;
    af_hmac_init(&h, key, AF_KEY_LEN);
    af_hmac_update(&h, label, strlen(label));
    af_hmac_update(&h, ns, AF_NONCE_LEN);
    af_hmac_update(&h, nc, AF_NONCE_LEN);
    af_hmac_final(&h, out);
}

// HMAC-SHA256(S, direction ‖ bytes 0-15 ‖ payload)
static void message_hmac(const af_conn_t *conn, uint8_t direction,
                         const uint8_t *msg, size_t len,
                         uint8_t out[AF_SHA256_LEN]) {
    af_hmac_t h;
    af_hmac_init(&h, conn->session_key, AF_KEY_LEN);
    af_hmac_update(&h, &direction, 1);
    af_hmac_update(&h, msg, AF_HMAC_OFFSET);
    af_hmac_update(&h, msg + AF_HEADER_LEN, len - AF_HEADER_LEN);
    af_hmac_final(&h, out);
}

static size_t seal(af_conn_t *conn, uint8_t *msg, uint16_t type,
                   uint16_t flags, size_t payload_len) {
    size_t len = AF_HEADER_LEN + payload_len;
    memset(msg, 0, AF_COUNTER_OFFSET);
    af_put16(msg + AF_TYPE_OFFSET, type);
    af_put16(msg + AF_FLAGS_OFFSET, flags);
    put64(msg + AF_COUNTER_OFFSET, ++conn->tx_counter);
    if (conn->tx_signed) {
        message_hmac(conn, AF_DIRECTION_AIRFROG, msg, len,
                     msg + AF_HMAC_OFFSET);
    } else {
        memset(msg + AF_HMAC_OFFSET, 0, AF_SHA256_LEN);
    }
    return len;
}

size_t af_hello_len(const af_core_t *core) {
    return AF_HELLO_HEAD + core->key_count * AF_RELEASE_KEY_LEN + 2u +
           strlen(core->manifest_url);
}

size_t af_hello(af_core_t *core, af_conn_t *conn, af_interface_t interface,
                int64_t now_ms, uint8_t *msg) {
    memset(conn, 0, sizeof(*conn));
    conn->ready = !core->password.set;
    conn->hello_ms = now_ms;

    if (core->password.set) {
        core->random(conn->ns, AF_NONCE_LEN);
    }
    af_hello_payload(core, conn->ns, interface, msg + AF_HEADER_LEN);
    return seal(conn, msg, AF_MSG_HELLO, 0, af_hello_len(core));
}

void af_hello_payload(const af_core_t *core, const uint8_t *ns,
                      af_interface_t interface, uint8_t *p) {
    memset(p, 0, AF_HELLO_HEAD);
    af_put16(p + AF_HELLO_REVISION_OFFSET, AF_REVISION);
    af_put32(p + AF_HELLO_MAX_TRANSFER_OFFSET, AF_MAX_TRANSFER);
    af_put32(p + AF_HELLO_ITERATIONS_OFFSET, AF_ITERATIONS);
    if (core->password.set) {
        af_put16(p + AF_HELLO_FLAGS_OFFSET, AF_HELLO_FLAG_PASSWORD);
        memcpy(p + AF_HELLO_NS_OFFSET, ns, AF_NONCE_LEN);
        memcpy(p + AF_HELLO_SALT_OFFSET, core->password.salt, AF_SALT_LEN);
    }
    af_put16(p + AF_HELLO_INTERFACE_OFFSET, (uint16_t)interface);
    af_put16(p + AF_HELLO_KEY_COUNT_OFFSET, (uint16_t)core->key_count);
    size_t keys = core->key_count * AF_RELEASE_KEY_LEN;
    copy(p + AF_HELLO_HEAD, core->keys, keys);
    af_put_text(p + AF_HELLO_HEAD + keys, core->manifest_url);
}

af_conn_t *af_open(af_core_t *core, af_interface_t interface, int64_t now_ms,
                   uint8_t *msg, size_t *len) {
    for (size_t i = 0; i < AF_MAX_SESSIONS; i++) {
        af_conn_t *conn = &core->conns[i];
        if (!conn->open) {
            *len = af_hello(core, conn, interface, now_ms, msg);
            conn->open = true;
            return conn;
        }
    }
    return NULL;
}

size_t af_index(const af_core_t *core, const af_conn_t *conn) {
    return (size_t)(conn - core->conns);
}

bool af_login_overdue(const af_conn_t *conn, int64_t now_ms) {
    return conn->open && !conn->ready &&
           now_ms - conn->hello_ms >= AF_LOGIN_MS;
}

size_t af_error_payload(uint8_t *buf, af_err_t code, const char *extension) {
    af_put16(buf + AF_ERROR_CODE_OFFSET, (uint16_t)code);
    if (code != AF_ERR_BUSY) {
        return AF_ERROR_HEAD;
    }
    size_t n = extension ? strnlen(extension, AF_EXT_NAME_MAX) : 0;
    af_put16(buf + AF_BUSY_HEAD, (uint16_t)n);
    copy(buf + AF_BUSY_HEAD + 2, extension, n);
    return AF_BUSY_HEAD + 2 + n;
}

bool af_operation_claimed(uint16_t service, uint16_t op) {
    return service != AF_SVC_SWD_MEMORY || op != AF_OP_SWD_MEMORY_READ;
}

static void close_with(af_request_t *req, uint16_t code) {
    req->action = AF_ACT_CLOSE;
    req->close_code = code;
}

static void reply_with(af_request_t *req, uint16_t type, const void *payload,
                       size_t len) {
    req->action = AF_ACT_REPLY;
    req->reply_type = type;
    copy(req->reply, payload, len);
    req->reply_len = len;
}

static void reply_error(af_request_t *req, af_err_t code,
                        const char *extension) {
    req->action = AF_ACT_REPLY;
    req->reply_type = AF_MSG_ERROR;
    req->reply_len = af_error_payload(req->reply, code, extension);
}

static void lock(const af_core_t *core) {
    if (core->lock) {
        core->lock();
    }
}

static void unlock(const af_core_t *core) {
    if (core->unlock) {
        core->unlock();
    }
}

// held(), release(), take() and claimed() run with the lock held.

static bool held(const af_claim_t *c, const void *owner, int64_t now_ms) {
    return c->owner != NULL && c->owner == owner &&
           (c->in_request || now_ms - c->last_reply_ms < AF_CLAIM_MS);
}

static void release(af_claim_t *c) {
    c->owner = NULL;
    c->module = 0;
    c->in_request = false;
    c->number = 0;
}

static void take(af_claim_t *c, const void *owner, uint32_t module) {
    c->owner = owner;
    c->module = module;
    c->number = ++c->count;
}

// Whether a connection or a module holds the claim.
static bool claimed(const af_claim_t *c, int64_t now_ms) {
    return c->module != 0 || held(c, c->owner, now_ms);
}

bool af_claim_held(const af_core_t *core, const void *owner, int64_t now_ms) {
    lock(core);
    bool h = held(&core->claim, owner, now_ms);
    unlock(core);
    return h;
}

void af_claim_release(af_core_t *core, const void *owner) {
    lock(core);
    if (owner && core->claim.owner == owner) {
        release(&core->claim);
    }
    unlock(core);
}

const af_conn_t *af_claim_holder(const af_core_t *core, int64_t now_ms) {
    lock(core);
    const af_claim_t *c = &core->claim;
    const af_conn_t *holder = held(c, c->owner, now_ms) ? c->owner : NULL;
    unlock(core);
    return holder;
}

uint32_t af_claim_number(const af_core_t *core, int64_t now_ms) {
    lock(core);
    const af_claim_t *c = &core->claim;
    uint32_t n = claimed(c, now_ms) ? c->number : 0;
    unlock(core);
    return n;
}

af_err_t af_claim_module(af_core_t *core, uint32_t id, const char *name,
                         int64_t now_ms) {
    af_err_t err = 0;
    // Inside the lock, so a graceful RESTART's check_claim() either finds
    // this claim or has set restarting before it.
    lock(core);
    af_claim_t *c = &core->claim;
    if (core->restarting) {
        err = AF_ERR_RESTARTING;
    } else if (c->module != id) {
        if (claimed(c, now_ms)) {
            err = AF_ERR_BUSY;
        } else {
            release(c);
            take(c, NULL, id);
            snprintf(c->module_name, sizeof(c->module_name), "%s", name);
        }
    }
    unlock(core);
    return err;
}

uint32_t af_claim_module_number(const af_core_t *core, uint32_t id) {
    lock(core);
    uint32_t n = core->claim.module == id ? core->claim.number : 0;
    unlock(core);
    return n;
}

uint32_t af_claim_module_release(af_core_t *core, uint32_t id) {
    lock(core);
    af_claim_t *c = &core->claim;
    uint32_t n = c->module == id ? c->number : 0;
    if (n) {
        release(c);
    }
    unlock(core);
    return n;
}

static void login(af_core_t *core, af_conn_t *conn, const uint8_t *p,
                  size_t len, int64_t now_ms, af_request_t *req) {
    if (!core->password.set || conn->ready || len != AF_LOGIN_LEN) {
        close_with(req, AF_CLOSE_PROTOCOL_ERROR);
        return;
    }
    // A LOGIN while logins are blocked doesn't lengthen the block. The
    // reason is the whole seconds until logins are accepted, rounded up.
    if (now_ms < core->login_blocked_until_ms) {
        close_with(req, AF_CLOSE_LOGIN_BLOCKED);
        uint32_t left = (uint32_t)(core->login_blocked_until_ms - now_ms);
        snprintf(req->close_reason, sizeof(req->close_reason), "%u",
                 (unsigned)((left + 999u) / 1000u));
        return;
    }
    const uint8_t *nc = p + AF_LOGIN_NC_OFFSET;
    uint8_t expected[AF_SHA256_LEN];
    derive(core->password.key, AF_LOGIN_LABEL, conn->ns, nc, expected);
    if (!af_equal(expected, p + AF_LOGIN_PROOF_OFFSET, AF_PROOF_LEN)) {
        int64_t block = LOGIN_BLOCK_MS;
        for (unsigned i = 0;
             i < core->login_failures && block < LOGIN_BLOCK_MAX_MS; i++) {
            block *= 2;
        }
        if (block > LOGIN_BLOCK_MAX_MS) {
            block = LOGIN_BLOCK_MAX_MS;
        }
        core->login_failures++;
        core->login_blocked_until_ms = now_ms + block;
        close_with(req, AF_CLOSE_LOGIN_FAILED);
        return;
    }
    core->login_failures = 0;
    derive(core->password.key, AF_SESSION_LABEL, conn->ns, nc,
           conn->session_key);
    conn->rx_signed = true;
    conn->ready = true;
    uint8_t proof[AF_PROOF_LEN];
    derive(core->password.key, AF_PROOF_LABEL, conn->ns, nc, proof);
    reply_with(req, AF_MSG_LOGIN, proof, sizeof(proof));
}

// Whether the claim allows the request, after which its response renews the
// claim. Otherwise sets NOT_CLAIMED.
static bool claim_covers(af_core_t *core, af_conn_t *conn, int64_t now_ms,
                         af_request_t *req) {
    lock(core);
    af_claim_t *c = &core->claim;
    bool covered = held(c, conn, now_ms);
    if (covered) {
        c->in_request = true;
        req->claim = c->number;
    } else if (c->owner == conn) {
        release(c);
    }
    unlock(core);
    if (!covered) {
        reply_error(req, AF_ERR_NOT_CLAIMED, NULL);
        return false;
    }
    conn->pending_claim = true;
    return true;
}

static void take_claim(af_core_t *core, af_conn_t *conn, int64_t now_ms,
                       af_request_t *req) {
    if (core->restarting) {
        reply_error(req, AF_ERR_RESTARTING, NULL);
        return;
    }
    lock(core);
    af_claim_t *c = &core->claim;
    if (c->module != 0) {
        reply_error(req, AF_ERR_BUSY, c->module_name);
    } else if (held(c, c->owner, now_ms) && c->owner != conn) {
        reply_error(req, AF_ERR_BUSY, NULL);
    } else {
        if (!held(c, conn, now_ms)) {
            release(c);
            take(c, conn, 0);
        }
        c->in_request = true;
        conn->pending_claim = true;
        reply_with(req, AF_MSG_CLAIM, NULL, 0);
    }
    unlock(core);
}

static af_check_t picoboot_check(bool command, bool interface_reset,
                                 const uint8_t *f, size_t n) {
    if (interface_reset) {
        return n == 0 ? AF_CHECK_OK : AF_CHECK_CLOSE;
    }
    if (!command || n < AF_PICOBOOT_HEAD) {
        return AF_CHECK_CLOSE;
    }
    const uint8_t *packet = f + AF_PICOBOOT_PACKET_OFFSET;
    uint32_t transfer = af_get32(packet + PICOBOOT_TRANSFER_LEN);
    size_t out = packet[PICOBOOT_CMD_ID] & PICOBOOT_DIR_IN ? 0 : transfer;
    return n - AF_PICOBOOT_HEAD == out ? AF_CHECK_OK : AF_CHECK_CLOSE;
}

af_check_t af_target_cmd_check(uint16_t service, uint16_t op,
                               const uint8_t *f, size_t n) {
    switch (service) {
    case AF_SVC_RESET:
        if (op == AF_OP_RESET_RESET || op == AF_OP_RESET_RESET_BOOT) {
            return n == 0 ? AF_CHECK_OK : AF_CHECK_CLOSE;
        }
        return op == AF_OP_RESET_RESET_PINS && n == AF_RESET_PINS_LEN
                   ? AF_CHECK_OK
                   : AF_CHECK_CLOSE;
    case AF_SVC_SWD_MEMORY:
        if (op == AF_OP_SWD_MEMORY_READ) {
            return n == AF_SWD_READ_LEN ? AF_CHECK_OK : AF_CHECK_CLOSE;
        }
        return op == AF_OP_SWD_MEMORY_WRITE && n >= AF_SWD_WRITE_HEAD
                   ? AF_CHECK_OK
                   : AF_CHECK_CLOSE;
    case AF_SVC_PICOBOOT_RP2350_SWD:
        return picoboot_check(op == AF_OP_PICOBOOT_RP2350_SWD_COMMAND,
                              op == AF_OP_PICOBOOT_RP2350_SWD_INTERFACE_RESET,
                              f, n);
    case AF_SVC_PICOBOOT_RP2040_SWD:
        return picoboot_check(op == AF_OP_PICOBOOT_RP2040_SWD_COMMAND,
                              op == AF_OP_PICOBOOT_RP2040_SWD_INTERFACE_RESET,
                              f, n);
    case AF_SVC_PICOBOOT_ORICP:
        return picoboot_check(op == AF_OP_PICOBOOT_ORICP_COMMAND,
                              op == AF_OP_PICOBOOT_ORICP_INTERFACE_RESET, f,
                              n);
    case AF_SVC_RBCP_ORICP:
        return op == AF_OP_RBCP_ORICP_FRAME &&
                       n >= AF_RBCP_HEAD + RBCP_FRAME_MIN
                   ? AF_CHECK_OK
                   : AF_CHECK_CLOSE;
    case AF_SVC_GPIO:
        if (op == AF_OP_GPIO_SET) {
            return n == AF_GPIO_SET_LEN ? AF_CHECK_OK : AF_CHECK_CLOSE;
        }
        return op == AF_OP_GPIO_GET && n == AF_GPIO_GET_LEN ? AF_CHECK_OK
                                                       : AF_CHECK_CLOSE;
    default:
        return AF_CHECK_NOT_OFFERED;
    }
}

size_t af_target_reply_max(uint16_t type, const uint8_t *req, size_t len) {
    if (type == AF_MSG_IDENTIFY) {
        return AF_IDENTIFY_RESPONSE_HEAD +
               2u * af_get16(req + AF_IDENTIFY_COUNT_OFFSET);
    }
    uint16_t op = af_get16(req + AF_TARGET_CMD_OPERATION_OFFSET);
    const uint8_t *f = req + AF_TARGET_CMD_HEAD;
    size_t head = AF_ERROR_HEAD;
    uint32_t data = 0;
    switch (af_get16(req + AF_TARGET_CMD_SERVICE_OFFSET)) {
    case AF_SVC_SWD_MEMORY:
        if (op == AF_OP_SWD_MEMORY_READ) {
            data = af_get32(f + AF_SWD_READ_LENGTH_OFFSET);
        }
        break;
    case AF_SVC_PICOBOOT_RP2350_SWD:
    case AF_SVC_PICOBOOT_RP2040_SWD:
    case AF_SVC_PICOBOOT_ORICP:
        // An interface reset has no fields.
        if (len >= AF_TARGET_CMD_HEAD + AF_PICOBOOT_HEAD) {
            const uint8_t *packet = f + AF_PICOBOOT_PACKET_OFFSET;
            head = AF_PICOBOOT_STATUS_LEN;
            if (packet[PICOBOOT_CMD_ID] & PICOBOOT_DIR_IN) {
                data = af_get32(packet + PICOBOOT_TRANSFER_LEN);
            }
        }
        break;
    case AF_SVC_RBCP_ORICP:
        head = AF_RBCP_HEADER_LEN;
        data = af_get32(f + AF_RBCP_LENGTH_OFFSET);
        break;
    case AF_SVC_GPIO:
        head = AF_GPIO_GET_RESPONSE_LEN;
        break;
    default:
        break;
    }
    // A longer transfer fails with OUT_OF_RANGE.
    return data <= AF_MAX_TRANSFER ? head + data : head;
}

bool af_target_offers(const uint8_t *report, size_t len, uint16_t service,
                      uint16_t op) {
    if (len < AF_TARGET_HEAD + 2) {
        return false;
    }
    size_t n = af_get16(report + AF_TARGET_HEAD);
    if (n > len - AF_TARGET_HEAD - 2) {
        n = len - AF_TARGET_HEAD - 2;
    }
    n /= AF_SERVICE_ENTRY_LEN;
    const uint8_t *entries = report + AF_TARGET_HEAD + 2;
    for (size_t i = 0; i < n; i++) {
        const uint8_t *e = entries + AF_SERVICE_ENTRY_LEN * i;
        uint16_t s = af_get16(e + AF_SERVICE_ENTRY_SERVICE_OFFSET);
        uint16_t o = af_get16(e + AF_SERVICE_ENTRY_OPERATION_OFFSET);
        if (s == service && (o == AF_OP_ALL || o == op)) {
            return true;
        }
    }
    return false;
}

static void target_cmd(af_core_t *core, af_conn_t *conn, const uint8_t *p,
                       size_t n, int64_t now_ms, af_request_t *req) {
    if (n < AF_TARGET_CMD_HEAD) {
        close_with(req, AF_CLOSE_PROTOCOL_ERROR);
        return;
    }
    uint16_t service = af_get16(p + AF_TARGET_CMD_SERVICE_OFFSET);
    uint16_t op = af_get16(p + AF_TARGET_CMD_OPERATION_OFFSET);
    switch (af_target_cmd_check(service, op, p + AF_TARGET_CMD_HEAD,
                                n - AF_TARGET_CMD_HEAD)) {
    case AF_CHECK_CLOSE:
        close_with(req, AF_CLOSE_PROTOCOL_ERROR);
        return;
    case AF_CHECK_NOT_OFFERED:
        reply_error(req, AF_ERR_NOT_OFFERED, NULL);
        return;
    default:
        break;
    }
    if (af_operation_claimed(service, op) &&
        !claim_covers(core, conn, now_ms, req)) {
        return;
    }
    req->action = AF_ACT_TARGET_REQUEST;
}

// EXT_CMD's name of at most AF_EXT_NAME_MAX bytes, then data of at most
// AF_MAX_TRANSFER_MIN bytes.
static void ext_cmd(const uint8_t *p, size_t n, af_request_t *req) {
    if (n < 2 || af_get16(p) > AF_EXT_NAME_MAX || n - 2 < af_get16(p) ||
        n - 2 - af_get16(p) > AF_MAX_TRANSFER_MIN) {
        close_with(req, AF_CLOSE_PROTOCOL_ERROR);
    } else {
        req->action = AF_ACT_EXT_CMD;
    }
}

static void identify(af_core_t *core, af_conn_t *conn, const uint8_t *p,
                     size_t n, int64_t now_ms, af_request_t *req) {
    if (n < AF_IDENTIFY_HEAD ||
        n != AF_IDENTIFY_HEAD + 4u * af_get16(p + AF_IDENTIFY_COUNT_OFFSET)) {
        close_with(req, AF_CLOSE_PROTOCOL_ERROR);
        return;
    }
    if (claim_covers(core, conn, now_ms, req)) {
        req->action = AF_ACT_TARGET_REQUEST;
    }
}

const uint8_t *af_session_key(const af_conn_t *conn) {
    return conn->rx_signed ? conn->session_key : NULL;
}

// Over the access point started with the recovery button, SET_PASSWORD is
// accepted before LOGIN.
static bool before_login(af_interface_t interface, uint16_t type,
                         const uint8_t *p, size_t n) {
    return interface == AF_INTERFACE_AP_BUTTON &&
           type == AF_MSG_AIRFROG_CMD && n >= AF_AIRFROG_CMD_HEAD &&
           af_get16(p + AF_AIRFROG_CMD_COMMAND_OFFSET) == AF_CMD_SET_PASSWORD;
}

void af_receive(af_core_t *core, af_conn_t *conn, af_interface_t interface,
                const uint8_t *msg, size_t len, int64_t now_ms,
                af_request_t *req) {
    memset(req, 0, sizeof(*req));
    if (len < AF_HEADER_LEN) {
        close_with(req, AF_CLOSE_PROTOCOL_ERROR);
        return;
    }
    if (get64(msg + AF_COUNTER_OFFSET) != conn->rx_counter + 1) {
        close_with(req, AF_CLOSE_BAD_COUNTER_OR_HMAC);
        return;
    }
    if (conn->rx_signed) {
        uint8_t mac[AF_SHA256_LEN];
        message_hmac(conn, AF_DIRECTION_CLIENT, msg, len, mac);
        if (!af_equal(mac, msg + AF_HMAC_OFFSET, AF_SHA256_LEN)) {
            close_with(req, AF_CLOSE_BAD_COUNTER_OR_HMAC);
            return;
        }
    }
    conn->rx_counter++;

    req->type = af_get16(msg + AF_TYPE_OFFSET);
    req->payload = msg + AF_HEADER_LEN;
    req->len = len - AF_HEADER_LEN;
    const uint8_t *p = req->payload;
    size_t n = req->len;

    if (conn->pending || (!conn->ready && req->type != AF_MSG_LOGIN &&
                          !before_login(interface, req->type, p, n))) {
        close_with(req, AF_CLOSE_PROTOCOL_ERROR);
        return;
    }

    switch (req->type) {
    case AF_MSG_LOGIN:
        login(core, conn, p, n, now_ms, req);
        break;
    case AF_MSG_TARGET:
        if (n == 0) {
            req->action = AF_ACT_TARGET;
        } else {
            close_with(req, AF_CLOSE_PROTOCOL_ERROR);
        }
        break;
    case AF_MSG_IDENTIFY:
        identify(core, conn, p, n, now_ms, req);
        break;
    case AF_MSG_AIRFROG_CMD:
        if (n < AF_AIRFROG_CMD_HEAD) {
            close_with(req, AF_CLOSE_PROTOCOL_ERROR);
        } else {
            req->action = AF_ACT_COMMAND;
        }
        break;
    case AF_MSG_CLAIM:
        if (n != 0) {
            close_with(req, AF_CLOSE_PROTOCOL_ERROR);
        } else {
            take_claim(core, conn, now_ms, req);
        }
        break;
    case AF_MSG_RELEASE:
        if (n != 0) {
            close_with(req, AF_CLOSE_PROTOCOL_ERROR);
        } else {
            af_claim_release(core, conn);
            reply_with(req, AF_MSG_RELEASE, NULL, 0);
        }
        break;
    case AF_MSG_TARGET_CMD:
        target_cmd(core, conn, p, n, now_ms, req);
        break;
    case AF_MSG_EXT_CMD:
        ext_cmd(p, n, req);
        break;
    default:
        close_with(req, AF_CLOSE_PROTOCOL_ERROR);
        break;
    }

    if (req->action == AF_ACT_CLOSE && req->close_code == 0) {
        req->close_code = AF_CLOSE_PROTOCOL_ERROR;
    }
    if (req->action != AF_ACT_CLOSE) {
        conn->pending = true;
        conn->pending_type = req->type;
    }
}

size_t af_reply(af_core_t *core, af_conn_t *conn, uint8_t *msg, uint16_t type,
                size_t payload_len, int64_t now_ms) {
    uint16_t request = conn->pending_type;
    conn->pending = false;
    if (conn->pending_claim) {
        lock(core);
        if (core->claim.owner == conn) {
            core->claim.in_request = false;
            core->claim.last_reply_ms = now_ms;
        }
        unlock(core);
    }
    conn->pending_claim = false;
    size_t len = seal(conn, msg, type, AF_HEADER_FLAG_RESPONSE, payload_len);
    if (request == AF_MSG_LOGIN) {
        conn->tx_signed = conn->rx_signed;
    }
    return len;
}

size_t af_push(af_conn_t *conn, uint8_t *msg, uint16_t type,
               size_t payload_len) {
    return seal(conn, msg, type, 0, payload_len);
}

void af_closed(af_core_t *core, af_conn_t *conn) {
    af_claim_release(core, conn);
    conn->open = false;
}
