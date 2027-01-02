// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Host tests of components/protocol: AWP's framing, login, the claim,
// request checks and AIRFROG_CMD. relay_test.c tests the I2C relay.

#include <stdlib.h>
#include <string.h>

#include "check.h"
#include "command.h"
#include "serial.h"
#include "proto.h"
#include "sha256.h"

int failures;
int checks;
const char *current;

void relay_tests(void);

static void hex(const char *s, uint8_t *out) {
    for (size_t i = 0; s[2 * i]; i++) {
        unsigned v;
        sscanf(s + 2 * i, "%2x", &v);
        out[i] = (uint8_t)v;
    }
}

// ---------------------------------------------------------------------------
// SHA-256 and HMAC
// ---------------------------------------------------------------------------

static void sha(const void *data, size_t len, uint8_t *out) {
    af_sha256_t h;
    af_sha256_init(&h);
    af_sha256_update(&h, data, len);
    af_sha256_final(&h, out);
}

static void hmac(const uint8_t *key, size_t key_len, const void *data,
                 size_t len, uint8_t *out) {
    af_hmac_t h;
    af_hmac_init(&h, key, key_len);
    af_hmac_update(&h, data, len);
    af_hmac_final(&h, out);
}

static void test_sha256_vectors(void) {
    uint8_t out[32], want[32];
    sha("", 0, out);
    hex("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", want);
    CHECK(memcmp(out, want, 32) == 0);
    sha("abc", 3, out);
    hex("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", want);
    CHECK(memcmp(out, want, 32) == 0);
    const char *m = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    sha(m, strlen(m), out);
    hex("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1", want);
    CHECK(memcmp(out, want, 32) == 0);

    // A million 'a's, fed in uneven pieces.
    af_sha256_t h;
    af_sha256_init(&h);
    char a[997];
    memset(a, 'a', sizeof(a));
    size_t left = 1000000;
    while (left) {
        size_t n = left < sizeof(a) ? left : sizeof(a);
        af_sha256_update(&h, a, n);
        left -= n;
    }
    af_sha256_final(&h, out);
    hex("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", want);
    CHECK(memcmp(out, want, 32) == 0);
}

// RFC 4231 test cases 1, 2 and 6.
static void test_hmac_vectors(void) {
    uint8_t key[131], out[32], want[32];
    memset(key, 0x0b, 20);
    hmac(key, 20, "Hi There", 8, out);
    hex("b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7", want);
    CHECK(memcmp(out, want, 32) == 0);

    hmac((const uint8_t *)"Jefe", 4, "what do ya want for nothing?", 28, out);
    hex("5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843", want);
    CHECK(memcmp(out, want, 32) == 0);

    memset(key, 0xaa, sizeof(key));
    const char *m = "Test Using Larger Than Block-Size Key - Hash Key First";
    hmac(key, sizeof(key), m, strlen(m), out);
    hex("60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54", want);
    CHECK(memcmp(out, want, 32) == 0);

    CHECK(af_equal(want, want, 32));
    out[31] ^= 1;
    CHECK(!af_equal(out, want, 32));
}

// ---------------------------------------------------------------------------
// A client, written from docs/websocket-protocol.md
// ---------------------------------------------------------------------------

typedef struct client {
    uint64_t tx;
    uint64_t rx;
    bool signing;
    uint8_t s[32];
} client_t;

static uint8_t rnd_byte;

static void fake_random(void *buf, size_t len) {
    uint8_t *p = buf;
    for (size_t i = 0; i < len; i++) {
        p[i] = ++rnd_byte;
    }
}

static void put64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

static uint64_t get64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) {
        v = v << 8 | p[i];
    }
    return v;
}

// HMAC-SHA256(S, direction ‖ bytes 0-15 ‖ payload)
static void mac(const uint8_t *s, uint8_t dir, const uint8_t *msg, size_t len,
                uint8_t *out) {
    af_hmac_t h;
    af_hmac_init(&h, s, 32);
    af_hmac_update(&h, &dir, 1);
    af_hmac_update(&h, msg, 16);
    af_hmac_update(&h, msg + 48, len - 48);
    af_hmac_final(&h, out);
}

static size_t client_msg(client_t *c, uint8_t *msg, uint16_t type,
                         const void *payload, size_t len) {
    memset(msg, 0, 48);
    af_put16(msg, type);
    put64(msg + 8, ++c->tx);
    if (len > 0) {
        memcpy(msg + 48, payload, len);
    }
    if (c->signing) {
        mac(c->s, 0, msg, 48 + len, msg + 16);
    }
    return 48 + len;
}

// Checks a message from Airfrog as a client does.
static bool client_check(client_t *c, const uint8_t *msg, size_t len) {
    if (get64(msg + 8) != ++c->rx) {
        return false;
    }
    uint8_t want[32] = {0};
    if (c->signing) {
        mac(c->s, 1, msg, len, want);
    }
    uint8_t zero[4] = {0};
    return memcmp(want, msg + 16, 32) == 0 &&
           (af_get16(msg + AF_FLAGS_OFFSET) & ~AF_HEADER_FLAG_RESPONSE) == 0 &&
           memcmp(msg + 4, zero, 4) == 0;
}

static void derive(const uint8_t *k, const char *label, const uint8_t *ns,
                   const uint8_t *nc, uint8_t *out) {
    af_hmac_t h;
    af_hmac_init(&h, k, 32);
    af_hmac_update(&h, label, strlen(label));
    af_hmac_update(&h, ns, 16);
    af_hmac_update(&h, nc, 16);
    af_hmac_final(&h, out);
}

static const uint8_t test_key[32] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
static const uint8_t test_salt[16] = {0x55, 0x66};

// Two Ed25519 key pairs: the release key and the backup key.
static uint8_t test_secrets[2][64];
static uint8_t test_keys[2 * 32];
#define TEST_MANIFEST "http://127.0.0.1:1/manifest.json"

// The interface the tests' requests come over.
static af_interface_t iface = AF_INTERFACE_STATION;
// The test key OTA_BEGIN's signature is by, or -1 for an unsigned image.
static int ota_key;

static void make_test_keys(void) {
    for (int k = 0; k < 2; k++) {
        uint8_t seed[32];
        memset(seed, k + 1, sizeof(seed));
        crypto_ed25519_key_pair(test_secrets[k], test_keys + 32 * k, seed);
    }
}

// Writes the signature of data[0..len) by test key k, as minisign's legacy
// Ed25519 signature: Ed, the key ID and the signature.
static void sign(uint8_t *signature, int k, const uint8_t *data, size_t len) {
    memcpy(signature, "Ed", 2);
    memcpy(signature + 2, test_keys + 32 * k, 8);
    crypto_ed25519_sign(signature + 10, test_secrets[k], data, len);
}

static void core_init(af_core_t *core, bool password) {
    memset(core, 0, sizeof(*core));
    if (test_keys[0] == 0 && test_keys[1] == 0) {
        make_test_keys();
    }
    core->keys = test_keys;
    core->key_count = 2;
    core->manifest_url = TEST_MANIFEST;
    core->random = fake_random;
    if (password) {
        core->password.set = true;
        memcpy(core->password.key, test_key, 32);
        memcpy(core->password.salt, test_salt, 16);
    }
}

static uint8_t buf[AF_HEADER_LEN + AF_PICOBOOT_STATUS_LEN + AF_MAX_TRANSFER];
static uint8_t in[AF_MAX_REQUEST + 64];

// Opens a connection and returns HELLO's ns.
static void open_conn(af_core_t *core, af_conn_t *conn, client_t *c,
                      uint8_t *ns) {
    memset(c, 0, sizeof(*c));
    size_t len = af_hello(core, conn, iface, 0, buf);
    CHECK(len == 48 + af_hello_len(core) &&
          af_hello_len(core) == 48 + 64 + 2 + strlen(TEST_MANIFEST));
    CHECK(af_get16(buf) == AF_MSG_HELLO);
    CHECK(af_get16(buf + AF_FLAGS_OFFSET) == 0);
    CHECK(client_check(c, buf, len));
    if (ns) {
        memcpy(ns, buf + 48 + 8, 16);
    }
}

// Sends a request and returns the action.
static af_action_t send_req(af_core_t *core, af_conn_t *conn, client_t *c,
                            uint16_t type, const void *payload, size_t len,
                            int64_t now, af_request_t *req) {
    size_t n = client_msg(c, in, type, payload, len);
    af_receive(core, conn, iface, in, n, now, req);
    return req->action;
}

// Seals the request's inline response and checks it as the client.
static size_t reply_inline(af_core_t *core, af_conn_t *conn, client_t *c,
                           const af_request_t *req, int64_t now) {
    memcpy(buf + 48, req->reply, req->reply_len);
    size_t n = af_reply(core, conn, buf, req->reply_type, req->reply_len, now);
    CHECK(af_get16(buf + AF_FLAGS_OFFSET) == AF_HEADER_FLAG_RESPONSE);
    CHECK(client_check(c, buf, n));
    return n;
}

// Responds to a request that went elsewhere.
static void respond(af_core_t *core, af_conn_t *conn, client_t *c,
                    uint16_t type, size_t len, int64_t now) {
    size_t n = af_reply(core, conn, buf, type, len, now);
    CHECK(af_get16(buf + AF_FLAGS_OFFSET) == AF_HEADER_FLAG_RESPONSE);
    CHECK(client_check(c, buf, n));
}

static void do_login(af_core_t *core, af_conn_t *conn, client_t *c,
                     const uint8_t *ns) {
    uint8_t p[48];
    memset(p, 0x77, 16);
    derive(test_key, "login", ns, p, p + 16);
    af_request_t req;
    CHECK(send_req(core, conn, c, AF_MSG_LOGIN, p, 48, 0, &req) == AF_ACT_REPLY);
    CHECK(req.reply_type == AF_MSG_LOGIN);
    uint8_t want[32];
    derive(test_key, "airfrog", ns, p, want);
    CHECK(req.reply_len == 32 && memcmp(req.reply, want, 32) == 0);
    // The LOGIN response isn't signed. Everything after it is.
    reply_inline(core, conn, c, &req, 0);
    derive(test_key, "session", ns, p, c->s);
    c->signing = true;
}

// ---------------------------------------------------------------------------
// Framing, counters, hmac and login
// ---------------------------------------------------------------------------

static void test_hello_without_password(void) {
    af_core_t core;
    core_init(&core, false);
    af_conn_t conn;
    client_t c;
    open_conn(&core, &conn, &c, NULL);
    const uint8_t *p = buf + 48;
    CHECK(af_get16(p) == AF_REVISION && af_get16(p + 2) == 0);
    CHECK(af_get32(p + 4) == AF_MAX_TRANSFER);
    uint8_t zero[32] = {0};
    // ns and salt are zero.
    CHECK(memcmp(p + 8, zero, 32) == 0);
    CHECK(af_get32(p + 40) == AF_ITERATIONS);
    CHECK(get64(buf + 8) == 1);

    af_request_t req;
    CHECK(send_req(&core, &conn, &c, AF_MSG_TARGET, NULL, 0, 0, &req) ==
          AF_ACT_TARGET);
    respond(&core, &conn, &c, AF_MSG_TARGET, 16, 0);
    CHECK(get64(buf + 8) == 2 && af_get16(buf) == AF_MSG_TARGET);
}

static void test_hello_with_password(void) {
    af_core_t core;
    core_init(&core, true);
    af_conn_t a, b;
    client_t ca, cb;
    uint8_t ns_a[16], ns_b[16];
    open_conn(&core, &a, &ca, ns_a);
    CHECK(af_get16(buf + 48 + 2) == 1);
    CHECK(memcmp(buf + 48 + 24, test_salt, 16) == 0);
    CHECK(af_get32(buf + 48 + 40) == AF_ITERATIONS);
    open_conn(&core, &b, &cb, ns_b);
    CHECK(memcmp(ns_a, ns_b, 16) != 0);
}

static void test_request_before_login(void) {
    af_core_t core;
    core_init(&core, true);
    af_conn_t conn;
    client_t c;
    open_conn(&core, &conn, &c, NULL);
    af_request_t req;
    CHECK(send_req(&core, &conn, &c, AF_MSG_TARGET, NULL, 0, 0, &req) ==
          AF_ACT_CLOSE);
    CHECK(req.close_code == AF_CLOSE_PROTOCOL_ERROR);
}

static void test_login(void) {
    af_core_t core;
    core_init(&core, true);
    af_conn_t conn;
    client_t c;
    uint8_t ns[16];
    open_conn(&core, &conn, &c, ns);
    do_login(&core, &conn, &c, ns);

    af_request_t req;
    CHECK(send_req(&core, &conn, &c, AF_MSG_TARGET, NULL, 0, 0, &req) ==
          AF_ACT_TARGET);
    respond(&core, &conn, &c, AF_MSG_TARGET, 16, 0);

    // A TARGET sent unsolicited is signed too.
    size_t n = af_push(&conn, buf, AF_MSG_TARGET, 16);
    CHECK(af_get16(buf + AF_FLAGS_OFFSET) == 0);
    CHECK(client_check(&c, buf, n));

    // A second LOGIN is a protocol error.
    uint8_t p[48] = {0};
    CHECK(send_req(&core, &conn, &c, AF_MSG_LOGIN, p, 48, 0, &req) ==
          AF_ACT_CLOSE);
    CHECK(req.close_code == AF_CLOSE_PROTOCOL_ERROR);
}

static void test_reserved_bytes_ignored(void) {
    af_core_t core;
    core_init(&core, true);
    af_conn_t conn;
    client_t c;
    uint8_t ns[16];
    open_conn(&core, &conn, &c, ns);
    do_login(&core, &conn, &c, ns);
    // The reserved bytes are within the hmac, so a client that sets them
    // signs them.
    size_t n = client_msg(&c, in, AF_MSG_TARGET, NULL, 0);
    in[3] = 0x5A;
    mac(c.s, 0, in, n, in + 16);
    af_request_t req;
    af_receive(&core, &conn, iface, in, n, 0, &req);
    CHECK(req.action == AF_ACT_TARGET);
}

static void test_bad_hmac_after_login(void) {
    af_core_t core;
    core_init(&core, true);
    af_conn_t conn;
    client_t c;
    uint8_t ns[16];
    open_conn(&core, &conn, &c, ns);
    do_login(&core, &conn, &c, ns);

    af_request_t req;
    size_t n = client_msg(&c, in, AF_MSG_TARGET, NULL, 0);
    in[16] ^= 1;
    af_receive(&core, &conn, iface, in, n, 0, &req);
    CHECK(req.action == AF_ACT_CLOSE && req.close_code == AF_CLOSE_BAD_COUNTER_OR_HMAC);

    // A changed type byte.
    open_conn(&core, &conn, &c, ns);
    do_login(&core, &conn, &c, ns);
    n = client_msg(&c, in, AF_MSG_TARGET, NULL, 0);
    in[1] = 1;
    af_receive(&core, &conn, iface, in, n, 0, &req);
    CHECK(req.action == AF_ACT_CLOSE && req.close_code == AF_CLOSE_BAD_COUNTER_OR_HMAC);

    // Unsigned after login.
    open_conn(&core, &conn, &c, ns);
    do_login(&core, &conn, &c, ns);
    c.signing = false;
    CHECK(send_req(&core, &conn, &c, AF_MSG_TARGET, NULL, 0, 0, &req) ==
          AF_ACT_CLOSE);
    CHECK(req.close_code == AF_CLOSE_BAD_COUNTER_OR_HMAC);

    // Signed with the wrong direction.
    open_conn(&core, &conn, &c, ns);
    do_login(&core, &conn, &c, ns);
    n = client_msg(&c, in, AF_MSG_TARGET, NULL, 0);
    mac(c.s, 1, in, n, in + 16);
    af_receive(&core, &conn, iface, in, n, 0, &req);
    CHECK(req.action == AF_ACT_CLOSE && req.close_code == AF_CLOSE_BAD_COUNTER_OR_HMAC);
}

static void test_counters(void) {
    af_core_t core;
    core_init(&core, false);
    af_conn_t conn;
    client_t c;
    open_conn(&core, &conn, &c, NULL);

    // Counter 2 first.
    af_request_t req;
    c.tx = 1;
    CHECK(send_req(&core, &conn, &c, AF_MSG_TARGET, NULL, 0, 0, &req) ==
          AF_ACT_CLOSE);
    CHECK(req.close_code == AF_CLOSE_BAD_COUNTER_OR_HMAC);

    // A repeated counter.
    open_conn(&core, &conn, &c, NULL);
    CHECK(send_req(&core, &conn, &c, AF_MSG_TARGET, NULL, 0, 0, &req) ==
          AF_ACT_TARGET);
    respond(&core, &conn, &c, AF_MSG_TARGET, 16, 0);
    c.tx = 0;
    CHECK(send_req(&core, &conn, &c, AF_MSG_TARGET, NULL, 0, 0, &req) ==
          AF_ACT_CLOSE);
    CHECK(req.close_code == AF_CLOSE_BAD_COUNTER_OR_HMAC);

    // Without a password the hmac isn't checked.
    open_conn(&core, &conn, &c, NULL);
    size_t n = client_msg(&c, in, AF_MSG_TARGET, NULL, 0);
    memset(in + 16, 0xEE, 32);
    af_receive(&core, &conn, iface, in, n, 0, &req);
    CHECK(req.action == AF_ACT_TARGET);
}

static void test_login_failure_and_rate_limit(void) {
    af_core_t core;
    core_init(&core, true);
    af_conn_t conn;
    client_t c;
    uint8_t ns[16];
    open_conn(&core, &conn, &c, ns);

    uint8_t p[48] = {0};
    af_request_t req;
    CHECK(send_req(&core, &conn, &c, AF_MSG_LOGIN, p, 48, 1000, &req) ==
          AF_ACT_CLOSE);
    CHECK(req.close_code == AF_CLOSE_LOGIN_FAILED && req.close_reason[0] == 0);

    // A correct login within a second of the failure is refused with the
    // seconds left, rounded up, and doesn't lengthen the block.
    open_conn(&core, &conn, &c, ns);
    memset(p, 0x77, 16);
    derive(test_key, "login", ns, p, p + 16);
    CHECK(send_req(&core, &conn, &c, AF_MSG_LOGIN, p, 48, 1999, &req) ==
          AF_ACT_CLOSE);
    CHECK(req.close_code == AF_CLOSE_LOGIN_BLOCKED);
    CHECK(strcmp(req.close_reason, "1") == 0);
    CHECK(core.login_blocked_until_ms == 2000 && core.login_failures == 1);

    // A second failure blocks for two seconds.
    open_conn(&core, &conn, &c, ns);
    uint8_t bad[48] = {0};
    CHECK(send_req(&core, &conn, &c, AF_MSG_LOGIN, bad, 48, 2000, &req) ==
          AF_ACT_CLOSE);
    open_conn(&core, &conn, &c, ns);
    derive(test_key, "login", ns, p, p + 16);
    CHECK(send_req(&core, &conn, &c, AF_MSG_LOGIN, p, 48, 3999, &req) ==
          AF_ACT_CLOSE);

    open_conn(&core, &conn, &c, ns);
    derive(test_key, "login", ns, p, p + 16);
    CHECK(send_req(&core, &conn, &c, AF_MSG_LOGIN, p, 48, 4000, &req) ==
          AF_ACT_REPLY);
    CHECK(core.login_failures == 0);

    // The block stops growing at a minute.
    core.login_failures = 40;
    open_conn(&core, &conn, &c, ns);
    CHECK(send_req(&core, &conn, &c, AF_MSG_LOGIN, bad, 48, 10000, &req) ==
          AF_ACT_CLOSE);
    CHECK(core.login_blocked_until_ms == 70000);
    open_conn(&core, &conn, &c, ns);
    CHECK(send_req(&core, &conn, &c, AF_MSG_LOGIN, bad, 48, 10001, &req) ==
          AF_ACT_CLOSE);
    CHECK(req.close_code == AF_CLOSE_LOGIN_BLOCKED);
    CHECK(strcmp(req.close_reason, "60") == 0);
    open_conn(&core, &conn, &c, ns);
    send_req(&core, &conn, &c, AF_MSG_LOGIN, bad, 48, 69000, &req);
    CHECK(strcmp(req.close_reason, "1") == 0);
    CHECK(core.login_blocked_until_ms == 70000);
    CHECK(AF_CLOSE_LOGIN_BLOCKED == 4007);
}

static void test_login_errors(void) {
    af_core_t core;
    af_conn_t conn;
    client_t c;
    af_request_t req;
    uint8_t p[49] = {0};

    // LOGIN without a password.
    core_init(&core, false);
    open_conn(&core, &conn, &c, NULL);
    CHECK(send_req(&core, &conn, &c, AF_MSG_LOGIN, p, 48, 0, &req) ==
          AF_ACT_CLOSE);
    CHECK(req.close_code == AF_CLOSE_PROTOCOL_ERROR);

    // A LOGIN of the wrong length.
    core_init(&core, true);
    open_conn(&core, &conn, &c, NULL);
    CHECK(send_req(&core, &conn, &c, AF_MSG_LOGIN, p, 49, 0, &req) ==
          AF_ACT_CLOSE);
    CHECK(req.close_code == AF_CLOSE_PROTOCOL_ERROR);
}

static void test_protocol_errors(void) {
    af_core_t core;
    core_init(&core, false);
    af_conn_t conn;
    client_t c;
    af_request_t req;
    uint8_t p[64] = {0};

    const struct {
        uint16_t type;
        size_t len;
    } bad[] = {
        {AF_MSG_HELLO, 0},       {AF_MSG_ERROR, 2},        {0x7F, 0},
        {0x0103, 0},         {AF_MSG_TARGET, 1},       {AF_MSG_IDENTIFY, 0},
        {AF_MSG_IDENTIFY, 3},    {AF_MSG_IDENTIFY, 5},     {AF_MSG_AIRFROG_CMD, 0},
        {AF_MSG_AIRFROG_CMD, 1}, {AF_MSG_CLAIM, 1},        {AF_MSG_RELEASE, 1},
        {AF_MSG_TARGET_CMD, 3},
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        open_conn(&core, &conn, &c, NULL);
        CHECK(send_req(&core, &conn, &c, bad[i].type, p, bad[i].len, 0,
                       &req) == AF_ACT_CLOSE);
        CHECK(req.close_code == AF_CLOSE_PROTOCOL_ERROR);
    }

    // IDENTIFY with a count that doesn't match its length.
    open_conn(&core, &conn, &c, NULL);
    af_put16(p + 2, 2);
    CHECK(send_req(&core, &conn, &c, AF_MSG_IDENTIFY, p, 8, 0, &req) ==
          AF_ACT_CLOSE);
    memset(p, 0, sizeof(p));

    // A message shorter than the header.
    open_conn(&core, &conn, &c, NULL);
    af_receive(&core, &conn, iface, in, 47, 0, &req);
    CHECK(req.action == AF_ACT_CLOSE && req.close_code == AF_CLOSE_PROTOCOL_ERROR);

    // A second request before the response.
    open_conn(&core, &conn, &c, NULL);
    CHECK(send_req(&core, &conn, &c, AF_MSG_TARGET, NULL, 0, 0, &req) ==
          AF_ACT_TARGET);
    CHECK(send_req(&core, &conn, &c, AF_MSG_TARGET, NULL, 0, 0, &req) ==
          AF_ACT_CLOSE);
    CHECK(req.close_code == AF_CLOSE_PROTOCOL_ERROR);
}

// EXT_CMD is a name of at most AF_EXT_NAME_MAX bytes, then 0 to
// AF_MAX_TRANSFER_MIN bytes of data.
static void test_ext_cmd_lengths(void) {
    af_core_t core;
    core_init(&core, false);
    af_conn_t conn;
    client_t c;
    af_request_t req;
    static uint8_t p[2 + 3 + AF_MAX_TRANSFER_MIN + 1];
    af_put16(p, 3);
    memcpy(p + 2, "abc", 3);
    const size_t good[] = {2 + 3, 2 + 3 + 1, 2 + 3 + AF_MAX_TRANSFER_MIN};
    for (size_t i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
        open_conn(&core, &conn, &c, NULL);
        CHECK(send_req(&core, &conn, &c, AF_MSG_EXT_CMD, p, good[i], 0, &req) ==
              AF_ACT_EXT_CMD);
        CHECK(req.type == AF_MSG_EXT_CMD && req.len == good[i]);
    }
    const size_t bad[] = {0, 1, 2, 4, 2 + 3 + AF_MAX_TRANSFER_MIN + 1};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        open_conn(&core, &conn, &c, NULL);
        CHECK(send_req(&core, &conn, &c, AF_MSG_EXT_CMD, p, bad[i], 0, &req) ==
              AF_ACT_CLOSE);
        CHECK(req.close_code == AF_CLOSE_PROTOCOL_ERROR);
    }
    // An empty name.
    af_put16(p, 0);
    open_conn(&core, &conn, &c, NULL);
    CHECK(send_req(&core, &conn, &c, AF_MSG_EXT_CMD, p, 2, 0, &req) ==
          AF_ACT_EXT_CMD);

    // A name of AF_EXT_NAME_MAX bytes with the most data, then a longer name
    // with no data and with the most data.
    static uint8_t q[2 + AF_EXT_NAME_MAX + 1 + AF_MAX_TRANSFER_MIN];
    memset(q, 'a', sizeof(q));
    af_put16(q, AF_EXT_NAME_MAX);
    open_conn(&core, &conn, &c, NULL);
    CHECK(send_req(&core, &conn, &c, AF_MSG_EXT_CMD, q, sizeof(q) - 1, 0, &req) ==
          AF_ACT_EXT_CMD);
    af_put16(q, AF_EXT_NAME_MAX + 1);
    const size_t long_name[] = {2 + AF_EXT_NAME_MAX + 1, sizeof(q)};
    for (size_t i = 0; i < sizeof(long_name) / sizeof(long_name[0]); i++) {
        open_conn(&core, &conn, &c, NULL);
        CHECK(send_req(&core, &conn, &c, AF_MSG_EXT_CMD, q, long_name[i], 0,
                       &req) == AF_ACT_CLOSE);
        CHECK(req.close_code == AF_CLOSE_PROTOCOL_ERROR);
    }

    // Before login.
    core_init(&core, true);
    open_conn(&core, &conn, &c, NULL);
    CHECK(send_req(&core, &conn, &c, AF_MSG_EXT_CMD, p, 2, 0, &req) ==
          AF_ACT_CLOSE);
}

// ---------------------------------------------------------------------------
// TARGET_CMD and IDENTIFY checks
// ---------------------------------------------------------------------------

static uint8_t cmd[16 + AF_PICOBOOT_HEAD + AF_MAX_TRANSFER + 1];

// A TARGET_CMD's payload with fields of len bytes. Returns its length.
static size_t target_cmd(uint16_t service, uint16_t op, size_t len) {
    memset(cmd, 0, sizeof(cmd));
    af_put16(cmd, service);
    af_put16(cmd + 2, op);
    return 4 + len;
}

// Builds a PICOBOOT COMMAND's packet into cmd.
static void packet(uint8_t cmd_id, uint32_t transfer) {
    uint8_t *p = cmd + 8;
    af_put32(p, 0x431fd10b);
    p[8] = cmd_id;
    af_put32(p + 12, transfer);
}

// Opens a connection that holds the claim.
static void claimed(af_core_t *core, af_conn_t *conn, client_t *c) {
    af_request_t req;
    open_conn(core, conn, c, NULL);
    CHECK(send_req(core, conn, c, AF_MSG_CLAIM, NULL, 0, 0, &req) ==
          AF_ACT_REPLY);
    reply_inline(core, conn, c, &req, 0);
}

static void test_target_cmd_checks(void) {
    af_core_t core;
    core_init(&core, false);
    af_conn_t conn;
    client_t c;
    af_request_t req;

    const struct {
        uint16_t service;
        uint16_t op;
        size_t len;
        af_action_t action;
    } cases[] = {
        {AF_SVC_RESET, AF_OP_RESET_RESET, 0, AF_ACT_TARGET_REQUEST},
        {AF_SVC_RESET, AF_OP_RESET_RESET, 1, AF_ACT_CLOSE},
        {AF_SVC_RESET, AF_OP_RESET_RESET_BOOT, 0, AF_ACT_TARGET_REQUEST},
        {AF_SVC_RESET, AF_OP_RESET_RESET_PINS, 28, AF_ACT_TARGET_REQUEST},
        {AF_SVC_RESET, AF_OP_RESET_RESET_PINS, 27, AF_ACT_CLOSE},
        {AF_SVC_RESET, 4, 0, AF_ACT_CLOSE},
        {AF_SVC_RESET, AF_OP_ALL, 0, AF_ACT_CLOSE},
        {AF_SVC_SWD_MEMORY, AF_OP_SWD_MEMORY_READ, 12, AF_ACT_TARGET_REQUEST},
        {AF_SVC_SWD_MEMORY, AF_OP_SWD_MEMORY_READ, 13, AF_ACT_CLOSE},
        {AF_SVC_SWD_MEMORY, AF_OP_SWD_MEMORY_WRITE, 8, AF_ACT_TARGET_REQUEST},
        {AF_SVC_SWD_MEMORY, AF_OP_SWD_MEMORY_WRITE, 12, AF_ACT_TARGET_REQUEST},
        {AF_SVC_SWD_MEMORY, AF_OP_SWD_MEMORY_WRITE, 7, AF_ACT_CLOSE},
        {AF_SVC_SWD_MEMORY, 3, 12, AF_ACT_CLOSE},
        {AF_SVC_PICOBOOT_RP2350_SWD, AF_OP_PICOBOOT_RP2350_SWD_INTERFACE_RESET, 0,
         AF_ACT_TARGET_REQUEST},
        {AF_SVC_PICOBOOT_RP2040_SWD, AF_OP_PICOBOOT_RP2040_SWD_INTERFACE_RESET, 1, AF_ACT_CLOSE},
        {AF_SVC_PICOBOOT_ORICP, 3, 0, AF_ACT_CLOSE},
        {AF_SVC_PICOBOOT_ORICP, AF_OP_PICOBOOT_ORICP_COMMAND, 35, AF_ACT_CLOSE},
        {AF_SVC_RBCP_ORICP, AF_OP_RBCP_ORICP_FRAME, 10, AF_ACT_TARGET_REQUEST},
        {AF_SVC_RBCP_ORICP, AF_OP_RBCP_ORICP_FRAME, 9, AF_ACT_CLOSE},
        {AF_SVC_RBCP_ORICP, 2, 10, AF_ACT_CLOSE},
        {AF_SVC_GPIO, AF_OP_GPIO_SET, 12, AF_ACT_TARGET_REQUEST},
        {AF_SVC_GPIO, AF_OP_GPIO_SET, 8, AF_ACT_CLOSE},
        {AF_SVC_GPIO, AF_OP_GPIO_GET, 8, AF_ACT_TARGET_REQUEST},
        {AF_SVC_GPIO, AF_OP_GPIO_GET, 12, AF_ACT_CLOSE},
        {AF_SVC_GPIO, 3, 8, AF_ACT_CLOSE},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        claimed(&core, &conn, &c);
        size_t n = target_cmd(cases[i].service, cases[i].op, cases[i].len);
        CHECK(send_req(&core, &conn, &c, AF_MSG_TARGET_CMD, cmd, n, 0, &req) ==
              cases[i].action);
        if (req.action == AF_ACT_CLOSE) {
            CHECK(req.close_code == AF_CLOSE_PROTOCOL_ERROR);
        }
    }

    // An unknown service is NOT_OFFERED, whatever its fields.
    claimed(&core, &conn, &c);
    size_t n = target_cmd(99, 1, 3);
    CHECK(send_req(&core, &conn, &c, AF_MSG_TARGET_CMD, cmd, n, 0, &req) ==
          AF_ACT_REPLY);
    CHECK(req.reply_type == AF_MSG_ERROR && req.reply_len == 2 &&
          af_get16(req.reply) == AF_ERR_NOT_OFFERED);
}

static void test_picoboot_lengths(void) {
    af_core_t core;
    core_init(&core, false);
    af_conn_t conn;
    client_t c;
    af_request_t req;

    struct {
        uint8_t cmd;
        uint32_t transfer;
        size_t len;
        af_action_t action;
    } cases[] = {
        {0x84, 16, 36, AF_ACT_TARGET_REQUEST},
        {0x84, AF_MAX_TRANSFER, 36, AF_ACT_TARGET_REQUEST},
        // Range checks of an IN transfer are the target's.
        {0x84, AF_MAX_TRANSFER + 1, 36, AF_ACT_TARGET_REQUEST},
        {0x84, 16, 52, AF_ACT_CLOSE},
        {0x05, 16, 52, AF_ACT_TARGET_REQUEST},
        {0x05, 16, 51, AF_ACT_CLOSE},
        {0x05, 16, 36, AF_ACT_CLOSE},
        {0x05, AF_MAX_TRANSFER, 36 + AF_MAX_TRANSFER, AF_ACT_TARGET_REQUEST},
        {0x05, AF_MAX_TRANSFER + 1, 36 + AF_MAX_TRANSFER, AF_ACT_CLOSE},
        {0x03, 0, 36, AF_ACT_TARGET_REQUEST},
    };
    uint16_t services[][2] = {
        {AF_SVC_PICOBOOT_RP2350_SWD, AF_OP_PICOBOOT_RP2350_SWD_COMMAND},
        {AF_SVC_PICOBOOT_ORICP, AF_OP_PICOBOOT_ORICP_COMMAND},
        {AF_SVC_PICOBOOT_RP2040_SWD, AF_OP_PICOBOOT_RP2040_SWD_COMMAND},
    };
    for (size_t s = 0; s < 3; s++) {
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            claimed(&core, &conn, &c);
            size_t n = target_cmd(services[s][0], services[s][1], cases[i].len);
            packet(cases[i].cmd, cases[i].transfer);
            CHECK(send_req(&core, &conn, &c, AF_MSG_TARGET_CMD, cmd, n, 0, &req) ==
                  cases[i].action);
        }
    }
}

static size_t reply_max(uint16_t service, uint16_t op, size_t len) {
    return af_target_reply_max(AF_MSG_TARGET_CMD, cmd,
                               target_cmd(service, op, len));
}

static void test_target_reply_max(void) {
    // An ERROR's length, for operations whose response has no fields.
    CHECK(reply_max(AF_SVC_RESET, AF_OP_RESET_RESET, 0) == 2);
    CHECK(reply_max(AF_SVC_SWD_MEMORY, AF_OP_SWD_MEMORY_WRITE, 12) == 2);
    CHECK(reply_max(AF_SVC_PICOBOOT_RP2350_SWD,
                    AF_OP_PICOBOOT_RP2350_SWD_INTERFACE_RESET, 0) == 2);
    CHECK(reply_max(AF_SVC_GPIO, AF_OP_GPIO_GET, 8) == 4);

    // Range checks of a read's length are the target's.
    uint32_t lengths[][2] = {{4, 4}, {4096, 4096}, {4097, 0}, {UINT32_MAX, 0}};
    uint16_t services[][2] = {
        {AF_SVC_PICOBOOT_RP2350_SWD, AF_OP_PICOBOOT_RP2350_SWD_COMMAND},
        {AF_SVC_PICOBOOT_ORICP, AF_OP_PICOBOOT_ORICP_COMMAND},
        {AF_SVC_PICOBOOT_RP2040_SWD, AF_OP_PICOBOOT_RP2040_SWD_COMMAND},
    };
    for (size_t i = 0; i < 4; i++) {
        uint32_t len = lengths[i][0];
        uint32_t data = lengths[i][1];
        size_t n = target_cmd(AF_SVC_SWD_MEMORY, AF_OP_SWD_MEMORY_READ, 12);
        af_put32(cmd + 8, len);
        CHECK(af_target_reply_max(AF_MSG_TARGET_CMD, cmd, n) ==
              (data ? 2 + data : 2));
        n = target_cmd(AF_SVC_RBCP_ORICP, AF_OP_RBCP_ORICP_FRAME, 12);
        af_put32(cmd + 8, len);
        CHECK(af_target_reply_max(AF_MSG_TARGET_CMD, cmd, n) == 8 + data);
        for (size_t s = 0; s < 3; s++) {
            n = target_cmd(services[s][0], services[s][1], 36);
            packet(0x84, len);
            CHECK(af_target_reply_max(AF_MSG_TARGET_CMD, cmd, n) == 16 + data);
            // OUT data isn't in the response.
            packet(0x05, len);
            CHECK(af_target_reply_max(AF_MSG_TARGET_CMD, cmd, n) == 16);
        }
    }

    memset(cmd, 0, sizeof(cmd));
    af_put16(cmd + 2, 3);
    CHECK(af_target_reply_max(AF_MSG_IDENTIFY, cmd, 16) == 8);
}

static void test_claim_required(void) {
    af_core_t core;
    core_init(&core, false);
    af_conn_t conn;
    client_t c;
    af_request_t req;
    open_conn(&core, &conn, &c, NULL);

    uint16_t claimed_services[] = {
        AF_SVC_RESET, AF_SVC_PICOBOOT_RP2350_SWD, AF_SVC_PICOBOOT_ORICP,
        AF_SVC_RBCP_ORICP, AF_SVC_GPIO, AF_SVC_PICOBOOT_RP2040_SWD};
    for (size_t i = 0; i < 6; i++) {
        CHECK(af_operation_claimed(claimed_services[i], AF_OP_ALL));
    }
    CHECK(!af_operation_claimed(AF_SVC_SWD_MEMORY, AF_OP_SWD_MEMORY_READ));
    CHECK(af_operation_claimed(AF_SVC_SWD_MEMORY, AF_OP_SWD_MEMORY_WRITE));

    size_t n = target_cmd(AF_SVC_GPIO, AF_OP_GPIO_GET, 8);
    CHECK(send_req(&core, &conn, &c, AF_MSG_TARGET_CMD, cmd, n, 0, &req) ==
          AF_ACT_REPLY);
    CHECK(req.reply_type == AF_MSG_ERROR &&
          af_get16(req.reply) == AF_ERR_NOT_CLAIMED && req.reply_len == 2);
    reply_inline(&core, &conn, &c, &req, 0);

    // SWD_MEMORY READ doesn't require the claim.
    n = target_cmd(AF_SVC_SWD_MEMORY, AF_OP_SWD_MEMORY_READ, 12);
    CHECK(send_req(&core, &conn, &c, AF_MSG_TARGET_CMD, cmd, n, 0, &req) ==
          AF_ACT_TARGET_REQUEST);
    respond(&core, &conn, &c, AF_MSG_TARGET_CMD, 0, 0);

    // WRITE does.
    n = target_cmd(AF_SVC_SWD_MEMORY, AF_OP_SWD_MEMORY_WRITE, 12);
    CHECK(send_req(&core, &conn, &c, AF_MSG_TARGET_CMD, cmd, n, 0, &req) ==
          AF_ACT_REPLY);
    CHECK(req.reply_type == AF_MSG_ERROR &&
          af_get16(req.reply) == AF_ERR_NOT_CLAIMED && req.reply_len == 2);
    reply_inline(&core, &conn, &c, &req, 0);

    // IDENTIFY does.
    uint8_t id[8] = {0, 0, 1, 0, 1, 0, 0, 0};
    CHECK(send_req(&core, &conn, &c, AF_MSG_IDENTIFY, id, 8, 0, &req) ==
          AF_ACT_REPLY);
    CHECK(af_get16(req.reply) == AF_ERR_NOT_CLAIMED);
    reply_inline(&core, &conn, &c, &req, 0);
    claimed(&core, &conn, &c);
    CHECK(send_req(&core, &conn, &c, AF_MSG_IDENTIFY, id, 8, 0, &req) ==
          AF_ACT_TARGET_REQUEST);
}

// ---------------------------------------------------------------------------
// Sessions
// ---------------------------------------------------------------------------

static void test_sessions_refused_when_full(void) {
    af_core_t core;
    core_init(&core, false);
    af_conn_t *conns[AF_MAX_SESSIONS];
    size_t len;
    for (size_t i = 0; i < AF_MAX_SESSIONS; i++) {
        conns[i] = af_open(&core, iface, 0, buf, &len);
        CHECK(conns[i] != NULL && af_index(&core, conns[i]) == i);
        CHECK(len == 48 + af_hello_len(&core) && af_get16(buf) == AF_MSG_HELLO);
    }
    CHECK(AF_MAX_SESSIONS == 16);
    CHECK(af_open(&core, iface, 0, buf, &len) == NULL);

    // A session that has closed frees its place, and the new session starts
    // with fresh counters.
    af_request_t req;
    client_t c = {0};
    c.rx = 1;
    CHECK(send_req(&core, conns[3], &c, AF_MSG_TARGET, NULL, 0, 0, &req) ==
          AF_ACT_TARGET);
    af_closed(&core, conns[3]);
    af_conn_t *again = af_open(&core, iface, 0, buf, &len);
    CHECK(again == conns[3]);
    if (again == NULL) {
        return;
    }
    CHECK(again->rx_counter == 0 && again->tx_counter == 1);
    CHECK(af_open(&core, iface, 0, buf, &len) == NULL);

    // Closing a session releases its claim.
    af_conn_t *holder = conns[5];
    core.claim.owner = holder;
    af_closed(&core, holder);
    CHECK(core.claim.owner == NULL);
}

static void test_login_deadline(void) {
    af_core_t core;
    core_init(&core, true);
    size_t len;
    af_conn_t *conn = af_open(&core, iface, 1000, buf, &len);
    CHECK(!af_login_overdue(conn, 1000 + 4999));
    CHECK(af_login_overdue(conn, 1000 + 5000));
    CHECK(AF_LOGIN_MS == 5000 && AF_CLOSE_LOGIN_TIMEOUT == 4005);
    CHECK(AF_CLOSE_TOO_MANY_CONNECTIONS == 4004 && AF_CLOSE_NETWORK_SETTINGS_CHANGED == 4006);

    // Logged in before the deadline.
    client_t c;
    memset(&c, 0, sizeof(c));
    c.rx = 1;
    uint8_t ns[16];
    memcpy(ns, buf + 48 + 8, 16);
    do_login(&core, conn, &c, ns);
    CHECK(!af_login_overdue(conn, 1000 + 60000));

    // Without a password there is no login, so no deadline.
    core_init(&core, false);
    conn = af_open(&core, iface, 0, buf, &len);
    CHECK(!af_login_overdue(conn, 60000));

    // A closed session isn't overdue.
    core_init(&core, true);
    conn = af_open(&core, iface, 0, buf, &len);
    af_closed(&core, conn);
    CHECK(!af_login_overdue(conn, 60000));
}

// ---------------------------------------------------------------------------
// The claim
// ---------------------------------------------------------------------------

static void claim_reply(af_core_t *core, af_conn_t *conn, client_t *c,
                        uint16_t type, int64_t now, af_request_t *req) {
    send_req(core, conn, c, type, NULL, 0, now, req);
    if (req->action == AF_ACT_REPLY) {
        reply_inline(core, conn, c, req, now);
    }
}

static void test_claim(void) {
    af_core_t core;
    core_init(&core, false);
    af_conn_t a, b;
    client_t ca, cb;
    af_request_t req;
    open_conn(&core, &a, &ca, NULL);
    open_conn(&core, &b, &cb, NULL);
    CHECK(af_claim_holder(&core, 0) == NULL);

    claim_reply(&core, &a, &ca, AF_MSG_CLAIM, 0, &req);
    CHECK(req.reply_type == AF_MSG_CLAIM && req.reply_len == 0);
    CHECK(af_claim_holder(&core, 0) == &a);

    // Again by the holder.
    claim_reply(&core, &a, &ca, AF_MSG_CLAIM, 100, &req);
    CHECK(req.reply_type == AF_MSG_CLAIM);

    // By another client: BUSY with an empty text field.
    claim_reply(&core, &b, &cb, AF_MSG_CLAIM, 200, &req);
    CHECK(req.reply_type == AF_MSG_ERROR && af_get16(req.reply) == AF_ERR_BUSY);
    CHECK(af_get16(req.reply + 2) == 0 && req.reply_len == 4);

    // RELEASE by a client without the claim leaves it.
    claim_reply(&core, &b, &cb, AF_MSG_RELEASE, 300, &req);
    CHECK(req.reply_type == AF_MSG_RELEASE && req.reply_len == 0);
    CHECK(af_claim_held(&core, &a, 300));

    // The holder's RELEASE.
    claim_reply(&core, &a, &ca, AF_MSG_RELEASE, 400, &req);
    CHECK(!af_claim_held(&core, &a, 400));
    claim_reply(&core, &b, &cb, AF_MSG_CLAIM, 500, &req);
    CHECK(req.reply_type == AF_MSG_CLAIM);

    // Released when the holder's connection closes.
    af_closed(&core, &b);
    claim_reply(&core, &a, &ca, AF_MSG_CLAIM, 600, &req);
    CHECK(req.reply_type == AF_MSG_CLAIM);
}

static void test_claim_timing(void) {
    af_core_t core;
    core_init(&core, false);
    af_conn_t a, b;
    client_t ca, cb;
    af_request_t req;
    open_conn(&core, &a, &ca, NULL);
    open_conn(&core, &b, &cb, NULL);

    claim_reply(&core, &a, &ca, AF_MSG_CLAIM, 1000, &req);
    CHECK(af_claim_held(&core, &a, 10999));
    CHECK(!af_claim_held(&core, &a, 11000));
    CHECK(af_claim_holder(&core, 11000) == NULL);

    // TARGET and SWD_MEMORY don't renew the claim.
    claim_reply(&core, &a, &ca, AF_MSG_CLAIM, 20000, &req);
    send_req(&core, &a, &ca, AF_MSG_TARGET, NULL, 0, 25000, &req);
    respond(&core, &a, &ca, AF_MSG_TARGET, 16, 25000);
    size_t n = target_cmd(AF_SVC_SWD_MEMORY, AF_OP_SWD_MEMORY_READ, 12);
    send_req(&core, &a, &ca, AF_MSG_TARGET_CMD, cmd, n, 26000, &req);
    respond(&core, &a, &ca, AF_MSG_TARGET_CMD, 0, 26000);
    CHECK(!af_claim_held(&core, &a, 30000));

    // SWD_MEMORY WRITE does.
    claim_reply(&core, &a, &ca, AF_MSG_CLAIM, 31000, &req);
    n = target_cmd(AF_SVC_SWD_MEMORY, AF_OP_SWD_MEMORY_WRITE, 12);
    send_req(&core, &a, &ca, AF_MSG_TARGET_CMD, cmd, n, 32000, &req);
    respond(&core, &a, &ca, AF_MSG_TARGET_CMD, 0, 33000);
    CHECK(af_claim_held(&core, &a, 42999));
    CHECK(!af_claim_held(&core, &a, 43000));

    // The claim doesn't end while a request it covers is in progress, and the
    // 10 s start again at the response.
    claim_reply(&core, &a, &ca, AF_MSG_CLAIM, 40000, &req);
    n = target_cmd(AF_SVC_GPIO, AF_OP_GPIO_GET, 8);
    CHECK(send_req(&core, &a, &ca, AF_MSG_TARGET_CMD, cmd, n, 45000, &req) ==
          AF_ACT_TARGET_REQUEST);
    CHECK(af_claim_held(&core, &a, 90000));
    claim_reply(&core, &b, &cb, AF_MSG_CLAIM, 90000, &req);
    CHECK(req.reply_type == AF_MSG_ERROR && af_get16(req.reply) == AF_ERR_BUSY);
    respond(&core, &a, &ca, AF_MSG_TARGET_CMD, 4, 95000);
    CHECK(af_claim_held(&core, &a, 104999));
    CHECK(!af_claim_held(&core, &a, 105000));

    // An ERROR response to IDENTIFY renews it too.
    claim_reply(&core, &a, &ca, AF_MSG_CLAIM, 200000, &req);
    uint8_t id[4] = {0};
    send_req(&core, &a, &ca, AF_MSG_IDENTIFY, id, 4, 205000, &req);
    n = af_error_payload(buf + 48, AF_ERR_OUT_OF_RANGE, NULL);
    respond(&core, &a, &ca, AF_MSG_ERROR, n, 209000);
    CHECK(af_claim_held(&core, &a, 218999));

    // Another client can take a claim that has ended.
    claim_reply(&core, &b, &cb, AF_MSG_CLAIM, 219000, &req);
    CHECK(req.reply_type == AF_MSG_CLAIM);
    CHECK(af_claim_holder(&core, 219000) == &b);

    // The old holder then gets NOT_CLAIMED.
    n = target_cmd(AF_SVC_GPIO, AF_OP_GPIO_GET, 8);
    send_req(&core, &a, &ca, AF_MSG_TARGET_CMD, cmd, n, 219001, &req);
    CHECK(req.reply_type == AF_MSG_ERROR &&
          af_get16(req.reply) == AF_ERR_NOT_CLAIMED);
    reply_inline(&core, &a, &ca, &req, 219001);
    CHECK(af_claim_held(&core, &b, 219001));
}

// ---------------------------------------------------------------------------
// AIRFROG_CMD
// ---------------------------------------------------------------------------

typedef struct fake {
    af_wifi_config_t wifi;
    bool wifi_set;
    af_password_t password;
    char hostname[AF_HOSTNAME_MAX + 1];
    // The hostname in use after a clash, or empty.
    char in_use[AF_HOSTNAME_IN_USE_MAX + 1];
    // LOOKUP_HOSTNAME's answer and the name it was asked for.
    uint32_t lookup;
    char looked_up[AF_HOSTNAME_MAX + 1];
    af_host_aliases_t aliases;
    af_authorised_websites_t websites;
    af_settings_t settings;
    bool fail;
    // The firmware update.
    bool ota_pending;
    bool ota_begun;
    uint32_t ota_size;
    uint8_t image[4096 * 3];
    size_t image_len;
    af_ota_result_t write_result;
    af_ota_result_t finish_result;
    int aborts;
    int finishes;
    int confirms;
    // The WiFi scan.
    int scans;
    int ap_stops;
    af_scan_t scan;
    bool wifi_password;
    // GET_WIFI_STA reports a failed join with this reason when not 0.
    uint16_t sta_reason;
    char commit[AF_COMMIT_MAX + 1];
    uint8_t factory_version[3];
    char factory_commit[AF_COMMIT_MAX + 1];
    char bootloader_commit[AF_COMMIT_MAX + 1];
    // The running firmware's version and SHA-256.
    char version[AF_IMAGE_VERSION_LEN + 1];
    uint8_t sha256[32];
    int64_t now;
    // The button's 5 minutes are running.
    bool button_running;
    // SET_WIFI_AP's settings.
    char ap_ssid[AF_SSID_MAX + 1];
    char ap_password[AF_WIFI_PASSWORD_MAX + 1];
    // The last extension command.
    int ext_calls;
    const void *ext_conn;
    af_interface_t ext_interface;
    bool ext_restarting;
    uint16_t ext_command;
    size_t ext_len;
    // The status LED and the RGB LED.
    uint16_t status_led;
    int locates;
    af_rgb_t rgb;
    af_err_t rgb_save_error;
    // The colours of the last rgb_save_boot and rgb_set.
    uint8_t saved[AF_RGB_MAX * AF_RGB_COLOUR_LEN];
    uint16_t saved_count;
    uint8_t set[AF_RGB_MAX * AF_RGB_COLOUR_LEN];
    uint16_t set_count;
    // 'b' for each rgb_save_boot and 'c' for each rgb_set, in order.
    char rgb_calls[8];
} fake_t;

static fake_t fake;

static void fake_hw_info(void *ctx, af_hw_info_t *info) {
    (void)ctx;
    info->chip = 5;
    info->chip_rev[0] = 0;
    info->chip_rev[1] = 4;
    info->flash = 4u << 20;
    memcpy(info->mac, "\x10\x20\x30\x40\x50\x60", 6);
    info->model = 2;
    memcpy(info->factory_mac, "\x0a\xb1\xc2\xd3\xe4\xf5", 6);
}

static void fake_fw_info(void *ctx, af_fw_info_t *info) {
    (void)ctx;
    memcpy(info->version, "\x00\x02\x00", 3);
    strcpy(info->version_text, fake.version);
    memcpy(info->sha256, fake.sha256, 32);
    info->bootloader = 1;
    strcpy(info->commit, fake.commit);
    memcpy(info->factory_version, fake.factory_version, 3);
    strcpy(info->factory_commit, fake.factory_commit);
    strcpy(info->bootloader_commit, fake.bootloader_commit);
}

static void fake_wifi_sta(void *ctx, af_wifi_sta_t *sta) {
    (void)ctx;
    sta->state = fake.sta_reason ? AF_STA_STATE_FAILED : AF_STA_STATE_CONNECTED;
    sta->reason = fake.sta_reason;
    sta->rssi = -60;
    memcpy(sta->ipv4.addr, "\xc0\xa8\x01\x14", 4);
    memcpy(sta->ipv4.netmask, "\xff\xff\xff\x00", 4);
    sta->ipv6[0] = 0xfe;
    sta->ipv6[1] = 0x80;
    strcpy(sta->ssid, "home");
    sta->password = fake.wifi_password;
}

static void fake_wifi_ap(void *ctx, af_wifi_ap_t *ap) {
    (void)ctx;
    ap->state = 1;
    ap->stations = 2;
    memcpy(ap->ipv4, "\xc0\xa8\x04\x01", 4);
    strcpy(ap->ssid, "airfrog-1234");
}

static bool fake_set_wifi(void *ctx, const af_wifi_config_t *cfg) {
    (void)ctx;
    fake.wifi = *cfg;
    fake.wifi_set = true;
    return !fake.fail;
}

static bool fake_save_password(void *ctx, const af_password_t *pw) {
    (void)ctx;
    if (fake.fail) {
        return false;
    }
    fake.password = *pw;
    return true;
}

static void fake_get_hostname(void *ctx, char *name, char *configured) {
    (void)ctx;
    strcpy(name, fake.in_use[0] ? fake.in_use : fake.hostname);
    strcpy(configured, fake.hostname);
}

static uint32_t fake_lookup_hostname(void *ctx, const char *name) {
    (void)ctx;
    strcpy(fake.looked_up, name);
    return fake.lookup;
}

static bool fake_set_hostname(void *ctx, const char *name) {
    (void)ctx;
    if (fake.fail) {
        return false;
    }
    strcpy(fake.hostname, name);
    return true;
}

static void fake_get_aliases(void *ctx, af_host_aliases_t *aliases) {
    (void)ctx;
    *aliases = fake.aliases;
}

static bool fake_set_aliases(void *ctx, const af_host_aliases_t *aliases) {
    (void)ctx;
    if (fake.fail) {
        return false;
    }
    fake.aliases = *aliases;
    return true;
}

static void fake_get_websites(void *ctx, af_authorised_websites_t *websites) {
    (void)ctx;
    *websites = fake.websites;
}

static bool fake_set_websites(void *ctx,
                              const af_authorised_websites_t *websites) {
    (void)ctx;
    if (fake.fail) {
        return false;
    }
    fake.websites = *websites;
    return true;
}

static size_t fake_pin_map(void *ctx, uint8_t *out) {
    (void)ctx;
    memset(out, 0, 12);
    af_put32(out, 0x101);
    return 12;
}

// TARGET's payload: IDENTIFIED, a TARGETID and one service.
static size_t fake_target(void *ctx, uint8_t *out) {
    (void)ctx;
    size_t n = AF_TARGET_HEAD + 2 + AF_SERVICE_ENTRY_LEN;
    memset(out, 0, n);
    af_put16(out + AF_TARGET_STATE_OFFSET, AF_TARGET_STATE_IDENTIFIED);
    af_put32(out + AF_TARGET_TARGETID_OFFSET, 0x2927);
    af_put16(out + AF_TARGET_HEAD, AF_SERVICE_ENTRY_LEN);
    af_put16(out + AF_TARGET_HEAD + 2, AF_SVC_GPIO);
    return n;
}

static size_t fake_boards(void *ctx, uint8_t *out) {
    (void)ctx;
    memset(out, 0, 12);
    af_put16(out, 1);
    af_put16(out + 2, 8);
    af_put32(out + 4, 1);
    return 12;
}

static void fake_get_settings(void *ctx, af_settings_t *s) {
    (void)ctx;
    *s = fake.settings;
}

static uint16_t fake_boot_window_auto(void *ctx) {
    (void)ctx;
    return 25;
}

static bool fake_board_valid(void *ctx, uint32_t board) {
    (void)ctx;
    return board == 0 || board == 0x101;
}

static bool fake_set_settings(void *ctx, const af_settings_t *s) {
    (void)ctx;
    if (fake.fail) {
        return false;
    }
    fake.settings = *s;
    return true;
}

static bool fake_ota_pending(void *ctx) {
    (void)ctx;
    return fake.ota_pending;
}

static uint32_t fake_ota_slot_size(void *ctx) {
    (void)ctx;
    return sizeof(fake.image);
}

static bool fake_ota_begin(void *ctx, uint32_t size) {
    (void)ctx;
    if (fake.fail) {
        return false;
    }
    fake.ota_begun = true;
    fake.ota_size = size;
    fake.image_len = 0;
    return true;
}

static af_ota_result_t fake_ota_write(void *ctx, const uint8_t *data,
                                      size_t len) {
    (void)ctx;
    if (fake.write_result == AF_OTA_OK) {
        memcpy(fake.image + fake.image_len, data, len);
        fake.image_len += len;
    }
    return fake.write_result;
}

static af_ota_result_t fake_ota_finish(void *ctx) {
    (void)ctx;
    fake.finishes++;
    fake.ota_begun = false;
    return fake.finish_result;
}

static void fake_ota_abort(void *ctx) {
    (void)ctx;
    fake.aborts++;
    fake.ota_begun = false;
}

static bool fake_ota_confirm(void *ctx) {
    (void)ctx;
    fake.confirms++;
    fake.ota_pending = false;
    return !fake.fail;
}

static void fake_scan_start(void *ctx) {
    (void)ctx;
    fake.scans++;
}

static void fake_scan_get(void *ctx, af_scan_t *scan) {
    (void)ctx;
    *scan = fake.scan;
}

static void fake_ap_stop(void *ctx) {
    (void)ctx;
    fake.ap_stops++;
}

static bool fake_set_wifi_ap(void *ctx, const char *ssid,
                             const char *password) {
    (void)ctx;
    if (fake.fail) {
        return false;
    }
    strcpy(fake.ap_ssid, ssid);
    strcpy(fake.ap_password, password);
    return true;
}

static int64_t fake_now(void *ctx) {
    (void)ctx;
    return fake.now;
}

static bool fake_button_running(void *ctx) {
    (void)ctx;
    return fake.button_running;
}

static void fake_extension(void *ctx, const af_core_t *core,
                           const af_caller_t *caller, uint16_t command,
                           const uint8_t *p, size_t len,
                           af_command_result_t *result) {
    (void)ctx;
    (void)p;
    fake.ext_calls++;
    fake.ext_conn = caller->conn;
    fake.ext_interface = caller->interface;
    fake.ext_restarting = core->restarting;
    fake.ext_command = command;
    fake.ext_len = len;
    result->error = AF_ERR_NO_SPACE;
}

static uint16_t fake_status_led_get(void *ctx) {
    (void)ctx;
    return fake.status_led;
}

static void fake_status_led_set(void *ctx, uint16_t mode) {
    (void)ctx;
    fake.status_led = mode;
}

static void fake_locate(void *ctx) {
    (void)ctx;
    fake.locates++;
}

static void fake_rgb_get(void *ctx, af_rgb_t *rgb) {
    (void)ctx;
    *rgb = fake.rgb;
}

static void rgb_call(char c) {
    size_t n = strlen(fake.rgb_calls);
    if (n + 1 < sizeof(fake.rgb_calls)) {
        fake.rgb_calls[n] = c;
    }
}

static af_err_t fake_rgb_save_boot(void *ctx, const uint8_t *colours,
                                   uint16_t count) {
    (void)ctx;
    rgb_call('b');
    if (fake.rgb_save_error) {
        return fake.rgb_save_error;
    }
    memcpy(fake.saved, colours, (size_t)count * AF_RGB_COLOUR_LEN);
    fake.saved_count = count;
    return 0;
}

static void fake_rgb_set(void *ctx, const uint8_t *colours, uint16_t count) {
    (void)ctx;
    rgb_call('c');
    memcpy(fake.set, colours, (size_t)count * AF_RGB_COLOUR_LEN);
    fake.set_count = count;
}

static const af_platform_t platform = {
    .get_hw_info = fake_hw_info,
    .get_fw_info = fake_fw_info,
    .get_wifi_sta = fake_wifi_sta,
    .get_wifi_ap = fake_wifi_ap,
    .set_wifi_sta = fake_set_wifi,
    .save_password = fake_save_password,
    .get_hostname = fake_get_hostname,
    .lookup_hostname = fake_lookup_hostname,
    .set_hostname = fake_set_hostname,
    .get_host_aliases = fake_get_aliases,
    .set_host_aliases = fake_set_aliases,
    .get_authorised_websites = fake_get_websites,
    .set_authorised_websites = fake_set_websites,
    .get_pin_map = fake_pin_map,
    .get_target = fake_target,
    .get_boards = fake_boards,
    .get_settings = fake_get_settings,
    .boot_window_auto = fake_boot_window_auto,
    .board_valid = fake_board_valid,
    .set_settings = fake_set_settings,
    .ota_pending = fake_ota_pending,
    .ota_slot_size = fake_ota_slot_size,
    .ota_begin = fake_ota_begin,
    .ota_write = fake_ota_write,
    .ota_finish = fake_ota_finish,
    .ota_abort = fake_ota_abort,
    .ota_confirm = fake_ota_confirm,
    .wifi_scan_start = fake_scan_start,
    .wifi_scan_get = fake_scan_get,
    .wifi_ap_stop = fake_ap_stop,
    .extension = fake_extension,
    .set_wifi_ap = fake_set_wifi_ap,
    .now_ms = fake_now,
    .button_running = fake_button_running,
    .status_led_get = fake_status_led_get,
    .status_led_set = fake_status_led_set,
    .locate = fake_locate,
    .rgb_get = fake_rgb_get,
    .rgb_save_boot = fake_rgb_save_boot,
    .rgb_set = fake_rgb_set,
};

static af_core_t cmd_core;
static uint8_t r[AF_COMMAND_REPLY_MAX];
static uint8_t q[2 + 4 + 4096 + 16];
// The connections in the command tests.
static const int conn_a, conn_b;

// S when the command tests' client has logged in, or NULL.
static const uint8_t *session_key;

static void cmd_init(void) {
    memset(&fake, 0, sizeof(fake));
    strcpy(fake.hostname, "airfrog");
    strcpy(fake.version, "0.2.0");
    iface = AF_INTERFACE_STATION;
    session_key = NULL;
    ota_key = 0;
    fake.settings =
        (af_settings_t){0, AF_BOOT_WINDOW_AUTO, 1000, 0, 3600, 10};
    core_init(&cmd_core, false);
}

// Runs a command with fields[0..len) from conn.
static af_command_result_t run_from(const void *conn, uint16_t command,
                                    const uint8_t *fields, size_t len) {
    af_put16(q, command);
    if (len) {
        memcpy(q + 2, fields, len);
    }
    af_command_result_t res;
    const af_caller_t caller = {conn, iface, session_key};
    af_command(&cmd_core, &caller, &platform, q, 2 + len, r, &res);
    return res;
}

static af_command_result_t run(uint16_t command, const uint8_t *fields,
                               size_t len) {
    return run_from(&conn_a, command, fields, len);
}

static size_t text(uint8_t *p, const char *s) {
    af_put16(p, (uint16_t)strlen(s));
    memcpy(p + 2, s, strlen(s));
    return 2 + strlen(s);
}

static bool ok(af_command_result_t res) {
    return !res.close && res.error == 0;
}

static void test_command_gets(void) {
    cmd_init();
    af_command_result_t res = run(AF_CMD_GET_HW_INFO, NULL, 0);
    CHECK(ok(res) && res.len == 36 && af_get16(r) == 5 && r[3] == 4);
    CHECK(af_get32(r + 4) == 4u << 20 && af_get32(r + 8) == 0);
    CHECK(memcmp(r + 12, "\x10\x20\x30\x40\x50\x60", 6) == 0 && af_get16(r + 18) == 2);
    // The serial number: "AF" in hex, then the factory MAC in uppercase hex.
    CHECK(memcmp(r + 20, "41460AB1C2D3E4F5", 16) == 0);

    // The running image's SHA-256, without a commit, then with one.
    for (int i = 0; i < 32; i++) {
        fake.sha256[i] = (uint8_t)(0xa0 + i);
    }
    res = run(AF_CMD_GET_FW_INFO, NULL, 0);
    CHECK(ok(res) && res.len == 53 && r[1] == 2 && af_get16(r + 4) == 1);
    CHECK(af_get16(r + 6) == 0 && af_get32(r + 8) == 0 && af_get16(r + 44) == 0);
    CHECK(memcmp(r + 12, fake.sha256, 32) == 0);
    CHECK(memcmp(r + 46, "\0\0\0", 3) == 0 && af_get16(r + 49) == 0 &&
          af_get16(r + 51) == 0);
    strcpy(fake.commit, "1a2b3c4d");
    memcpy(fake.factory_version, "\x01\x02\x03", 3);
    strcpy(fake.factory_commit, "5e6f7a8");
    strcpy(fake.bootloader_commit, "9c0d1e2");
    res = run(AF_CMD_GET_FW_INFO, NULL, 0);
    CHECK(ok(res) && res.len == 75 && af_get16(r + 44) == 8 &&
          memcmp(r + 46, "1a2b3c4d", 8) == 0);
    CHECK(memcmp(r + 54, "\x01\x02\x03", 3) == 0 && af_get16(r + 57) == 7 &&
          memcmp(r + 59, "5e6f7a8", 7) == 0);
    CHECK(af_get16(r + 66) == 7 && memcmp(r + 68, "9c0d1e2", 7) == 0);

    res = run(AF_CMD_GET_WIFI_STA, NULL, 0);
    CHECK(ok(res) && res.len == 42 + 2 + 4 && af_get16(r) == 2);
    CHECK((int8_t)r[2] == -60 && memcmp(r + 4, "\xc0\xa8\x01\x14", 4) == 0);
    CHECK(r[8] == 0xfe && af_get16(r + 24) == 0 && r[28] == 0xff);
    CHECK(af_get16(r + 26) == 0 && af_get16(r + 40) == 0);
    CHECK(af_get16(r + 42) == 4 && memcmp(r + 44, "home", 4) == 0);
    fake.wifi_password = true;
    res = run(AF_CMD_GET_WIFI_STA, NULL, 0);
    CHECK(ok(res) && af_get16(r + 26) == AF_STA_FLAG_PASSWORD);
    fake.sta_reason = AF_STA_REASON_WRONG_PASSWORD;
    res = run(AF_CMD_GET_WIFI_STA, NULL, 0);
    CHECK(ok(res) && af_get16(r) == AF_STA_STATE_FAILED && af_get16(r + 40) == 2);
    CHECK(af_get16(r + 42) == 4 && memcmp(r + 44, "home", 4) == 0);
    fake.sta_reason = 0;

    res = run(AF_CMD_GET_WIFI_AP, NULL, 0);
    CHECK(ok(res) && res.len == 24 + 2 + 12 && af_get16(r + 2) == 2);

    res = run(AF_CMD_GET_HOSTNAME, NULL, 0);
    CHECK(ok(res) && res.len == 18 && memcmp(r + 2, "airfrog", 7) == 0 &&
          memcmp(r + 11, "airfrog", 7) == 0);

    res = run(AF_CMD_GET_PIN_MAP, NULL, 0);
    CHECK(ok(res) && res.len == 12 && af_get32(r) == 0x101);

    res = run(AF_CMD_GET_BOARDS, NULL, 0);
    CHECK(ok(res) && res.len == 12 && af_get16(r) == 1 &&
          af_get32(r + 4) == 1);

    res = run(AF_CMD_GET_SETTINGS, NULL, 0);
    CHECK(ok(res) && res.len == 20 && af_get32(r) == 0);
    CHECK(af_get16(r + 4) == 0xFFFF && af_get16(r + 6) == 1000);
    CHECK(af_get16(r + 8) == 0 && af_get16(r + 10) == 25);
    CHECK(af_get32(r + 12) == 3600 && af_get16(r + 16) == 10 &&
          af_get16(r + 18) == 0);

    // A GET with fields, and unknown commands, close the connection.
    uint8_t one = 0;
    CHECK(run(AF_CMD_GET_HW_INFO, &one, 1).close);
    CHECK(run(AF_CMD_GET_SETTINGS, &one, 1).close);
    CHECK(run(AF_CMD_GET_BOARDS, &one, 1).close);
    CHECK(run(0x7F, NULL, 0).close);

    // WIFI_AP_STOP has no fields.
    res = run(AF_CMD_WIFI_AP_STOP, NULL, 0);
    CHECK(ok(res) && res.len == 0 && fake.ap_stops == 1);
    CHECK(run(AF_CMD_WIFI_AP_STOP, &one, 1).close && fake.ap_stops == 1);
    CHECK(run(0x7E01, NULL, 0).close);
}

static void test_set_wifi_sta(void) {
    uint8_t p[256];
    cmd_init();
    memset(p, 0, 20);
    size_t n = 20 + text(p + 20, "home");
    n += text(p + n, "secret123");
    af_command_result_t res = run(AF_CMD_SET_WIFI_STA, p, n);
    CHECK(ok(res) && res.len == 0 && res.after == AF_AFTER_NETWORK);
    CHECK(strcmp(fake.wifi.ssid, "home") == 0 &&
          strcmp(fake.wifi.password, "secret123") == 0);
    CHECK(fake.wifi.ipv4.mode == AF_IPV4_MODE_DHCP);

    // Static, with the addresses kept in network byte order.
    af_put16(p, 1);
    memcpy(p + 4, "\xc0\xa8\x01\x32", 4);
    memcpy(p + 8, "\xff\xff\xff\x00", 4);
    memcpy(p + 12, "\xc0\xa8\x01\x01", 4);
    res = run(AF_CMD_SET_WIFI_STA, p, n);
    CHECK(ok(res) && fake.wifi.ipv4.mode == AF_IPV4_MODE_STATIC);
    CHECK(memcmp(fake.wifi.ipv4.addr, "\xc0\xa8\x01\x32", 4) == 0);

    // A netmask whose 1 bits aren't contiguous, and address 0.
    memcpy(p + 8, "\xff\x00\xff\x00", 4);
    CHECK(run(AF_CMD_SET_WIFI_STA, p, n).error == AF_ERR_OUT_OF_RANGE);
    memset(p + 8, 0, 4);
    CHECK(run(AF_CMD_SET_WIFI_STA, p, n).error == AF_ERR_OUT_OF_RANGE);
    memcpy(p + 8, "\xff\xff\xff\x00", 4);
    memset(p + 4, 0, 4);
    CHECK(run(AF_CMD_SET_WIFI_STA, p, n).error == AF_ERR_OUT_OF_RANGE);
    af_put16(p, 2);
    CHECK(run(AF_CMD_SET_WIFI_STA, p, n).error == AF_ERR_OUT_OF_RANGE);
    af_put16(p, 0);

    // A password of 7 bytes, an empty one and one of 64.
    n = 20 + text(p + 20, "home");
    size_t base = n;
    n += text(p + n, "1234567");
    CHECK(run(AF_CMD_SET_WIFI_STA, p, n).error == AF_ERR_OUT_OF_RANGE);
    n = base + text(p + base, "");
    CHECK(ok(run(AF_CMD_SET_WIFI_STA, p, n)));
    char long_pw[65];
    memset(long_pw, 'p', 64);
    long_pw[64] = 0;
    n = base + text(p + base, long_pw);
    CHECK(run(AF_CMD_SET_WIFI_STA, p, n).error == AF_ERR_OUT_OF_RANGE);

    // An empty SSID and one of 33 bytes.
    n = 20 + text(p + 20, "");
    n += text(p + n, "");
    CHECK(run(AF_CMD_SET_WIFI_STA, p, n).error == AF_ERR_OUT_OF_RANGE);
    char long_ssid[34];
    memset(long_ssid, 's', 33);
    long_ssid[33] = 0;
    n = 20 + text(p + 20, long_ssid);
    n += text(p + n, "");
    CHECK(run(AF_CMD_SET_WIFI_STA, p, n).error == AF_ERR_OUT_OF_RANGE);

    // Wrong lengths close the connection.
    n = 20 + text(p + 20, "home");
    CHECK(run(AF_CMD_SET_WIFI_STA, p, n).close);
    n += text(p + n, "");
    CHECK(run(AF_CMD_SET_WIFI_STA, p, n + 1).close);
    CHECK(run(AF_CMD_SET_WIFI_STA, p, 19).close);
    af_put16(p + 20, 200);
    CHECK(run(AF_CMD_SET_WIFI_STA, p, 30).close);

    // Saving fails.
    n = 20 + text(p + 20, "home");
    n += text(p + n, "");
    fake.fail = true;
    res = run(AF_CMD_SET_WIFI_STA, p, n);
    CHECK(res.error == AF_ERR_INTERNAL_ERROR && res.after == AF_AFTER_NOTHING);
    fake.fail = false;

    // KEEP_PASSWORD with an empty password keeps the saved one.
    af_put16(p + 2, AF_SET_STA_FLAG_KEEP_PASSWORD);
    res = run(AF_CMD_SET_WIFI_STA, p, n);
    CHECK(ok(res) && fake.wifi.keep_password && fake.wifi.password[0] == 0);
    // KEEP_PASSWORD with a password, and a reserved flag.
    n = 20 + text(p + 20, "home");
    n += text(p + n, "secret123");
    CHECK(run(AF_CMD_SET_WIFI_STA, p, n).error == AF_ERR_OUT_OF_RANGE);
    af_put16(p + 2, 2);
    CHECK(run(AF_CMD_SET_WIFI_STA, p, n).error == AF_ERR_OUT_OF_RANGE);
    af_put16(p + 2, 0);
    res = run(AF_CMD_SET_WIFI_STA, p, n);
    CHECK(ok(res) && !fake.wifi.keep_password);
}

static void test_wifi_scan(void) {
    uint8_t f[3] = {0};
    cmd_init();
    // Reading without START doesn't start a scan.
    af_command_result_t res = run(AF_CMD_WIFI_SCAN, f, 2);
    CHECK(ok(res) && res.len == 4 && af_get16(r) == AF_SCAN_STATE_NONE &&
          af_get16(r + 2) == 0 && fake.scans == 0);
    af_put16(f, AF_SCAN_FLAG_START);
    fake.scan.state = AF_SCAN_STATE_SCANNING;
    res = run(AF_CMD_WIFI_SCAN, f, 2);
    CHECK(ok(res) && fake.scans == 1 && af_get16(r) == AF_SCAN_STATE_SCANNING);

    fake.scan.state = AF_SCAN_STATE_DONE;
    fake.scan.count = 2;
    fake.scan.networks[0] = (af_network_t){-40, AF_SCAN_SECURITY_PASSWORD, 6, "home"};
    fake.scan.networks[1] = (af_network_t){-81, AF_SCAN_SECURITY_OPEN, 11, "cafe"};
    af_put16(f, 0);
    res = run(AF_CMD_WIFI_SCAN, f, 2);
    CHECK(ok(res) && res.len == 4 + 2 * (2 + 4 + 2 + 4));
    CHECK(af_get16(r) == AF_SCAN_STATE_DONE && af_get16(r + 2) == 2);
    CHECK(af_get16(r + 4) == 10);
    CHECK((int8_t)r[6] == -40 && r[7] == 1 && r[8] == 6 && r[9] == 0);
    CHECK(af_get16(r + 10) == 4 && memcmp(r + 12, "home", 4) == 0);
    CHECK(af_get16(r + 16) == 10);
    CHECK((int8_t)r[18] == -81 && r[19] == 0 && r[20] == 11);
    CHECK(af_get16(r + 22) == 4 && memcmp(r + 24, "cafe", 4) == 0);

    // A full list of 32-byte names fits the reply.
    fake.scan.count = AF_SCAN_MAX;
    for (unsigned i = 0; i < AF_SCAN_MAX; i++) {
        fake.scan.networks[i] = (af_network_t){-50, 1, 1, ""};
        memset(fake.scan.networks[i].ssid, 'a' + (int)i, AF_SSID_MAX);
    }
    res = run(AF_CMD_WIFI_SCAN, f, 2);
    CHECK(ok(res) && res.len == 4 + AF_SCAN_MAX * (2 + 4 + 2 + AF_SSID_MAX));

    // A reserved flag, and wrong lengths.
    af_put16(f, 2);
    CHECK(run(AF_CMD_WIFI_SCAN, f, 2).error == AF_ERR_OUT_OF_RANGE);
    CHECK(run(AF_CMD_WIFI_SCAN, f, 0).close);
    CHECK(run(AF_CMD_WIFI_SCAN, f, 3).close);
}

static void test_set_password(void) {
    uint8_t p[49];
    cmd_init();
    memset(p, 0x11, 48);
    af_command_result_t res = run(AF_CMD_SET_PASSWORD, p, 48);
    CHECK(ok(res) && res.after == AF_AFTER_PASSWORD && res.len == 0);
    CHECK(cmd_core.password.set && fake.password.set);
    CHECK(memcmp(cmd_core.password.salt, p + 32, 16) == 0);

    // Removing it.
    memset(p, 0, 48);
    res = run(AF_CMD_SET_PASSWORD, p, 48);
    CHECK(ok(res) && !cmd_core.password.set);

    // A zero key with a salt.
    p[40] = 1;
    CHECK(run(AF_CMD_SET_PASSWORD, p, 48).error == AF_ERR_OUT_OF_RANGE);
    CHECK(run(AF_CMD_SET_PASSWORD, p, 47).close);
    CHECK(run(AF_CMD_SET_PASSWORD, p, 49).close);

    fake.fail = true;
    memset(p, 0x22, 48);
    res = run(AF_CMD_SET_PASSWORD, p, 48);
    CHECK(res.error == AF_ERR_INTERNAL_ERROR && !cmd_core.password.set);
}

static void test_hostname(void) {
    uint8_t p[128];
    cmd_init();
    af_command_result_t res = run(AF_CMD_SET_HOSTNAME, p, text(p, "Frog-2"));
    CHECK(ok(res) && res.after == AF_AFTER_NETWORK);
    CHECK(strcmp(fake.hostname, "Frog-2") == 0);

    const char *bad[] = {"", "-frog", "frog-", "fr_og", "frog.lan"};
    for (size_t i = 0; i < 5; i++) {
        CHECK(run(AF_CMD_SET_HOSTNAME, p, text(p, bad[i])).error ==
              AF_ERR_OUT_OF_RANGE);
    }
    char name[34];
    memset(name, 'a', 33);
    name[33] = 0;
    CHECK(run(AF_CMD_SET_HOSTNAME, p, text(p, name)).error ==
          AF_ERR_OUT_OF_RANGE);
    name[32] = 0;
    CHECK(ok(run(AF_CMD_SET_HOSTNAME, p, text(p, name))));
    CHECK(run(AF_CMD_SET_HOSTNAME, p, text(p, "frog") + 1).close);
    CHECK(run(AF_CMD_SET_HOSTNAME, p, 1).close);
    CHECK(af_hostname_valid("a") && af_hostname_valid("a-1"));

    // After a clash GET_HOSTNAME's first name is the one in use, which can
    // be longer than AF_HOSTNAME_MAX.
    strcpy(fake.hostname, name);
    snprintf(fake.in_use, sizeof(fake.in_use), "%.32s-100", name);
    res = run(AF_CMD_GET_HOSTNAME, NULL, 0);
    CHECK(ok(res) && res.len == 2 + 36 + 2 + 32 && af_get16(r) == 36 &&
          memcmp(r + 2, fake.in_use, 36) == 0 && af_get16(r + 38) == 32 &&
          memcmp(r + 40, name, 32) == 0);
    fake.in_use[0] = '\0';
}

static void test_lookup_hostname(void) {
    uint8_t p[128];
    cmd_init();
    fake.lookup = 0x9100a8c0;
    af_command_result_t res = run(AF_CMD_LOOKUP_HOSTNAME, p, text(p, "Frog"));
    CHECK(ok(res) && res.after == AF_AFTER_NOTHING && res.len == 4 &&
          memcmp(r, "\xc0\xa8\x00\x91", 4) == 0 &&
          strcmp(fake.looked_up, "Frog") == 0);
    CHECK(strcmp(fake.hostname, "Frog") != 0);
    fake.lookup = 0;
    res = run(AF_CMD_LOOKUP_HOSTNAME, p, text(p, "frog"));
    CHECK(ok(res) && res.len == 4 && af_get32(r) == 0);

    fake.looked_up[0] = '\0';
    const char *bad[] = {"", "-frog", "frog-", "fr_og", "frog.local"};
    for (size_t i = 0; i < 5; i++) {
        CHECK(run(AF_CMD_LOOKUP_HOSTNAME, p, text(p, bad[i])).error ==
              AF_ERR_OUT_OF_RANGE);
    }
    CHECK(fake.looked_up[0] == '\0');
    CHECK(run(AF_CMD_LOOKUP_HOSTNAME, p, text(p, "frog") + 1).close);
    CHECK(run(AF_CMD_LOOKUP_HOSTNAME, p, 1).close);
}

static size_t aliases_req(uint8_t *p, uint16_t count, const char *const *a,
                          size_t n) {
    af_put16(p, count);
    size_t len = 2;
    for (size_t i = 0; i < n; i++) {
        len += text(p + len, a[i]);
    }
    return len;
}

static void test_host_aliases(void) {
    uint8_t p[1200];
    cmd_init();
    af_command_result_t res = run(AF_CMD_GET_HOST_ALIASES, NULL, 0);
    CHECK(ok(res) && res.len == 2 && af_get16(r) == 0);

    const char *two[] = {"frog.example", "Rom.Lan"};
    size_t n = aliases_req(p, 2, two, 2);
    res = run(AF_CMD_SET_HOST_ALIASES, p, n);
    CHECK(ok(res) && res.after == AF_AFTER_NOTHING && fake.aliases.count == 2);
    res = run(AF_CMD_GET_HOST_ALIASES, NULL, 0);
    CHECK(ok(res) && res.len == n && memcmp(r, p, n) == 0);

    // Five aliases, a bad label and an empty label.
    const char *five[] = {"a", "b", "c", "d", "e"};
    n = aliases_req(p, 5, five, 5);
    CHECK(run(AF_CMD_SET_HOST_ALIASES, p, n).error == AF_ERR_OUT_OF_RANGE);
    const char *bad[] = {"bad_alias"};
    n = aliases_req(p, 1, bad, 1);
    CHECK(run(AF_CMD_SET_HOST_ALIASES, p, n).error == AF_ERR_OUT_OF_RANGE);
    const char *dots[] = {"a..b"};
    n = aliases_req(p, 1, dots, 1);
    CHECK(run(AF_CMD_SET_HOST_ALIASES, p, n).error == AF_ERR_OUT_OF_RANGE);
    CHECK(fake.aliases.count == 2);

    // A 253-byte name of 63-byte labels, and 254 bytes.
    char longest[255];
    memset(longest, 'a', 254);
    for (int i = 63; i < 254; i += 64) {
        longest[i] = '.';
    }
    longest[253] = 0;
    const char *one[] = {longest};
    n = aliases_req(p, 1, one, 1);
    CHECK(ok(run(AF_CMD_SET_HOST_ALIASES, p, n)));
    longest[253] = 'a';
    longest[254] = 0;
    n = aliases_req(p, 1, one, 1);
    CHECK(run(AF_CMD_SET_HOST_ALIASES, p, n).error == AF_ERR_OUT_OF_RANGE);
    // A label of 64 bytes.
    CHECK(!af_host_alias_valid(
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.b"));

    // Lengths that don't match the count close the connection.
    n = aliases_req(p, 2, two, 1);
    CHECK(run(AF_CMD_SET_HOST_ALIASES, p, n).close);
    n = aliases_req(p, 1, two, 2);
    CHECK(run(AF_CMD_SET_HOST_ALIASES, p, n).close);
    CHECK(run(AF_CMD_SET_HOST_ALIASES, p, 1).close);

    // No aliases.
    n = aliases_req(p, 0, NULL, 0);
    CHECK(ok(run(AF_CMD_SET_HOST_ALIASES, p, n)) && fake.aliases.count == 0);

    fake.fail = true;
    n = aliases_req(p, 2, two, 2);
    CHECK(run(AF_CMD_SET_HOST_ALIASES, p, n).error == AF_ERR_INTERNAL_ERROR);
}

static void test_host_alias_add_remove(void) {
    uint8_t p[300];
    cmd_init();
    CHECK(ok(run(AF_CMD_ADD_HOST_ALIAS, p, text(p, "frog.example"))));
    CHECK(fake.aliases.count == 1 &&
          strcmp(fake.aliases.alias[0], "frog.example") == 0);
    // Saved as sent, and compared ignoring case.
    CHECK(ok(run(AF_CMD_ADD_HOST_ALIAS, p, text(p, "Rom.Lan"))));
    CHECK(strcmp(fake.aliases.alias[1], "Rom.Lan") == 0);
    CHECK(run(AF_CMD_ADD_HOST_ALIAS, p, text(p, "FROG.example")).error ==
          AF_ERR_EXISTS);
    CHECK(run(AF_CMD_ADD_HOST_ALIAS, p, text(p, "bad_alias")).error ==
          AF_ERR_OUT_OF_RANGE);
    CHECK(ok(run(AF_CMD_ADD_HOST_ALIAS, p, text(p, "c"))));
    CHECK(ok(run(AF_CMD_ADD_HOST_ALIAS, p, text(p, "d"))));
    CHECK(run(AF_CMD_ADD_HOST_ALIAS, p, text(p, "e")).error ==
          AF_ERR_NO_SPACE);
    // An alias already listed is reported before a full list.
    CHECK(run(AF_CMD_ADD_HOST_ALIAS, p, text(p, "d")).error ==
          AF_ERR_EXISTS);
    CHECK(fake.aliases.count == 4);

    CHECK(ok(run(AF_CMD_REMOVE_HOST_ALIAS, p, text(p, "rom.lan"))));
    CHECK(fake.aliases.count == 3 &&
          strcmp(fake.aliases.alias[0], "frog.example") == 0 &&
          strcmp(fake.aliases.alias[1], "c") == 0 &&
          strcmp(fake.aliases.alias[2], "d") == 0);
    CHECK(run(AF_CMD_REMOVE_HOST_ALIAS, p, text(p, "rom.lan")).error ==
          AF_ERR_NO_ENTRY);
    CHECK(run(AF_CMD_REMOVE_HOST_ALIAS, p, text(p, "a..b")).error ==
          AF_ERR_OUT_OF_RANGE);
    // A field that doesn't fill the request, or runs past it, closes.
    CHECK(run(AF_CMD_ADD_HOST_ALIAS, p, text(p, "e") + 1).close);
    CHECK(run(AF_CMD_REMOVE_HOST_ALIAS, p, text(p, "c") - 1).close);
    CHECK(run(AF_CMD_ADD_HOST_ALIAS, p, 0).close);

    fake.fail = true;
    CHECK(run(AF_CMD_REMOVE_HOST_ALIAS, p, text(p, "c")).error ==
          AF_ERR_INTERNAL_ERROR);
    CHECK(fake.aliases.count == 3);
}

static void test_authorised_website_valid(void) {
    static const char *const valid[] = {
        "https://onerom.org",
        "http://onerom.org",
        "http://127.0.0.1:18091",
        "https://a-b.example.com:8443",
        "http://onerom.org:443",
        "http://0.0.0.0",
        "http://255.255.255.255:65535",
        "http://[::1]",
        "http://[::]:8080",
        "http://[fe80::1:2]",
        "http://[1:2:3:4:5:6:7:8]",
        "http://[1::]",
        "http://[1:0:0:2::]",
        "http://[::ffff:102:304]",
        "http://localhost:0",
        "http://123abc",
    };
    static const char *const invalid[] = {
        "onerom.org",
        "ftp://onerom.org",
        "https://",
        "https://OneROM.org",
        "https://onerom.org/",
        "https://onerom.org/web",
        "https://onerom.org:",
        "https://onerom.org:65536",
        "https://onerom.org:080",
        "https://onerom.org:x",
        "https://user@onerom.org",
        "https://onerom..org",
        "https://one_rom.org",
        "http://256.1.1.1",
        "http://1.2.3",
        "http://01.2.3.4",
        "http://1.2.3.4.5",
        "http://[::1",
        "http://[1:2:3:4:5:6:7:8:9]",
        "http://[1:2:3:4:5:6:7]",
        "http://[1::2::3]",
        "http://[12345::]",
        "http://[1:]",
        "http://[:1]",
        "http://[::1]x",
        "http://[::g]",
        "http://[::1]:99999",
        "https://onerom.org?x",
        "https://onerom.org:443",
        "http://onerom.org:80",
        "http://[0:0::1]",
        "http://[::0001]",
        "http://[::1:0:0:0:0]",
        "http://[1:0:2:3:4:5:6:7]:8080x",
        "http://[1::2:0:0:0:3]",
        "http://[1:0:0:2:3:4:5:6]",
    };
    for (size_t i = 0; i < sizeof(valid) / sizeof(valid[0]); i++) {
        CHECK(af_authorised_website_valid(valid[i]));
    }
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        CHECK(!af_authorised_website_valid(invalid[i]));
    }
    // https://, a host of AF_HOST_ALIAS_MAX bytes and :65535 is the longest.
    char longest[AF_AUTHORISED_WEBSITE_MAX + 2];
    strcpy(longest, "https://");
    memset(longest + 8, 'a', 253);
    for (int i = 8 + 63; i < 8 + 253; i += 64) {
        longest[i] = '.';
    }
    strcpy(longest + 8 + 253, ":65535");
    CHECK(strlen(longest) == AF_AUTHORISED_WEBSITE_MAX &&
          af_authorised_website_valid(longest));
    strcpy(longest + 8 + 253, ":655350");
    CHECK(!af_authorised_website_valid(longest));
}

static void test_authorised_websites(void) {
    uint8_t p[AF_COMMAND_REPLY_MAX + 2 + AF_AUTHORISED_WEBSITE_MAX];
    cmd_init();
    af_command_result_t res = run(AF_CMD_GET_AUTHORISED_WEBSITES, NULL, 0);
    CHECK(ok(res) && res.len == 2 && af_get16(r) == 0);
    CHECK(run(AF_CMD_GET_AUTHORISED_WEBSITES, p, 1).close);

    // SET saves in lower case, and GET returns the list.
    const char *two[] = {"https://OneROM.org", "http://127.0.0.1:18091"};
    size_t n = aliases_req(p, 2, two, 2);
    res = run(AF_CMD_SET_AUTHORISED_WEBSITES, p, n);
    CHECK(ok(res) && res.after == AF_AFTER_NOTHING &&
          fake.websites.count == 2 &&
          strcmp(fake.websites.website[0], "https://onerom.org") == 0);
    res = run(AF_CMD_GET_AUTHORISED_WEBSITES, NULL, 0);
    const char *lower[] = {"https://onerom.org", "http://127.0.0.1:18091"};
    n = aliases_req(p, 2, lower, 2);
    CHECK(ok(res) && res.len == n && memcmp(r, p, n) == 0);

    // Eight of the longest fit the reply. Nine, or an invalid one, don't
    // save.
    static char longest[AF_AUTHORISED_WEBSITES_MAX + 1]
                       [AF_AUTHORISED_WEBSITE_MAX + 1];
    const char *eight[AF_AUTHORISED_WEBSITES_MAX + 1];
    for (unsigned i = 0; i <= AF_AUTHORISED_WEBSITES_MAX; i++) {
        memset(longest[i], 'a', AF_AUTHORISED_WEBSITE_MAX);
        memcpy(longest[i], "https://", 8);
        longest[i][8] = (char)('a' + i);
        for (int k = 8 + 63; k < 8 + 253; k += 64) {
            longest[i][k] = '.';
        }
        memcpy(longest[i] + 8 + 253, ":65535", 7);
        eight[i] = longest[i];
    }
    n = aliases_req(p, 8, eight, 8);
    CHECK(n == AF_COMMAND_REPLY_MAX);
    CHECK(ok(run(AF_CMD_SET_AUTHORISED_WEBSITES, p, n)));
    res = run(AF_CMD_GET_AUTHORISED_WEBSITES, NULL, 0);
    CHECK(ok(res) && res.len == n && memcmp(r, p, n) == 0);
    n = aliases_req(p, 9, eight, 9);
    CHECK(run(AF_CMD_SET_AUTHORISED_WEBSITES, p, n).error ==
          AF_ERR_OUT_OF_RANGE);
    const char *bad[] = {"https://onerom.org/web"};
    n = aliases_req(p, 1, bad, 1);
    CHECK(run(AF_CMD_SET_AUTHORISED_WEBSITES, p, n).error ==
          AF_ERR_OUT_OF_RANGE);
    CHECK(fake.websites.count == 8);
    n = aliases_req(p, 2, two, 1);
    CHECK(run(AF_CMD_SET_AUTHORISED_WEBSITES, p, n).close);

    // ADD and REMOVE.
    CHECK(run(AF_CMD_ADD_AUTHORISED_WEBSITE, p, text(p, "https://x.org"))
              .error == AF_ERR_NO_SPACE);
    CHECK(run(AF_CMD_ADD_AUTHORISED_WEBSITE, p, text(p, longest[3])).error ==
          AF_ERR_EXISTS);
    CHECK(ok(run(AF_CMD_REMOVE_AUTHORISED_WEBSITE, p, text(p, longest[3]))));
    CHECK(fake.websites.count == 7 &&
          strcmp(fake.websites.website[3], longest[4]) == 0);
    CHECK(ok(run(AF_CMD_ADD_AUTHORISED_WEBSITE, p,
                 text(p, "HTTPS://OneROM.org"))));
    CHECK(fake.websites.count == 8 &&
          strcmp(fake.websites.website[7], "https://onerom.org") == 0);
    CHECK(run(AF_CMD_ADD_AUTHORISED_WEBSITE, p, text(p, "onerom.org"))
              .error == AF_ERR_OUT_OF_RANGE);
    CHECK(run(AF_CMD_REMOVE_AUTHORISED_WEBSITE, p,
              text(p, "https://x.org"))
              .error == AF_ERR_NO_ENTRY);
    CHECK(ok(run(AF_CMD_REMOVE_AUTHORISED_WEBSITE, p,
                 text(p, "https://ONEROM.org"))));
    CHECK(fake.websites.count == 7);
    CHECK(run(AF_CMD_REMOVE_AUTHORISED_WEBSITE, p, text(p, "x") + 2).close);

    // A website SET saved twice is removed once.
    const char *twice[] = {"http://a.b", "http://c.d", "http://A.B"};
    n = aliases_req(p, 3, twice, 3);
    CHECK(ok(run(AF_CMD_SET_AUTHORISED_WEBSITES, p, n)));
    CHECK(ok(run(AF_CMD_REMOVE_AUTHORISED_WEBSITE, p, text(p, "http://a.b"))));
    CHECK(fake.websites.count == 1 &&
          strcmp(fake.websites.website[0], "http://c.d") == 0);

    fake.fail = true;
    CHECK(run(AF_CMD_ADD_AUTHORISED_WEBSITE, p, text(p, "http://e.f")).error ==
          AF_ERR_INTERNAL_ERROR);
    CHECK(fake.websites.count == 1);
}

static void test_settings(void) {
    uint8_t p[21] = {0};
    cmd_init();
    // RECOVERY turns on over serial. test_interfaces() tests the others.
    iface = AF_INTERFACE_SERIAL;
    af_put32(p, 0x101);
    af_put16(p + 4, 10000);
    af_put16(p + 6, 0);
    af_put16(p + 8, AF_SETTINGS_FLAG_WIFI_POWER_SAVE);
    af_put32(p + 12, 60);
    af_put16(p + 16, 100);
    af_command_result_t res = run(AF_CMD_SET_SETTINGS, p, 20);
    CHECK(ok(res) && res.len == 0 && fake.settings.board == 0x101);
    CHECK(fake.settings.boot_window_ms == 10000 &&
          fake.settings.change_check_ms == 0 &&
          fake.settings.flags == AF_SETTINGS_FLAG_WIFI_POWER_SAVE);
    CHECK(fake.settings.wifi_rescan_s == 60 &&
          fake.settings.wifi_rescan_db == 100);
    af_put16(p + 8, AF_SETTINGS_FLAG_RECOVERY | AF_SETTINGS_FLAG_WIFI_POWER_SAVE);
    CHECK(ok(run(AF_CMD_SET_SETTINGS, p, 20)) && fake.settings.flags == 3);
    // SET_SETTINGS ignores GET_SETTINGS's automatic boot window.
    af_put16(p + 10, 25);
    CHECK(ok(run(AF_CMD_SET_SETTINGS, p, 20)));
    af_put16(p + 10, 0);
    af_put16(p + 8, 0);

    af_put16(p + 4, 0xFFFF);
    CHECK(ok(run(AF_CMD_SET_SETTINGS, p, 20)));
    af_put16(p + 4, 10001);
    CHECK(run(AF_CMD_SET_SETTINGS, p, 20).error == AF_ERR_OUT_OF_RANGE);
    af_put16(p + 4, 0);
    CHECK(af_boot_window_valid(0) && af_boot_window_valid(10000) &&
          af_boot_window_valid(0xFFFF));
    CHECK(!af_boot_window_valid(10001) && !af_boot_window_valid(0xFFFE));
    af_put16(p + 8, AF_SETTINGS_FLAG_STATUS_LED_DISABLED);
    CHECK(ok(run(AF_CMD_SET_SETTINGS, p, 20)) &&
          fake.settings.flags == AF_SETTINGS_FLAG_STATUS_LED_DISABLED);
    CHECK(ok(run(AF_CMD_GET_SETTINGS, NULL, 0)) &&
          af_get16(r + 8) == AF_SETTINGS_FLAG_STATUS_LED_DISABLED);
    // Reserved flags.
    af_put16(p + 8, 8);
    CHECK(run(AF_CMD_SET_SETTINGS, p, 20).error == AF_ERR_OUT_OF_RANGE);
    af_put16(p + 8, 0x8001);
    CHECK(run(AF_CMD_SET_SETTINGS, p, 20).error == AF_ERR_OUT_OF_RANGE);
    af_put16(p + 8, 1);
    af_put32(p, 1);
    CHECK(run(AF_CMD_SET_SETTINGS, p, 20).error == AF_ERR_OUT_OF_RANGE);
    CHECK(fake.settings.board == 0x101);
    CHECK(run(AF_CMD_SET_SETTINGS, p, 19).close);
    CHECK(run(AF_CMD_SET_SETTINGS, p, 21).close);

    // The rescan interval: 0, or at least 60 s. The threshold: 1 to 100 dB.
    af_put32(p, 0);
    af_put32(p + 12, 0);
    CHECK(ok(run(AF_CMD_SET_SETTINGS, p, 20)) &&
          fake.settings.wifi_rescan_s == 0);
    af_put32(p + 12, 59);
    CHECK(run(AF_CMD_SET_SETTINGS, p, 20).error == AF_ERR_OUT_OF_RANGE);
    af_put32(p + 12, 0xFFFFFFFF);
    CHECK(ok(run(AF_CMD_SET_SETTINGS, p, 20)));
    af_put16(p + 16, 0);
    CHECK(run(AF_CMD_SET_SETTINGS, p, 20).error == AF_ERR_OUT_OF_RANGE);
    af_put16(p + 16, 101);
    CHECK(run(AF_CMD_SET_SETTINGS, p, 20).error == AF_ERR_OUT_OF_RANGE);
    af_put16(p + 16, 1);
    CHECK(ok(run(AF_CMD_SET_SETTINGS, p, 20)) &&
          fake.settings.wifi_rescan_db == 1);
    // Reserved.
    af_put16(p + 18, 1);
    CHECK(run(AF_CMD_SET_SETTINGS, p, 20).error == AF_ERR_OUT_OF_RANGE);
    af_put16(p + 18, 0);

    fake.fail = true;
    CHECK(run(AF_CMD_SET_SETTINGS, p, 20).error == AF_ERR_INTERNAL_ERROR);
}

// ---------------------------------------------------------------------------
// The status LED and the RGB LED
// ---------------------------------------------------------------------------

// The interfaces the LED commands work over.
static const af_interface_t every_interface[] = {
    AF_INTERFACE_STATION, AF_INTERFACE_SERIAL, AF_INTERFACE_AP,
    AF_INTERFACE_AP_FIRST_SETUP, AF_INTERFACE_AP_BUTTON,
};

static void test_status_led(void) {
    uint8_t f[3] = {0};
    for (size_t i = 0; i < sizeof(every_interface) / sizeof(every_interface[0]);
         i++) {
        cmd_init();
        iface = every_interface[i];
        af_command_result_t res = run(AF_CMD_GET_STATUS_LED, NULL, 0);
        CHECK(ok(res) && res.len == 2 && af_get16(r) == AF_STATUS_LED_MODE_AUTO);
        for (uint16_t mode = AF_STATUS_LED_MODE_ON;; mode--) {
            af_put16(f, mode);
            res = run(AF_CMD_SET_STATUS_LED, f, 2);
            CHECK(ok(res) && res.len == 0 && fake.status_led == mode);
            res = run(AF_CMD_GET_STATUS_LED, NULL, 0);
            CHECK(ok(res) && res.len == 2 && af_get16(r) == mode);
            if (mode == AF_STATUS_LED_MODE_AUTO) {
                break;
            }
        }
        af_put16(f, AF_STATUS_LED_MODE_ON);
        CHECK(ok(run(AF_CMD_SET_STATUS_LED, f, 2)) &&
              fake.status_led == AF_STATUS_LED_MODE_ON);
        res = run(AF_CMD_LOCATE, NULL, 0);
        CHECK(ok(res) && res.len == 0 && fake.locates == 1);
        CHECK(ok(run(AF_CMD_LOCATE, NULL, 0)) && fake.locates == 2);
    }

    cmd_init();
    // Any other mode is OUT_OF_RANGE and leaves the override as it was.
    af_put16(f, AF_STATUS_LED_MODE_ON);
    run(AF_CMD_SET_STATUS_LED, f, 2);
    af_put16(f, 3);
    af_command_result_t res = run(AF_CMD_SET_STATUS_LED, f, 2);
    CHECK(res.error == AF_ERR_OUT_OF_RANGE && !res.close && res.len == 0);
    af_put16(f, 0xFFFF);
    CHECK(run(AF_CMD_SET_STATUS_LED, f, 2).error == AF_ERR_OUT_OF_RANGE);
    CHECK(fake.status_led == AF_STATUS_LED_MODE_ON);
    // Wrong lengths close the connection.
    CHECK(run(AF_CMD_GET_STATUS_LED, f, 1).close);
    CHECK(run(AF_CMD_SET_STATUS_LED, f, 0).close);
    CHECK(run(AF_CMD_SET_STATUS_LED, f, 1).close);
    CHECK(run(AF_CMD_SET_STATUS_LED, f, 3).close);
    CHECK(run(AF_CMD_LOCATE, f, 1).close && fake.locates == 0);
    CHECK(fake.status_led == AF_STATUS_LED_MODE_ON);
}

// SET_RGB's fields with count colours, colour i being (i, i + 1, i + 2).
static size_t set_rgb_fields(uint8_t *f, uint16_t flags, uint16_t count) {
    af_put16(f, flags);
    af_put16(f + 2, count);
    for (unsigned i = 0; i < count * AF_RGB_COLOUR_LEN; i++) {
        f[4 + i] = (uint8_t)(i / 3 + i % 3);
    }
    return 4 + (size_t)count * AF_RGB_COLOUR_LEN;
}

static void test_get_rgb(void) {
    for (size_t i = 0; i < sizeof(every_interface) / sizeof(every_interface[0]);
         i++) {
        cmd_init();
        iface = every_interface[i];
        fake.rgb.count = 2;
        memcpy(fake.rgb.colours, "\x01\x02\x03\x04\x05\x06", 6);
        fake.rgb.boot_count = 1;
        memcpy(fake.rgb.boot, "\x07\x08\x09", 3);
        af_command_result_t res = run(AF_CMD_GET_RGB, NULL, 0);
        CHECK(ok(res) && res.len == 4 + 6 + 2 + 3);
        CHECK(af_get16(r) == AF_RGB_MAX && af_get16(r + 2) == 2);
        CHECK(memcmp(r + 4, "\x01\x02\x03\x04\x05\x06", 6) == 0);
        CHECK(af_get16(r + 10) == 1 && memcmp(r + 12, "\x07\x08\x09", 3) == 0);
    }

    // AF_RGB_MAX of each.
    cmd_init();
    fake.rgb.count = AF_RGB_MAX;
    fake.rgb.boot_count = AF_RGB_MAX;
    memset(fake.rgb.colours, 0x11, sizeof(fake.rgb.colours));
    memset(fake.rgb.boot, 0x22, sizeof(fake.rgb.boot));
    af_command_result_t res = run(AF_CMD_GET_RGB, NULL, 0);
    size_t half = 2 + AF_RGB_MAX * AF_RGB_COLOUR_LEN;
    CHECK(ok(res) && res.len == 2 + 2 * half);
    CHECK(af_get16(r + 2) == AF_RGB_MAX && r[4] == 0x11 &&
          r[1 + half] == 0x11);
    CHECK(af_get16(r + 2 + half) == AF_RGB_MAX && r[4 + half] == 0x22 &&
          r[res.len - 1] == 0x22);
    CHECK(run(AF_CMD_GET_RGB, r, 1).close);
}

static void test_set_rgb(void) {
    static uint8_t f[4 + (AF_RGB_MAX + 2) * AF_RGB_COLOUR_LEN];
    for (size_t i = 0; i < sizeof(every_interface) / sizeof(every_interface[0]);
         i++) {
        cmd_init();
        iface = every_interface[i];
        // CURRENT sets the current colours only.
        size_t n = set_rgb_fields(f, AF_RGB_FLAG_CURRENT, 2);
        af_command_result_t res = run(AF_CMD_SET_RGB, f, n);
        CHECK(ok(res) && res.len == 0 && strcmp(fake.rgb_calls, "c") == 0);
        CHECK(fake.set_count == 2 && memcmp(fake.set, f + 4, 6) == 0);
        // BOOT stores the boot colours only.
        memset(fake.rgb_calls, 0, sizeof(fake.rgb_calls));
        n = set_rgb_fields(f, AF_RGB_FLAG_BOOT, 3);
        CHECK(ok(run(AF_CMD_SET_RGB, f, n)) && strcmp(fake.rgb_calls, "b") == 0);
        CHECK(fake.saved_count == 3 && memcmp(fake.saved, f + 4, 9) == 0);
        // Both: the boot colours are stored first.
        memset(fake.rgb_calls, 0, sizeof(fake.rgb_calls));
        n = set_rgb_fields(f, AF_RGB_FLAG_CURRENT | AF_RGB_FLAG_BOOT, 1);
        CHECK(ok(run(AF_CMD_SET_RGB, f, n)) && strcmp(fake.rgb_calls, "bc") == 0);
        CHECK(fake.saved_count == 1 && fake.set_count == 1);
    }

    cmd_init();
    // AF_RGB_MAX colours.
    size_t n = set_rgb_fields(f, AF_RGB_FLAG_CURRENT | AF_RGB_FLAG_BOOT, AF_RGB_MAX);
    CHECK(ok(run(AF_CMD_SET_RGB, f, n)) && fake.set_count == AF_RGB_MAX &&
          fake.saved_count == AF_RGB_MAX);
    CHECK(memcmp(fake.set, f + 4, AF_RGB_MAX * AF_RGB_COLOUR_LEN) == 0);

    // OUT_OF_RANGE: neither flag, a reserved flag, count 0 and count over
    // AF_RGB_MAX. None of them stores or sets anything.
    memset(fake.rgb_calls, 0, sizeof(fake.rgb_calls));
    n = set_rgb_fields(f, 0, 1);
    CHECK(run(AF_CMD_SET_RGB, f, n).error == AF_ERR_OUT_OF_RANGE);
    n = set_rgb_fields(f, AF_RGB_FLAG_CURRENT | 4, 1);
    CHECK(run(AF_CMD_SET_RGB, f, n).error == AF_ERR_OUT_OF_RANGE);
    n = set_rgb_fields(f, AF_RGB_FLAG_BOOT | 0x8000, 1);
    CHECK(run(AF_CMD_SET_RGB, f, n).error == AF_ERR_OUT_OF_RANGE);
    n = set_rgb_fields(f, AF_RGB_FLAG_CURRENT, 0);
    CHECK(run(AF_CMD_SET_RGB, f, n).error == AF_ERR_OUT_OF_RANGE);
    n = set_rgb_fields(f, AF_RGB_FLAG_BOOT, 0);
    CHECK(run(AF_CMD_SET_RGB, f, n).error == AF_ERR_OUT_OF_RANGE);
    n = set_rgb_fields(f, AF_RGB_FLAG_CURRENT | AF_RGB_FLAG_BOOT, 0);
    CHECK(run(AF_CMD_SET_RGB, f, n).error == AF_ERR_OUT_OF_RANGE);
    n = set_rgb_fields(f, AF_RGB_FLAG_BOOT, AF_RGB_MAX + 1);
    CHECK(run(AF_CMD_SET_RGB, f, n).error == AF_ERR_OUT_OF_RANGE);
    n = set_rgb_fields(f, AF_RGB_FLAG_CURRENT, AF_RGB_MAX + 1);
    CHECK(run(AF_CMD_SET_RGB, f, n).error == AF_ERR_OUT_OF_RANGE);
    CHECK(fake.rgb_calls[0] == '\0');
    CHECK(af_rgb_valid(AF_RGB_FLAG_BOOT, 1) &&
          af_rgb_valid(AF_RGB_FLAG_CURRENT, AF_RGB_MAX) &&
          !af_rgb_valid(AF_RGB_FLAG_BOOT, 0) &&
          !af_rgb_valid(AF_RGB_FLAG_CURRENT, AF_RGB_MAX + 1) &&
          !af_rgb_valid(AF_RGB_FLAG_BOOT, 0x10000) &&
          !af_rgb_valid(0, 1) && !af_rgb_valid(AF_RGB_FLAG_CURRENT, 0) &&
          !af_rgb_valid(0x0100 | AF_RGB_FLAG_BOOT, 1));

    // A length other than count's closes the connection.
    n = set_rgb_fields(f, AF_RGB_FLAG_CURRENT, 2);
    CHECK(run(AF_CMD_SET_RGB, f, n - 1).close);
    CHECK(run(AF_CMD_SET_RGB, f, n + 1).close);
    CHECK(run(AF_CMD_SET_RGB, f, 3).close);
    CHECK(run(AF_CMD_SET_RGB, f, 0).close);
    // Before the range checks.
    n = set_rgb_fields(f, 0, AF_RGB_MAX + 2);
    CHECK(run(AF_CMD_SET_RGB, f, n - 3).close);
    CHECK(fake.rgb_calls[0] == '\0');

    // A full settings storage is NO_SPACE, another failure INTERNAL_ERROR.
    // Either leaves the current colours as they were.
    fake.rgb_save_error = AF_ERR_NO_SPACE;
    n = set_rgb_fields(f, AF_RGB_FLAG_CURRENT | AF_RGB_FLAG_BOOT, 1);
    af_command_result_t res = run(AF_CMD_SET_RGB, f, n);
    CHECK(res.error == AF_ERR_NO_SPACE && !res.close &&
          strcmp(fake.rgb_calls, "b") == 0);
    fake.rgb_save_error = AF_ERR_INTERNAL_ERROR;
    res = run(AF_CMD_SET_RGB, f, n);
    CHECK(res.error == AF_ERR_INTERNAL_ERROR && strcmp(fake.rgb_calls, "bb") == 0);
    n = set_rgb_fields(f, AF_RGB_FLAG_BOOT, 1);
    CHECK(run(AF_CMD_SET_RGB, f, n).error == AF_ERR_INTERNAL_ERROR);
    // CURRENT alone doesn't store anything, so it doesn't fail.
    memset(fake.rgb_calls, 0, sizeof(fake.rgb_calls));
    n = set_rgb_fields(f, AF_RGB_FLAG_CURRENT, 1);
    CHECK(ok(run(AF_CMD_SET_RGB, f, n)) && strcmp(fake.rgb_calls, "c") == 0);
}

// Whether the stored boot colours blob[0..len) loads as one colour, off. The
// parser reads a copy exactly len bytes long so the sanitiser catches a read
// past its end.
static bool rgb_boot_default(const uint8_t *blob, size_t len) {
    uint8_t *exact = malloc(len ? len : 1);
    memcpy(exact, blob, len);
    uint8_t colours[AF_RGB_MAX][AF_RGB_COLOUR_LEN];
    memset(colours, 0xAA, sizeof(colours));
    uint16_t count = 99;
    // malloc(0) may return NULL, so len 0 reads from the end of one byte.
    af_rgb_boot_parse(len ? exact : exact + 1, len, colours[0], &count);
    free(exact);
    static const uint8_t off[AF_RGB_COLOUR_LEN] = {0};
    return count == 1 && memcmp(colours[0], off, sizeof(off)) == 0;
}

static void test_rgb_boot_parse(void) {
    static uint8_t blob[1 + (AF_RGB_MAX + 1) * AF_RGB_COLOUR_LEN];
    memset(blob, 0x55, sizeof(blob));
    uint8_t colours[AF_RGB_MAX][AF_RGB_COLOUR_LEN];
    uint16_t count;
    // A blob of the right length loads.
    for (unsigned n = 1; n <= AF_RGB_MAX; n += AF_RGB_MAX - 1) {
        blob[0] = (uint8_t)n;
        af_rgb_boot_parse(blob, 1 + n * AF_RGB_COLOUR_LEN, colours[0], &count);
        CHECK(count == n &&
              memcmp(colours, blob + 1, n * AF_RGB_COLOUR_LEN) == 0);
    }
    // The wrong length: shorter and longer than the count's, and a whole
    // colour out.
    CHECK(rgb_boot_default(blob, 0));
    blob[0] = 2;
    const size_t wrong[] = {1, 4, 6, 8, 10};
    for (size_t i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
        CHECK(rgb_boot_default(blob, wrong[i]));
    }
    blob[0] = AF_RGB_MAX;
    CHECK(rgb_boot_default(blob, sizeof(blob)));
    // Count 0, with its own length and with a colour.
    blob[0] = 0;
    CHECK(rgb_boot_default(blob, 1));
    CHECK(rgb_boot_default(blob, 1 + AF_RGB_COLOUR_LEN));
    // A count over AF_RGB_MAX with its own length.
    blob[0] = AF_RGB_MAX + 1;
    CHECK(rgb_boot_default(blob, sizeof(blob)));
}

// ---------------------------------------------------------------------------
// Firmware update
// ---------------------------------------------------------------------------

static uint8_t image[4096 * 2 + 100];

// Writes esp_app_desc_t's version into an image.
static void set_version(uint8_t *img, const char *version) {
    memset(img + AF_IMAGE_VERSION_OFFSET, 0, AF_IMAGE_VERSION_LEN);
    memcpy(img + AF_IMAGE_VERSION_OFFSET, version, strlen(version));
}

static void make_image(void) {
    for (size_t i = 0; i < sizeof(image); i++) {
        image[i] = (uint8_t)(i * 7 + 3);
    }
    af_hw_info_t info = {0};
    fake_hw_info(NULL, &info);
    af_put16(image + AF_IMAGE_MODEL_OFFSET, info.model);
    set_version(image, "0.2.0");
}

// OTA_BEGIN for data[0..size) with signature, AF_SIGNATURE_LEN bytes.
static af_command_result_t ota_begin_signed(const void *conn, uint32_t size,
                                            const uint8_t *data,
                                            const uint8_t *signature) {
    uint8_t f[AF_OTA_BEGIN_LEN];
    af_put32(f, size);
    sha(data, size, f + 4);
    memcpy(f + AF_OTA_BEGIN_SIGNATURE_OFFSET, signature, AF_SIGNATURE_LEN);
    return run_from(conn, AF_CMD_OTA_BEGIN, f, sizeof(f));
}

static af_command_result_t ota_begin(const void *conn, uint32_t size,
                                     const uint8_t *data) {
    uint8_t f[AF_OTA_BEGIN_LEN] = {0};
    af_put32(f, size);
    af_sha256_t h;
    af_sha256_init(&h);
    // A size past image is only for range checks, so its hash and signature
    // don't matter.
    size_t n = size <= sizeof(image) ? size : 0;
    af_sha256_update(&h, data, n);
    af_sha256_final(&h, f + 4);
    if (ota_key >= 0) {
        sign(f + AF_OTA_BEGIN_SIGNATURE_OFFSET, ota_key, data, n);
    }
    return run_from(conn, AF_CMD_OTA_BEGIN, f, sizeof(f));
}

static af_command_result_t ota_write(const void *conn, uint32_t offset,
                                     const uint8_t *data, size_t len) {
    static uint8_t f[4 + 4096 + 1];
    af_put32(f, offset);
    memcpy(f + 4, data, len);
    return run_from(conn, AF_CMD_OTA_WRITE, f, 4 + len);
}

// Writes image in 4096-byte parts from conn.
static bool ota_write_all(const void *conn, size_t size) {
    for (size_t o = 0; o < size; o += 4096) {
        size_t n = size - o < 4096 ? size - o : 4096;
        if (!ok(ota_write(conn, (uint32_t)o, image + o, n))) {
            return false;
        }
    }
    return true;
}

static void test_ota_update(void) {
    cmd_init();
    make_image();
    af_command_result_t res = ota_begin(&conn_a, sizeof(image), image);
    CHECK(ok(res) && res.len == 0 && fake.ota_begun &&
          fake.ota_size == sizeof(image));
    CHECK(ota_write_all(&conn_a, sizeof(image)));
    CHECK(fake.image_len == sizeof(image) &&
          memcmp(fake.image, image, sizeof(image)) == 0);
    res = run(AF_CMD_OTA_FINISH, NULL, 0);
    CHECK(ok(res) && res.len == 0 && res.after == AF_AFTER_RESTART);
    CHECK(fake.finishes == 1 && fake.aborts == 0);
    CHECK(cmd_core.ota.owner == NULL);

    // Another update can start once one has finished.
    CHECK(ok(ota_begin(&conn_b, 1, image)));
}

static void test_ota_begin_checks(void) {
    cmd_init();
    make_image();
    uint8_t f[AF_OTA_BEGIN_LEN + 1] = {0};
    CHECK(run(AF_CMD_OTA_BEGIN, f, AF_OTA_BEGIN_LEN - 1).close);
    CHECK(run(AF_CMD_OTA_BEGIN, f, AF_OTA_BEGIN_LEN + 1).close);

    af_command_result_t res = ota_begin(&conn_a, 0, image);
    CHECK(res.error == AF_ERR_OUT_OF_RANGE && !fake.ota_begun);
    res = ota_begin(&conn_a, sizeof(fake.image) + 1, image);
    CHECK(res.error == AF_ERR_OUT_OF_RANGE);
    CHECK(ok(ota_begin(&conn_a, sizeof(fake.image), image)));
    cmd_init();

    fake.fail = true;
    res = ota_begin(&conn_a, 10, image);
    CHECK(res.error == AF_ERR_INTERNAL_ERROR && cmd_core.ota.owner == NULL);
    fake.fail = false;

    // Running firmware waiting for OTA_CONFIRM.
    fake.ota_pending = true;
    res = ota_begin(&conn_a, 10, image);
    CHECK(res.error == AF_ERR_UPDATE_IN_PROGRESS && !fake.ota_begun);
    fake.ota_pending = false;

    // Another connection's update.
    CHECK(ok(ota_begin(&conn_a, 10, image)));
    res = ota_begin(&conn_b, 10, image);
    CHECK(res.error == AF_ERR_UPDATE_IN_PROGRESS);
    CHECK(cmd_core.ota.owner == &conn_a && fake.aborts == 0);

    // The same connection starts again.
    CHECK(ok(ota_write(&conn_a, 0, image, 5)));
    CHECK(ok(ota_begin(&conn_a, 20, image)));
    CHECK(fake.aborts == 1 && fake.ota_begun && fake.image_len == 0);
    CHECK(cmd_core.ota.written == 0 && cmd_core.ota.size == 20);
}

static void test_ota_write_checks(void) {
    cmd_init();
    make_image();
    // Without an update.
    CHECK(ota_write(&conn_a, 0, image, 10).close);
    CHECK(ok(ota_begin(&conn_a, 4100, image)));
    // From another connection, empty, or over max_transfer.
    CHECK(ota_write(&conn_b, 0, image, 10).close);
    CHECK(ota_write(&conn_a, 0, image, 0).close);
    CHECK(ota_write(&conn_a, 0, image, 4097).close);

    // An offset other than the end of the last write, and data past size.
    CHECK(ok(ota_write(&conn_a, 0, image, 4000)));
    af_command_result_t res = ota_write(&conn_a, 3999, image + 3999, 10);
    CHECK(res.error == AF_ERR_OUT_OF_RANGE);
    res = ota_write(&conn_a, 4001, image + 4001, 10);
    CHECK(res.error == AF_ERR_OUT_OF_RANGE);
    res = ota_write(&conn_a, 4000, image + 4000, 101);
    CHECK(res.error == AF_ERR_OUT_OF_RANGE && fake.image_len == 4000);
    // The update continues.
    CHECK(ok(ota_write(&conn_a, 4000, image + 4000, 100)));
    CHECK(ok(run(AF_CMD_OTA_FINISH, NULL, 0)));

    // Failed writes end the update.
    CHECK(ok(ota_begin(&conn_a, 400, image)));
    fake.write_result = AF_OTA_INVALID;
    res = ota_write(&conn_a, 0, image, 300);
    CHECK(res.error == AF_ERR_IMAGE_INVALID && fake.aborts == 1);
    CHECK(cmd_core.ota.owner == NULL);
    fake.write_result = AF_OTA_OK;
    CHECK(ok(ota_begin(&conn_a, 400, image)));
    fake.write_result = AF_OTA_FAILED;
    res = ota_write(&conn_a, 0, image, 300);
    CHECK(res.error == AF_ERR_INTERNAL_ERROR && fake.aborts == 2);
    CHECK(ota_write(&conn_a, 0, image, 300).close);
}

// The model number at AF_IMAGE_MODEL_OFFSET is checked once the image's
// first AF_IMAGE_HEAD_LEN bytes have arrived, and nothing is written before.
static void test_ota_model(void) {
    cmd_init();
    make_image();
    uint8_t other[AF_IMAGE_HEAD_LEN + 100];
    memcpy(other, image, sizeof(other));
    af_put16(other + AF_IMAGE_MODEL_OFFSET, 1);

    // Another model's image in one write.
    CHECK(ok(ota_begin(&conn_a, sizeof(other), other)));
    af_command_result_t res = ota_write(&conn_a, 0, other, sizeof(other));
    CHECK(res.error == AF_ERR_IMAGE_INVALID && fake.image_len == 0 &&
          fake.aborts == 1 && cmd_core.ota.owner == NULL);
    // Another model's image in parts: the write that completes its head fails.
    CHECK(ok(ota_begin(&conn_a, sizeof(other), other)));
    CHECK(ok(ota_write(&conn_a, 0, other, 100)));
    CHECK(ok(ota_write(&conn_a, 100, other + 100, 100)));
    CHECK(fake.image_len == 0);
    res = ota_write(&conn_a, 200, other + 200, 100);
    CHECK(res.error == AF_ERR_IMAGE_INVALID && fake.image_len == 0 &&
          fake.aborts == 2 && cmd_core.ota.owner == NULL);
    // The model is the last byte of the head.
    CHECK(ok(ota_begin(&conn_a, sizeof(other), other)));
    res = ota_write(&conn_a, 0, other, AF_IMAGE_HEAD_LEN - 1);
    CHECK(ok(res) && fake.image_len == 0);
    res = ota_write(&conn_a, AF_IMAGE_HEAD_LEN - 1, other + AF_IMAGE_HEAD_LEN - 1,
                    1);
    CHECK(res.error == AF_ERR_IMAGE_INVALID && fake.aborts == 3);

    // This model's image in parts: nothing is written until the head is
    // complete, then all of it is.
    CHECK(ok(ota_begin(&conn_a, sizeof(image), image)));
    CHECK(ok(ota_write(&conn_a, 0, image, 100)));
    CHECK(ok(ota_write(&conn_a, 100, image + 100, 100)));
    CHECK(fake.image_len == 0);
    CHECK(ok(ota_write(&conn_a, 200, image + 200, 200)));
    CHECK(fake.image_len == 400 && memcmp(fake.image, image, 400) == 0);
    CHECK(ok(ota_write(&conn_a, 400, image + 400, 3000)));
    CHECK(fake.image_len == 3400 && memcmp(fake.image, image, 3400) == 0);
    for (size_t o = 3400; o < sizeof(image); o += 4096) {
        size_t n = sizeof(image) - o < 4096 ? sizeof(image) - o : 4096;
        CHECK(ok(ota_write(&conn_a, (uint32_t)o, image + o, n)));
    }
    CHECK(fake.image_len == sizeof(image) &&
          memcmp(fake.image, image, sizeof(image)) == 0);
    CHECK(ok(run(AF_CMD_OTA_FINISH, NULL, 0)) && fake.finishes == 1);

    // An image shorter than its head fails at OTA_FINISH, with nothing written.
    cmd_init();
    CHECK(ok(ota_begin(&conn_a, 100, image)));
    CHECK(ok(ota_write(&conn_a, 0, image, 100)));
    res = run(AF_CMD_OTA_FINISH, NULL, 0);
    CHECK(res.error == AF_ERR_IMAGE_INVALID && fake.image_len == 0 &&
          fake.finishes == 0 && fake.aborts == 1);
}

static void test_ota_finish_checks(void) {
    cmd_init();
    make_image();
    uint8_t one = 0;
    CHECK(run(AF_CMD_OTA_FINISH, NULL, 0).close);
    CHECK(ok(ota_begin(&conn_a, 400, image)));
    CHECK(run(AF_CMD_OTA_FINISH, &one, 1).close);
    CHECK(run_from(&conn_b, AF_CMD_OTA_FINISH, NULL, 0).close);

    // Not all written.
    CHECK(ok(ota_write(&conn_a, 0, image, 399)));
    af_command_result_t res = run(AF_CMD_OTA_FINISH, NULL, 0);
    CHECK(res.error == AF_ERR_IMAGE_INVALID && res.after == AF_AFTER_NOTHING);
    CHECK(fake.aborts == 1 && fake.finishes == 0 && cmd_core.ota.owner == NULL);

    // A wrong SHA-256.
    CHECK(ok(ota_begin(&conn_a, 400, image)));
    uint8_t other[400];
    memcpy(other, image, 400);
    other[350] ^= 1;
    CHECK(ok(ota_write(&conn_a, 0, other, 400)));
    res = run(AF_CMD_OTA_FINISH, NULL, 0);
    CHECK(res.error == AF_ERR_IMAGE_INVALID && fake.finishes == 0);
    CHECK(fake.aborts == 2);

    // ESP-IDF's checks.
    CHECK(ok(ota_begin(&conn_a, 400, image)));
    CHECK(ok(ota_write(&conn_a, 0, image, 400)));
    fake.finish_result = AF_OTA_INVALID;
    res = run(AF_CMD_OTA_FINISH, NULL, 0);
    CHECK(res.error == AF_ERR_IMAGE_INVALID && fake.finishes == 1);
    CHECK(fake.aborts == 2 && cmd_core.ota.owner == NULL);
    CHECK(ok(ota_begin(&conn_a, 400, image)));
    CHECK(ok(ota_write(&conn_a, 0, image, 400)));
    fake.finish_result = AF_OTA_FAILED;
    res = run(AF_CMD_OTA_FINISH, NULL, 0);
    CHECK(res.error == AF_ERR_INTERNAL_ERROR && cmd_core.ota.owner == NULL);
}

static af_command_result_t restart_req(uint16_t mode, uint16_t reserved,
                                       uint32_t timeout_ms, size_t len) {
    uint8_t p[9] = {0};
    af_put16(p, mode);
    af_put16(p + 2, reserved);
    af_put32(p + 4, timeout_ms);
    return run(AF_CMD_RESTART, p, len);
}

static void test_restart(void) {
    cmd_init();
    make_image();
    // Immediate, with or without an update.
    af_command_result_t res = restart_req(AF_RESTART_MODE_IMMEDIATE, 0, 0, 8);
    CHECK(ok(res) && res.len == 0 && res.after == AF_AFTER_RESTART);
    CHECK(!cmd_core.restarting);
    // Immediate ignores timeout_ms.
    res = restart_req(AF_RESTART_MODE_IMMEDIATE, 0, 0xFFFFFFFF, 8);
    CHECK(ok(res) && res.after == AF_AFTER_RESTART);
    CHECK(ok(ota_begin(&conn_b, 100, image)));
    res = restart_req(AF_RESTART_MODE_IMMEDIATE, 0, 0, 8);
    CHECK(ok(res) && res.after == AF_AFTER_RESTART);

    // Graceful fails during an update, and while the firmware waits for
    // OTA_CONFIRM.
    res = restart_req(AF_RESTART_MODE_GRACEFUL, 0, 0, 8);
    CHECK(res.error == AF_ERR_UPDATE_IN_PROGRESS &&
          res.after == AF_AFTER_NOTHING && !cmd_core.restarting);
    af_command_closed(&cmd_core, &conn_b, &platform);
    fake.ota_pending = true;
    res = restart_req(AF_RESTART_MODE_GRACEFUL, 0, 0, 8);
    CHECK(res.error == AF_ERR_UPDATE_IN_PROGRESS);
    fake.ota_pending = false;

    // Out of range.
    CHECK(restart_req(2, 0, 0, 8).error == AF_ERR_OUT_OF_RANGE);
    CHECK(restart_req(0, 1, 0, 8).error == AF_ERR_OUT_OF_RANGE);
    res = restart_req(0, 0, AF_RESTART_TIMEOUT_MAX_MS + 1, 8);
    CHECK(res.error == AF_ERR_OUT_OF_RANGE);
    CHECK(restart_req(0, 0, 0, 7).close && restart_req(0, 0, 0, 9).close);
    CHECK(!cmd_core.restarting);

    // Graceful, with the default timeout and with one provided.
    res = restart_req(AF_RESTART_MODE_GRACEFUL, 0, 0, 8);
    CHECK(ok(res) && res.len == 0 && res.after == AF_AFTER_RESTART_GRACEFUL);
    CHECK(res.restart_ms == AF_RESTART_TIMEOUT_DEFAULT_MS &&
          cmd_core.restarting);
    res = restart_req(AF_RESTART_MODE_GRACEFUL, 0, AF_RESTART_TIMEOUT_MAX_MS, 8);
    CHECK(ok(res) && res.restart_ms == AF_RESTART_TIMEOUT_MAX_MS);
    // OTA_BEGIN fails while a graceful restart waits.
    res = ota_begin(&conn_a, 100, image);
    CHECK(res.error == AF_ERR_RESTARTING && !fake.ota_begun);

    // RESTART_CANCEL, then with nothing to cancel.
    res = run(AF_CMD_RESTART_CANCEL, NULL, 0);
    CHECK(ok(res) && res.len == 0 && res.after == AF_AFTER_RESTART_CANCEL);
    CHECK(!cmd_core.restarting && ok(ota_begin(&conn_a, 100, image)));
    res = run(AF_CMD_RESTART_CANCEL, NULL, 0);
    CHECK(ok(res) && !cmd_core.restarting);
    uint8_t one = 0;
    CHECK(run(AF_CMD_RESTART_CANCEL, &one, 1).close);
}

static void test_claim_restarting(void) {
    af_core_t core;
    core_init(&core, false);
    af_conn_t a, b;
    client_t ca, cb;
    af_request_t req;
    open_conn(&core, &a, &ca, NULL);
    open_conn(&core, &b, &cb, NULL);
    claim_reply(&core, &a, &ca, AF_MSG_CLAIM, 0, &req);
    CHECK(af_claim_holder(&core, 0) == &a);
    // The holder keeps the claim, and every CLAIM fails, the holder's
    // included.
    core.restarting = true;
    CHECK(af_claim_holder(&core, 100) == &a);
    claim_reply(&core, &a, &ca, AF_MSG_CLAIM, 100, &req);
    CHECK(req.reply_type == AF_MSG_ERROR &&
          af_get16(req.reply) == AF_ERR_RESTARTING && req.reply_len == 2);
    claim_reply(&core, &b, &cb, AF_MSG_CLAIM, 200, &req);
    CHECK(req.reply_type == AF_MSG_ERROR &&
          af_get16(req.reply) == AF_ERR_RESTARTING);
}

static void test_ota_closed_and_confirm(void) {
    cmd_init();
    make_image();
    CHECK(ok(ota_begin(&conn_a, 100, image)));
    af_command_closed(&cmd_core, &conn_b, &platform);
    CHECK(cmd_core.ota.owner == &conn_a && fake.aborts == 0);
    af_command_closed(&cmd_core, &conn_a, &platform);
    CHECK(cmd_core.ota.owner == NULL && fake.aborts == 1);
    CHECK(ok(ota_begin(&conn_b, 100, image)));

    uint8_t one = 0;
    CHECK(run(AF_CMD_OTA_CONFIRM, &one, 1).close);
    fake.ota_pending = true;
    af_command_result_t res = run(AF_CMD_OTA_CONFIRM, NULL, 0);
    CHECK(ok(res) && res.len == 0 && fake.confirms == 1 && !fake.ota_pending);
    CHECK(ok(run(AF_CMD_OTA_CONFIRM, NULL, 0)));
    fake.fail = true;
    CHECK(run(AF_CMD_OTA_CONFIRM, NULL, 0).error == AF_ERR_INTERNAL_ERROR);
}

// The extension commands go to the platform with the connection and whether
// a graceful restart waits.
static void test_extension_dispatch(void) {
    cmd_init();
    const uint8_t f[3] = {1, 2, 3};
    for (uint16_t cmd = AF_CMD_GET_EXTENSIONS;
         cmd <= AF_CMD_GET_EXTENSION_METADATA; cmd++) {
        fake.ext_calls = 0;
        af_command_result_t res = run_from(&conn_b, cmd, f, sizeof(f));
        CHECK(fake.ext_calls == 1 && fake.ext_command == cmd);
        CHECK(fake.ext_conn == &conn_b && fake.ext_len == sizeof(f));
        CHECK(!fake.ext_restarting && res.error == AF_ERR_NO_SPACE);
    }
    cmd_core.restarting = true;
    run(AF_CMD_EXT_BEGIN, NULL, 0);
    CHECK(fake.ext_restarting);
    fake.ext_calls = 0;
    CHECK(ok(run(AF_CMD_GET_BOARDS, NULL, 0)) && fake.ext_calls == 0);
}

// ---------------------------------------------------------------------------
// Interfaces, signatures and passwords
// ---------------------------------------------------------------------------

static const af_interface_t interfaces[] = {
    AF_INTERFACE_STATION, AF_INTERFACE_SERIAL, AF_INTERFACE_AP,
    AF_INTERFACE_AP_FIRST_SETUP, AF_INTERFACE_AP_BUTTON};
#define INTERFACES (sizeof(interfaces) / sizeof(interfaces[0]))

static void test_hello_interface(void) {
    af_core_t core;
    core_init(&core, false);
    for (size_t i = 0; i < INTERFACES; i++) {
        af_conn_t conn;
        client_t c;
        iface = interfaces[i];
        open_conn(&core, &conn, &c, NULL);
        const uint8_t *p = buf + 48;
        CHECK(af_get16(p + 44) == interfaces[i] && af_get16(p + 46) == 2);
        CHECK(memcmp(p + 48, test_keys, 64) == 0);
        CHECK(af_get16(p + 112) == strlen(TEST_MANIFEST));
        CHECK(memcmp(p + 114, TEST_MANIFEST, strlen(TEST_MANIFEST)) == 0);
    }
    iface = AF_INTERFACE_STATION;
}

// With a password, only SET_PASSWORD is accepted before LOGIN, and only over
// the access point started with the recovery button.
static void test_set_password_before_login(void) {
    af_core_t core;
    core_init(&core, true);
    uint8_t pw[2 + 48] = {0};
    af_put16(pw, AF_CMD_SET_PASSWORD);
    uint8_t get[2];
    af_put16(get, AF_CMD_GET_HOSTNAME);
    for (size_t i = 0; i < INTERFACES; i++) {
        if (interfaces[i] == AF_INTERFACE_SERIAL) {
            continue;
        }
        iface = interfaces[i];
        bool button = iface == AF_INTERFACE_AP_BUTTON;
        af_conn_t conn;
        client_t c;
        af_request_t req;
        open_conn(&core, &conn, &c, NULL);
        af_action_t act = send_req(&core, &conn, &c, AF_MSG_AIRFROG_CMD, pw,
                                   sizeof(pw), 0, &req);
        CHECK(act == (button ? AF_ACT_COMMAND : AF_ACT_CLOSE));
        CHECK(button || req.close_code == AF_CLOSE_PROTOCOL_ERROR);
        CHECK(af_session_key(&conn) == NULL);
        if (button) {
            respond(&core, &conn, &c, AF_MSG_AIRFROG_CMD, 0, 0);
        }
        open_conn(&core, &conn, &c, NULL);
        CHECK(send_req(&core, &conn, &c, AF_MSG_AIRFROG_CMD, get, sizeof(get),
                       0, &req) == AF_ACT_CLOSE);
    }
    // Once logged in, the connection has its key.
    iface = AF_INTERFACE_STATION;
    af_conn_t conn;
    client_t c;
    uint8_t ns[16];
    open_conn(&core, &conn, &c, ns);
    do_login(&core, &conn, &c, ns);
    CHECK(af_session_key(&conn) != NULL &&
          memcmp(af_session_key(&conn), c.s, 32) == 0);
}

// A logged-in client sends K XOR HMAC-SHA256(S, "password" ‖ salt).
static void test_set_password_encrypted(void) {
    static const uint8_t s_key[32] = {9, 8, 7, 6, 5};
    uint8_t k[32], salt[16], label[8 + 16], pad[32], p[48];
    memset(k, 0x42, 32);
    memset(salt, 0x24, 16);
    cmd_init();
    session_key = s_key;
    memcpy(label, "password", 8);
    memcpy(label + 8, salt, 16);
    hmac(s_key, 32, label, sizeof(label), pad);
    for (int i = 0; i < 32; i++) {
        p[i] = k[i] ^ pad[i];
    }
    memcpy(p + 32, salt, 16);
    CHECK(ok(run(AF_CMD_SET_PASSWORD, p, 48)));
    CHECK(fake.password.set && memcmp(fake.password.key, k, 32) == 0 &&
          memcmp(fake.password.salt, salt, 16) == 0);

    // Removing it: K and the salt are 0, and K is encrypted.
    memset(label + 8, 0, 16);
    hmac(s_key, 32, label, sizeof(label), pad);
    memcpy(p, pad, 32);
    memset(p + 32, 0, 16);
    CHECK(ok(run(AF_CMD_SET_PASSWORD, p, 48)) && !cmd_core.password.set);

    // Without login the key is sent as it is.
    session_key = NULL;
    memcpy(p, k, 32);
    memcpy(p + 32, salt, 16);
    CHECK(ok(run(AF_CMD_SET_PASSWORD, p, 48)));
    CHECK(memcmp(fake.password.key, k, 32) == 0);
}

static size_t wifi_sta_req(uint8_t *p) {
    memset(p, 0, 20);
    size_t n = 20;
    n += text(p + n, "home");
    n += text(p + n, "password1");
    return n;
}

static size_t settings_req(uint8_t *p, uint16_t flags) {
    memset(p, 0, 20);
    af_put16(p + 4, AF_BOOT_WINDOW_AUTO);
    af_put16(p + 8, flags);
    af_put32(p + 12, 3600);
    af_put16(p + 16, 10);
    return 20;
}

static size_t wifi_ap_req(uint8_t *p, const char *ssid, const char *password) {
    size_t n = text(p, ssid);
    return n + text(p + n, password);
}

// websocket-protocol.md's Interfaces table, row by row, over each interface.
static void test_interfaces(void) {
    uint8_t p[256];
    make_image();
    for (size_t i = 0; i < INTERFACES; i++) {
        af_interface_t at = interfaces[i];
        bool ap = at == AF_INTERFACE_AP || at == AF_INTERFACE_AP_FIRST_SETUP ||
                  at == AF_INTERFACE_AP_BUTTON;
        CHECK(af_interface_ap(at) == ap);
        cmd_init();
        iface = at;

        // SET_WIFI_STA without a password, then with one.
        af_command_result_t res = run(AF_CMD_SET_WIFI_STA, p, wifi_sta_req(p));
        CHECK(ap ? res.error == AF_ERR_NOT_PERMITTED && !fake.wifi_set &&
                       res.after == AF_AFTER_NOTHING
                 : ok(res) && fake.wifi_set);
        cmd_core.password.set = true;
        CHECK(ok(run(AF_CMD_SET_WIFI_STA, p, wifi_sta_req(p))));
        cmd_core.password.set = false;

        // Turning RECOVERY on.
        bool recovery = at == AF_INTERFACE_SERIAL ||
                        at == AF_INTERFACE_AP_FIRST_SETUP ||
                        at == AF_INTERFACE_AP_BUTTON;
        res = run(AF_CMD_SET_SETTINGS, p,
                  settings_req(p, AF_SETTINGS_FLAG_RECOVERY));
        CHECK(recovery ? ok(res) && fake.settings.flags == AF_SETTINGS_FLAG_RECOVERY
                       : res.error == AF_ERR_NOT_PERMITTED &&
                             fake.settings.flags == 0);
        // Leaving it on, and turning it off, everywhere.
        fake.settings.flags = AF_SETTINGS_FLAG_RECOVERY;
        CHECK(ok(run(AF_CMD_SET_SETTINGS, p,
                     settings_req(p, AF_SETTINGS_FLAG_RECOVERY |
                                         AF_SETTINGS_FLAG_WIFI_POWER_SAVE))));
        CHECK(fake.settings.flags == 3);
        CHECK(ok(run(AF_CMD_SET_SETTINGS, p, settings_req(p, 0))) &&
              fake.settings.flags == 0);

        // SET_WIFI_AP.
        res = run(AF_CMD_SET_WIFI_AP, p, wifi_ap_req(p, "lab", "secret12"));
        CHECK(ap ? ok(res) && res.after == AF_AFTER_AP &&
                       strcmp(fake.ap_ssid, "lab") == 0 &&
                       strcmp(fake.ap_password, "secret12") == 0
                 : res.error == AF_ERR_NOT_PERMITTED &&
                       res.after == AF_AFTER_NOTHING && fake.ap_ssid[0] == 0);

        // Firmware: serial doesn't have updates (test_serial_no_update).
        if (at == AF_INTERFACE_SERIAL) {
            continue;
        }
        ota_key = -1;
        res = ota_begin(&conn_a, sizeof(image), image);
        bool button = at == AF_INTERFACE_AP_BUTTON;
        CHECK(button ? ok(res)
                     : res.error == AF_ERR_NOT_PERMITTED && !fake.ota_begun);
        af_command_closed(&cmd_core, &conn_a, &platform);
        ota_key = 0;
        CHECK(ok(ota_begin(&conn_a, sizeof(image), image)));
        CHECK(ota_write_all(&conn_a, sizeof(image)));
        CHECK(ok(run(AF_CMD_OTA_FINISH, NULL, 0)) && fake.finishes == 1);
    }
}

static void test_set_wifi_ap(void) {
    uint8_t p[256];
    char s33[34], p64[65];
    memset(s33, 's', 33);
    s33[33] = 0;
    memset(p64, 'p', 64);
    p64[64] = 0;
    cmd_init();
    iface = AF_INTERFACE_AP;
    CHECK(run(AF_CMD_SET_WIFI_AP, p, wifi_ap_req(p, "", "secret12")).error ==
          AF_ERR_OUT_OF_RANGE);
    CHECK(run(AF_CMD_SET_WIFI_AP, p, wifi_ap_req(p, s33, "secret12")).error ==
          AF_ERR_OUT_OF_RANGE);
    CHECK(run(AF_CMD_SET_WIFI_AP, p, wifi_ap_req(p, "lab", "secret1")).error ==
          AF_ERR_OUT_OF_RANGE);
    CHECK(run(AF_CMD_SET_WIFI_AP, p, wifi_ap_req(p, "lab", p64)).error ==
          AF_ERR_OUT_OF_RANGE);
    CHECK(fake.ap_ssid[0] == 0);
    s33[32] = 0;
    p64[63] = 0;
    CHECK(ok(run(AF_CMD_SET_WIFI_AP, p, wifi_ap_req(p, s33, p64))));
    CHECK(strcmp(fake.ap_ssid, s33) == 0 && strcmp(fake.ap_password, p64) == 0);
    // Wrong lengths close the connection, over any interface.
    size_t n = wifi_ap_req(p, "lab", "secret12");
    CHECK(run(AF_CMD_SET_WIFI_AP, p, n + 1).close);
    CHECK(run(AF_CMD_SET_WIFI_AP, p, n - 1).close);
    CHECK(run(AF_CMD_SET_WIFI_AP, p, 2).close);
    iface = AF_INTERFACE_STATION;
    CHECK(run(AF_CMD_SET_WIFI_AP, p, n - 1).close);
    CHECK(run(AF_CMD_SET_WIFI_AP, p, wifi_ap_req(p, "", "x")).error ==
          AF_ERR_NOT_PERMITTED);
    iface = AF_INTERFACE_AP;
    fake.fail = true;
    n = wifi_ap_req(p, "lab", "secret12");
    CHECK(run(AF_CMD_SET_WIFI_AP, p, n).error == AF_ERR_INTERNAL_ERROR);
}

static void test_ota_signature(void) {
    uint8_t signature[AF_SIGNATURE_LEN];
    cmd_init();
    make_image();
    // Signed with the backup key.
    ota_key = 1;
    CHECK(ok(ota_begin(&conn_a, sizeof(image), image)));
    CHECK(ota_write_all(&conn_a, sizeof(image)));
    CHECK(ok(run(AF_CMD_OTA_FINISH, NULL, 0)) && fake.finishes == 1);

    // A key ID that isn't one of the keys, and a signature that is neither 0
    // nor Ed, fail on every interface.
    for (size_t i = 0; i < INTERFACES; i++) {
        iface = interfaces[i];
        sign(signature, 0, image, sizeof(image));
        signature[2] ^= 1;
        af_command_result_t res =
            ota_begin_signed(&conn_a, sizeof(image), image, signature);
        CHECK(res.error == AF_ERR_SIGNATURE_INVALID && !fake.ota_begun);
        sign(signature, 0, image, sizeof(image));
        signature[1] = 'D';
        res = ota_begin_signed(&conn_a, sizeof(image), image, signature);
        CHECK(res.error == AF_ERR_SIGNATURE_INVALID && !fake.ota_begun);
        memset(signature, 0, sizeof(signature));
        signature[73] = 1;
        res = ota_begin_signed(&conn_a, sizeof(image), image, signature);
        CHECK(res.error == AF_ERR_SIGNATURE_INVALID && !fake.ota_begun);
    }
    iface = AF_INTERFACE_STATION;

    // A refused OTA_BEGIN leaves the connection's own update as it was.
    CHECK(ok(ota_begin(&conn_a, sizeof(image), image)));
    CHECK(ok(ota_write(&conn_a, 0, image, 400)));
    signature[1] = 'D';
    CHECK(ota_begin_signed(&conn_a, 10, image, signature).error ==
          AF_ERR_SIGNATURE_INVALID);
    CHECK(cmd_core.ota.owner == &conn_a && cmd_core.ota.written == 400 &&
          fake.aborts == 0);
    af_command_closed(&cmd_core, &conn_a, &platform);

    // A signature of other bytes fails at OTA_FINISH, and nothing is
    // installed.
    static uint8_t other[sizeof(image)];
    memcpy(other, image, sizeof(image));
    other[5000] ^= 1;
    sign(signature, 0, image, sizeof(image));
    int aborts = fake.aborts;
    CHECK(ok(ota_begin_signed(&conn_a, sizeof(other), other, signature)));
    for (size_t o = 0; o < sizeof(other); o += 4096) {
        size_t n = sizeof(other) - o < 4096 ? sizeof(other) - o : 4096;
        CHECK(ok(ota_write(&conn_a, (uint32_t)o, other + o, n)));
    }
    af_command_result_t res = run(AF_CMD_OTA_FINISH, NULL, 0);
    CHECK(res.error == AF_ERR_SIGNATURE_INVALID &&
          res.after == AF_AFTER_NOTHING && fake.finishes == 1 &&
          fake.aborts == aborts + 1 && cmd_core.ota.owner == NULL);
}

// RFC 8032 section 7.1, TEST 3: a 2-byte message, added a byte at a time.
static void test_signature_vector(void) {
    uint8_t key[32], signature[AF_SIGNATURE_LEN], msg[2] = {0xaf, 0x82};
    hex("fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025", key);
    memcpy(signature, "Ed", 2);
    memcpy(signature + 2, key, 8);
    hex("6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac"
        "18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a",
        signature + 10);
    af_verify_t v;
    for (int bad = 0; bad < 3; bad++) {
        CHECK(af_verify_begin(&v, signature, key, 1) == AF_SIGNATURE_SIGNED);
        af_verify_update(&v, msg, 1);
        uint8_t last = bad == 1 ? 0x83 : 0x82;
        af_verify_update(&v, &last, 1);
        if (bad == 2) {
            af_verify_update(&v, msg, 1);
        }
        CHECK(af_verify_end(&v) == (bad == 0));
    }
    // The key is selected by its ID, the second of two here.
    uint8_t keys[64];
    memset(keys, 0x11, 32);
    memcpy(keys + 32, key, 32);
    CHECK(af_verify_begin(&v, signature, keys, 2) == AF_SIGNATURE_SIGNED &&
          v.key == keys + 32);
    af_verify_update(&v, msg, 2);
    CHECK(af_verify_end(&v));
    CHECK(af_verify_begin(&v, signature, keys, 1) == AF_SIGNATURE_BAD);
    uint8_t none[AF_SIGNATURE_LEN] = {0};
    CHECK(af_verify_begin(&v, none, keys, 2) == AF_SIGNATURE_NONE);
}

static void test_version_parse(void) {
    uint32_t v[3];
    CHECK(af_version_parse("1.22.333", 32, v) && v[0] == 1 && v[1] == 22 &&
          v[2] == 333);
    CHECK(af_version_parse("0.2.0\0junk", 32, v) && v[1] == 2);
    CHECK(af_version_parse("999999999.0.1", 32, v) && v[0] == 999999999);
    CHECK(af_version_parse("1.2.34", 5, v) && v[2] == 3);
    const char *bad[] = {"", "1.2", "1.2.3.", "1..2", ".1.2", "1.2.3.4",
                         "1.2.3-rc1", "v1.2.3", "1.2. 3", "1234567890.1.1"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK(!af_version_parse(bad[i], 32, v));
    }
}

// The image's version is checked when its head arrives.
static void test_ota_version(void) {
    static const struct {
        const char *image;
        const char *running;
        bool older;
    } cases[] = {
        {"0.2.0", "0.2.0", false},  {"0.2.1", "0.2.0", false},
        {"1.0.0", "0.9.9", false},  {"0.10.0", "0.9.0", false},
        {"0.1.9", "0.2.0", true},   {"0.2.0", "0.10.0", true},
        {"0.2.0-rc1", "0.2.0", true}, {"", "0.2.0", true},
        {"0.0.1", "dev", false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        cmd_init();
        make_image();
        strcpy(fake.version, cases[i].running);
        set_version(image, cases[i].image);
        CHECK(ok(ota_begin(&conn_a, sizeof(image), image)));
        CHECK(ok(ota_write(&conn_a, 0, image, AF_IMAGE_HEAD_LEN - 1)));
        af_command_result_t res = ota_write(&conn_a, AF_IMAGE_HEAD_LEN - 1,
                                            image + AF_IMAGE_HEAD_LEN - 1, 1);
        CHECK(cases[i].older ? res.error == AF_ERR_NOT_PERMITTED &&
                                   fake.image_len == 0 && fake.aborts == 1 &&
                                   cmd_core.ota.owner == NULL
                             : ok(res) && fake.image_len == AF_IMAGE_HEAD_LEN);
        // Over the access point started with the recovery button.
        cmd_init();
        iface = AF_INTERFACE_AP_BUTTON;
        strcpy(fake.version, cases[i].running);
        CHECK(ok(ota_begin(&conn_a, sizeof(image), image)));
        CHECK(ota_write_all(&conn_a, sizeof(image)));
        CHECK(ok(run(AF_CMD_OTA_FINISH, NULL, 0)) && fake.finishes == 1);
    }
}

// An update started over the access point started with the recovery button
// keeps its rights for its OTA_WRITE and OTA_FINISH. Once the button's 5
// minutes have ended it ends AF_INSTALL_MS after its last OTA_BEGIN or
// OTA_WRITE.
static void test_ota_button(void) {
    cmd_init();
    make_image();
    set_version(image, "0.1.0");
    iface = AF_INTERFACE_AP_BUTTON;
    fake.button_running = true;
    ota_key = -1;
    fake.now = 1000;
    CHECK(ok(ota_begin(&conn_a, sizeof(image), image)));
    // Within the 5 minutes the update doesn't end.
    fake.now += 3 * AF_INSTALL_MS;
    CHECK(!af_ota_expire(&cmd_core, &platform));
    CHECK(ok(ota_write(&conn_a, 0, image, 100)));
    // Past them.
    fake.button_running = false;
    iface = AF_INTERFACE_AP;
    fake.now += AF_INSTALL_MS + AF_INSTALL_MS / 20;
    CHECK(ota_write(&conn_a, 100, image + 100, 100).close);
    CHECK(cmd_core.ota.owner == NULL && fake.aborts == 1);
    iface = AF_INTERFACE_AP_BUTTON;
    fake.button_running = true;
    CHECK(ok(ota_begin(&conn_a, sizeof(image), image)));
    fake.button_running = false;
    iface = AF_INTERFACE_AP;
    fake.now += AF_INSTALL_MS + AF_INSTALL_MS / 20;
    CHECK(run(AF_CMD_OTA_FINISH, NULL, 0).close && fake.finishes == 0);
    CHECK(fake.aborts == 2);
    // Another connection's OTA_BEGIN 10.5 s after the last request starts.
    iface = AF_INTERFACE_AP_BUTTON;
    fake.button_running = true;
    CHECK(ok(ota_begin(&conn_a, sizeof(image), image)));
    fake.button_running = false;
    fake.now += AF_INSTALL_MS + AF_INSTALL_MS / 20;
    iface = AF_INTERFACE_STATION;
    set_version(image, "0.2.0");
    ota_key = 0;
    CHECK(ok(ota_begin(&conn_b, sizeof(image), image)) &&
          cmd_core.ota.owner == &conn_b && fake.aborts == 3);
    af_command_closed(&cmd_core, &conn_b, &platform);
    fake.aborts = 0;

    set_version(image, "0.1.0");
    ota_key = -1;
    iface = AF_INTERFACE_AP_BUTTON;
    fake.button_running = true;
    CHECK(ok(ota_begin(&conn_a, sizeof(image), image)));
    fake.button_running = false;
    iface = AF_INTERFACE_AP;
    fake.now += AF_INSTALL_MS - 1;
    CHECK(!af_ota_expire(&cmd_core, &platform));
    CHECK(ok(ota_write(&conn_a, 0, image, 400)) && fake.image_len == 400);
    fake.now += AF_INSTALL_MS - 1;
    CHECK(!af_ota_expire(&cmd_core, &platform));
    fake.now++;
    CHECK(af_ota_expire(&cmd_core, &platform));
    CHECK(cmd_core.ota.owner == NULL && fake.aborts == 1);
    CHECK(!af_ota_expire(&cmd_core, &platform));

    // Another update over the access point doesn't have the rights.
    CHECK(ota_begin(&conn_a, sizeof(image), image).error ==
          AF_ERR_NOT_PERMITTED);

    // The rights last to OTA_FINISH.
    iface = AF_INTERFACE_AP_BUTTON;
    CHECK(ok(ota_begin(&conn_a, sizeof(image), image)));
    iface = AF_INTERFACE_AP;
    CHECK(ota_write_all(&conn_a, sizeof(image)));
    CHECK(ok(run(AF_CMD_OTA_FINISH, NULL, 0)) && fake.finishes == 1);

    // An update started elsewhere doesn't end.
    set_version(image, "0.2.0");
    iface = AF_INTERFACE_STATION;
    ota_key = 0;
    CHECK(ok(ota_begin(&conn_a, sizeof(image), image)));
    fake.now += 10 * AF_INSTALL_MS;
    CHECK(!af_ota_expire(&cmd_core, &platform) &&
          cmd_core.ota.owner == &conn_a);
}

// ---------------------------------------------------------------------------
// Serial
// ---------------------------------------------------------------------------

static af_serial_t serial;
static af_serial_result_t serialres;

// Feeds text to `serial`. Returns the number of lines it completed and handles
// the last.
static int serial_send(const char *text) {
    int lines = 0;
    for (const char *c = text; *c; c++) {
        if (af_serial_feed(&serial, (uint8_t)*c)) {
            lines++;
            free(serialres.reply);
            af_serial_request(&serial, &cmd_core, &platform, &serialres);
        }
    }
    return lines;
}

// Encodes a message with the header's flags, counter and hmac as a serial line.
static void serial_line_header(char *out, uint16_t type, uint16_t flags,
                           uint8_t fill, const uint8_t *p, size_t len) {
    uint8_t msg[AF_HEADER_LEN + 64];
    memset(msg, 0, AF_HEADER_LEN);
    af_put16(msg + AF_TYPE_OFFSET, type);
    af_put16(msg + AF_FLAGS_OFFSET, flags);
    memset(msg + AF_COUNTER_OFFSET, fill, AF_HEADER_LEN - AF_COUNTER_OFFSET);
    if (len > 0) {
        memcpy(msg + AF_HEADER_LEN, p, len);
    }
    strcpy(out, AF_SERIAL_PREFIX);
    size_t n = strlen(out) +
               af_base64_encode(msg, AF_HEADER_LEN + len, out + strlen(out));
    out[n++] = '\n';
    out[n] = '\0';
}

static void serial_line(char *out, uint16_t type, const uint8_t *p, size_t len) {
    serial_line_header(out, type, 0, 0, p, len);
}

// Decodes the response line, checks its header and copies its payload to
// payload. Returns the payload's length.
static size_t serial_reply(uint16_t *type, uint8_t *payload) {
    *type = 0;
    CHECK(serialres.reply != NULL && serialres.reply_len > 5);
    if (serialres.reply == NULL) {
        return 0;
    }
    CHECK(serialres.reply[serialres.reply_len - 1] == '\n' &&
          strlen(serialres.reply) == serialres.reply_len);
    CHECK(memcmp(serialres.reply, AF_SERIAL_PREFIX, 4) == 0);
    size_t n = serialres.reply_len - 5;
    char *text = malloc(n);
    memcpy(text, serialres.reply + 4, n);
    size_t len = 0;
    bool decoded = af_base64_decode(text, n, &len) && len >= AF_HEADER_LEN;
    CHECK(decoded);
    if (!decoded) {
        free(text);
        return 0;
    }
    const uint8_t *msg = (const uint8_t *)text;
    static const uint8_t zero[AF_HEADER_LEN];
    *type = af_get16(msg + AF_TYPE_OFFSET);
    CHECK(af_get16(msg + AF_FLAGS_OFFSET) == AF_HEADER_FLAG_RESPONSE);
    CHECK(memcmp(msg + 4, zero, AF_HEADER_LEN - 4) == 0);
    memcpy(payload, msg + AF_HEADER_LEN, len - AF_HEADER_LEN);
    free(text);
    return len - AF_HEADER_LEN;
}

static void test_base64(void) {
    size_t m0;
    const char *in[] = {"", "f", "fo", "foo", "foob", "fooba", "foobar"};
    const char *out[] = {"", "Zg==", "Zm8=", "Zm9v", "Zm9vYg==", "Zm9vYmE=",
                         "Zm9vYmFy"};
    for (int i = 0; i < 7; i++) {
        char text[16];
        const uint8_t *bytes = (const uint8_t *)in[i];
        size_t n = af_base64_encode(bytes, strlen(in[i]), text);
        CHECK(n == strlen(out[i]) && memcmp(text, out[i], n) == 0);
        size_t m;
        CHECK(af_base64_decode(text, n, &m));
        CHECK(m == strlen(in[i]) && memcmp(text, in[i], m) == 0);
    }
    char bad[][9] = {"Zm9", "Zm9v=", "Zm=v", "Z===", "Zm-v", "=AAA",
                     "Zg==Zm9v"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        size_t m;
        CHECK(!af_base64_decode(bad[i], strlen(bad[i]), &m));
    }
    // Only len bytes are read.
    char part[] = "Zm9vZm9v";
    CHECK(!af_base64_decode(part, 5, &m0));
    char all[4] = {'/', '+', 'z', '0'};
    size_t m;
    CHECK(af_base64_decode(all, 4, &m) && m == 3);
    CHECK((uint8_t)all[0] == 0xff && (uint8_t)all[1] == 0xec &&
          (uint8_t)all[2] == 0xf4);
}

static void test_serial_lines(void) {
    memset(&serial, 0, sizeof(serial));
    CHECK(serial_send("I (12) log line\r\n") == 1);
    CHECK(strcmp(serial.line, "I (12) log line") == 0 || serial.len == 0);
    CHECK(serialres.reply == NULL && serialres.why[0] == '\0' && !serialres.command);
    CHECK(serial_send("\n") == 1 && serialres.reply == NULL);
    CHECK(serial_send("@af") == 0 && serial_send("\n") == 1 && serialres.reply == NULL);

    // A line of AF_SERIAL_LINE_MAX bytes, with or without a carriage return, and
    // one byte more.
    static char line[AF_SERIAL_LINE_MAX + 4];
    memset(line, 'x', AF_SERIAL_LINE_MAX);
    strcpy(line + AF_SERIAL_LINE_MAX, "\r\n");
    int got = 0;
    for (size_t i = 0; line[i]; i++) {
        got += af_serial_feed(&serial, (uint8_t)line[i]);
    }
    CHECK(got == 1 && strlen(serial.line) == AF_SERIAL_LINE_MAX);
    serial.len = 0;
    strcpy(line + AF_SERIAL_LINE_MAX, "\n");
    got = 0;
    for (size_t i = 0; line[i]; i++) {
        got += af_serial_feed(&serial, (uint8_t)line[i]);
    }
    CHECK(got == 1 && strlen(serial.line) == AF_SERIAL_LINE_MAX);
    serial.len = 0;
    strcpy(line + AF_SERIAL_LINE_MAX, "xy\n");
    got = 0;
    for (size_t i = 0; line[i]; i++) {
        got += af_serial_feed(&serial, (uint8_t)line[i]);
    }
    CHECK(got == 0 && serial.len == 0 && !serial.too_long);
    strcpy(line + AF_SERIAL_LINE_MAX, "\rx\n");
    got = 0;
    for (size_t i = 0; line[i]; i++) {
        got += af_serial_feed(&serial, (uint8_t)line[i]);
    }
    CHECK(got == 0);
    memset(line, 'x', AF_SERIAL_LINE_MAX + 1);
    strcpy(line + AF_SERIAL_LINE_MAX + 1, "\n");
    got = 0;
    for (size_t i = 0; line[i]; i++) {
        got += af_serial_feed(&serial, (uint8_t)line[i]);
    }
    CHECK(got == 0);
    // The line after one too long is read.
    CHECK(serial_send("abc\n") == 1 && strcmp(serial.line, "abc") == 0);
}

static void test_serial_messages(void) {
    cmd_init();
    memset(&serial, 0, sizeof(serial));
    char line[256];
    uint8_t msg[AF_COMMAND_REPLY_MAX];
    uint16_t type;

    // HELLO, without and with a password.
    serial_line(line, AF_MSG_HELLO, NULL, 0);
    CHECK(serial_send(line) == 1 && !serialres.command && serialres.why[0] == '\0');
    size_t n = serial_reply(&type, msg);
    CHECK(n == af_hello_len(&cmd_core) && type == AF_MSG_HELLO);
    CHECK(af_get16(msg) == AF_REVISION && af_get16(msg + 2) == 0);
    CHECK(af_get32(msg + 4) == AF_MAX_TRANSFER);
    CHECK(af_get32(msg + 40) == AF_ITERATIONS);
    // Over serial, with the release keys and the manifest's address.
    CHECK(af_get16(msg + 44) == AF_INTERFACE_SERIAL && af_get16(msg + 46) == 2);
    CHECK(memcmp(msg + 48, test_keys, 64) == 0);
    CHECK(af_get16(msg + 112) == strlen(TEST_MANIFEST) &&
          memcmp(msg + 114, TEST_MANIFEST, strlen(TEST_MANIFEST)) == 0);
    cmd_core.password.set = true;
    memset(cmd_core.password.salt, 0x5a, AF_SALT_LEN);
    CHECK(serial_send(line) == 1);
    n = serial_reply(&type, msg);
    CHECK(af_get16(msg + 2) == 1 && msg[8] == 0 && msg[23] == 0);
    CHECK(msg[24] == 0x5a && msg[39] == 0x5a);

    // TARGET works without login with a password set. Its response is the
    // current TARGET payload.
    uint8_t target[AF_COMMAND_REPLY_MAX];
    size_t target_len = fake_target(NULL, target);
    serial_line(line, AF_MSG_TARGET, NULL, 0);
    CHECK(serial_send(line) == 1 && !serialres.command && serialres.why[0] == '\0');
    n = serial_reply(&type, msg);
    CHECK(type == AF_MSG_TARGET && n == target_len);
    CHECK(memcmp(msg, target, n) == 0);

    // AIRFROG_CMD works without login with a password set.
    uint8_t cmd[2];
    af_put16(cmd, AF_CMD_GET_HOSTNAME);
    serial_line(line, AF_MSG_AIRFROG_CMD, cmd, 2);
    CHECK(serial_send(line) == 1 && serialres.command && serialres.result.error == 0);
    n = serial_reply(&type, msg);
    CHECK(type == AF_MSG_AIRFROG_CMD && n == 18);
    CHECK(memcmp(msg + 2, "airfrog", 7) == 0);

    // The request's flags, counter and hmac aren't checked.
    serial_line_header(line, AF_MSG_AIRFROG_CMD, 0xffff, 0xa5, cmd, 2);
    CHECK(serial_send(line) == 1 && serialres.command);
    n = serial_reply(&type, msg);
    CHECK(type == AF_MSG_AIRFROG_CMD && n == 18);

    uint8_t pw[2 + 48];
    af_put16(pw, AF_CMD_SET_PASSWORD);
    memset(pw + 2, 0, 48);
    serial_line(line, AF_MSG_AIRFROG_CMD, pw, sizeof(pw));
    CHECK(serial_send(line) == 1 && serialres.result.after == AF_AFTER_PASSWORD);
    CHECK(!cmd_core.password.set && !fake.password.set);
    n = serial_reply(&type, msg);
    CHECK(n == 0 && type == AF_MSG_AIRFROG_CMD);

    // ERROR.
    uint8_t name[2 + 2 + 3];
    af_put16(name, AF_CMD_SET_HOSTNAME);
    text(name + 2, "-ab");
    serial_line(line, AF_MSG_AIRFROG_CMD, name, sizeof(name));
    CHECK(serial_send(line) == 1 && serialres.command);
    n = serial_reply(&type, msg);
    CHECK(n == 2 && type == AF_MSG_ERROR && af_get16(msg) == AF_ERR_OUT_OF_RANGE);

    // Discarded lines.
    CHECK(serial_send("@af Zm9\n") == 1 && serialres.reply == NULL);
    CHECK(strcmp(serialres.why, "not base64") == 0);
    // HELLO without the header.
    CHECK(serial_send("@af AQA=\n") == 1 && serialres.reply == NULL);
    CHECK(strcmp(serialres.why, "shorter than the header") == 0);
    uint8_t one = 1;
    serial_line(line, AF_MSG_HELLO, &one, 1);
    CHECK(serial_send(line) == 1 && serialres.reply == NULL && serialres.why[0]);
    serial_line(line, AF_MSG_TARGET, &one, 1);
    CHECK(serial_send(line) == 1 && serialres.reply == NULL);
    CHECK(strcmp(serialres.why, "TARGET with a payload") == 0);
    // The messages that use or change the target, with the lengths they have
    // over the WebSocket.
    static const struct {
        uint16_t type;
        size_t len;
    } target_messages[] = {
        {AF_MSG_LOGIN, AF_LOGIN_LEN},
        {AF_MSG_IDENTIFY, AF_IDENTIFY_HEAD},
        {AF_MSG_CLAIM, 0},
        {AF_MSG_RELEASE, 0},
        {AF_MSG_TARGET_CMD, AF_TARGET_CMD_HEAD},
    };
    for (size_t i = 0; i < sizeof(target_messages) / sizeof(*target_messages);
         i++) {
        static const uint8_t zero[64];
        serial_line(line, target_messages[i].type, zero, target_messages[i].len);
        CHECK(serial_send(line) == 1 && serialres.reply == NULL && !serialres.command);
        char why[AF_SERIAL_WHY_MAX];
        snprintf(why, sizeof(why), "unsupported message type 0x%02x",
                 (unsigned)target_messages[i].type);
        CHECK(strcmp(serialres.why, why) == 0);
    }
    uint8_t ext_cmd[2 + 3] = {3, 0, 'a', 'b', 'c'};
    serial_line(line, AF_MSG_EXT_CMD, ext_cmd, sizeof(ext_cmd));
    CHECK(serial_send(line) == 1 && serialres.reply == NULL);
    CHECK(strcmp(serialres.why, "unsupported message type 0x30") == 0);
    serial_line(line, AF_MSG_AIRFROG_CMD, &one, 1);
    CHECK(serial_send(line) == 1 && serialres.reply == NULL && serialres.why[0]);
    af_put16(cmd, 0x7f);
    serial_line(line, AF_MSG_AIRFROG_CMD, cmd, 2);
    CHECK(serial_send(line) == 1 && serialres.reply == NULL && !serialres.command);
    CHECK(strstr(serialres.why, "0x7f") != NULL);
    // Prefixes that aren't exact are log.
    CHECK(serial_send("@AF AAEA\n") == 1 && serialres.why[0] == '\0');
    CHECK(serial_send(" @af AAEA\n") == 1 && serialres.why[0] == '\0');
    CHECK(serial_send("@afxAQA=\n") == 1 && serialres.reply == NULL);
    CHECK(serialres.why[0] == '\0');
    free(serialres.reply);
    serialres.reply = NULL;
}

// The firmware update commands are unknown commands over serial. They don't
// change a WebSocket connection's update.
static void test_serial_no_update(void) {
    cmd_init();
    make_image();
    memset(&serial, 0, sizeof(serial));
    char line[256];
    // Each command's fields, which are valid over the WebSocket.
    uint8_t begin[2 + 36];
    af_put16(begin, AF_CMD_OTA_BEGIN);
    af_put32(begin + 2, 10);
    af_sha256_t h;
    af_sha256_init(&h);
    af_sha256_update(&h, image, 10);
    af_sha256_final(&h, begin + 6);
    uint8_t write[2 + 4 + 10];
    af_put16(write, AF_CMD_OTA_WRITE);
    af_put32(write + 2, 0);
    memcpy(write + 6, image, 10);
    uint8_t finish[2], confirm[2];
    af_put16(finish, AF_CMD_OTA_FINISH);
    af_put16(confirm, AF_CMD_OTA_CONFIRM);
    fake.ota_pending = true;
    serial_line(line, AF_MSG_AIRFROG_CMD, confirm, sizeof(confirm));
    CHECK(serial_send(line) == 1 && serialres.reply == NULL && !serialres.command);
    CHECK(strstr(serialres.why, "0x11") != NULL);
    CHECK(fake.confirms == 0 && fake.ota_pending);
    fake.ota_pending = false;
    serial_line(line, AF_MSG_AIRFROG_CMD, begin, sizeof(begin));
    CHECK(serial_send(line) == 1 && serialres.reply == NULL && !serialres.command);
    CHECK(strstr(serialres.why, "0x0e") != NULL);
    CHECK(cmd_core.ota.owner == NULL);

    CHECK(ok(ota_begin(&conn_a, 400, image)));
    struct {
        const uint8_t *fields;
        size_t len;
    } lines[] = {{begin, sizeof(begin)},
                 {write, sizeof(write)},
                 {finish, sizeof(finish)},
                 {confirm, sizeof(confirm)}};
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        serial_line(line, AF_MSG_AIRFROG_CMD, lines[i].fields, lines[i].len);
        CHECK(serial_send(line) == 1 && serialres.reply == NULL && serialres.why[0]);
    }
    serial_line(line, AF_MSG_HELLO, NULL, 0);
    CHECK(serial_send(line) == 1 && serialres.reply != NULL);
    CHECK(cmd_core.ota.owner == &conn_a && fake.aborts == 0);
    CHECK(ok(ota_write(&conn_a, 0, image, 400)));
    CHECK(ok(run(AF_CMD_OTA_FINISH, NULL, 0)));
    free(serialres.reply);
    serialres.reply = NULL;
}

static void test_error_payloads(void) {
    uint8_t e[4 + AF_NAME_MAX];
    CHECK(af_error_payload(e, AF_ERR_TRANSFER_FAILED, NULL) == 2);
    CHECK(af_get16(e) == 4);
    CHECK(af_error_payload(e, AF_ERR_BUSY, "watchdog") == 12);
    CHECK(af_get16(e) == 1 && af_get16(e + 2) == 8);
    CHECK(af_error_payload(e, AF_ERR_BUSY, NULL) == 4);
}

static void test_image_commit_parse(void) {
    char commit[AF_COMMIT_MAX + 1];
    const uint8_t image_commit[AF_IMAGE_COMMIT_LEN] = "f68aae5";
    af_image_commit_parse(image_commit, commit);
    CHECK(strcmp(commit, "f68aae5") == 0);

    // The bytes a bootloader built without the commit has there.
    uint8_t data[AF_IMAGE_COMMIT_LEN] = {0xff, 0xff, 0xff, 0xff};
    af_image_commit_parse(data, commit);
    CHECK(commit[0] == '\0');
}

static void test_factory_info(void) {
    char project[AF_IMAGE_VERSION_LEN] = AF_FACTORY_PROJECT;
    char version_text[AF_IMAGE_VERSION_LEN] = "1.2.3";
    uint8_t image_commit[AF_IMAGE_COMMIT_LEN] = "098ec77";
    uint8_t version[3];
    char commit[AF_COMMIT_MAX + 1];
    af_factory_info(project, version_text, image_commit, version, commit);
    CHECK(memcmp(version, "\x01\x02\x03", 3) == 0 && strcmp(commit, "098ec77") == 0);

    // A full commit ID, which fills the field.
    memcpy(image_commit, "0123456789abcdef0123456789abcdef01234567", AF_IMAGE_COMMIT_LEN);
    af_factory_info(project, version_text, image_commit, version, commit);
    CHECK(strlen(commit) == AF_IMAGE_COMMIT_LEN);

    // Bytes other than a zero-padded commit, as a factory app without one has
    // there: the version is still read.
    const char *bad[] = {"", "abc", "098EC77", "v098ec7", "098ec77 ", "factory"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        memset(image_commit, 0, sizeof(image_commit));
        memcpy(image_commit, bad[i], strlen(bad[i]));
        af_factory_info(project, version_text, image_commit, version, commit);
        CHECK(commit[0] == '\0' && version[0] == 1);
    }
    memset(image_commit, 0, sizeof(image_commit));
    memcpy(image_commit, "098ec77", 7);
    image_commit[AF_IMAGE_COMMIT_LEN - 1] = 'x';
    af_factory_info(project, version_text, image_commit, version, commit);
    CHECK(commit[0] == '\0');

    // Another project's app.
    memcpy(image_commit, "098ec77", 8);
    image_commit[AF_IMAGE_COMMIT_LEN - 1] = 0;
    strcpy(project, "airfrog");
    af_factory_info(project, version_text, image_commit, version, commit);
    CHECK(memcmp(version, "\0\0\0", 3) == 0 && commit[0] == '\0');
}

int main(void) {
    RUN(test_image_commit_parse);
    RUN(test_factory_info);
    RUN(test_sha256_vectors);
    RUN(test_hmac_vectors);
    RUN(test_hello_without_password);
    RUN(test_hello_with_password);
    RUN(test_request_before_login);
    RUN(test_login);
    RUN(test_reserved_bytes_ignored);
    RUN(test_bad_hmac_after_login);
    RUN(test_counters);
    RUN(test_login_failure_and_rate_limit);
    RUN(test_login_errors);
    RUN(test_protocol_errors);
    RUN(test_ext_cmd_lengths);
    RUN(test_target_cmd_checks);
    RUN(test_picoboot_lengths);
    RUN(test_target_reply_max);
    RUN(test_claim_required);
    RUN(test_sessions_refused_when_full);
    RUN(test_login_deadline);
    RUN(test_claim);
    RUN(test_claim_timing);
    RUN(test_command_gets);
    RUN(test_set_wifi_sta);
    RUN(test_wifi_scan);
    RUN(test_set_password);
    RUN(test_hostname);
    RUN(test_lookup_hostname);
    RUN(test_host_aliases);
    RUN(test_host_alias_add_remove);
    RUN(test_authorised_website_valid);
    RUN(test_authorised_websites);
    RUN(test_settings);
    RUN(test_status_led);
    RUN(test_get_rgb);
    RUN(test_set_rgb);
    RUN(test_rgb_boot_parse);
    RUN(test_ota_update);
    RUN(test_ota_begin_checks);
    RUN(test_ota_write_checks);
    RUN(test_ota_model);
    RUN(test_ota_finish_checks);
    RUN(test_ota_closed_and_confirm);
    RUN(test_restart);
    RUN(test_claim_restarting);
    RUN(test_extension_dispatch);
    RUN(test_hello_interface);
    RUN(test_set_password_before_login);
    RUN(test_set_password_encrypted);
    RUN(test_interfaces);
    RUN(test_set_wifi_ap);
    RUN(test_ota_signature);
    RUN(test_signature_vector);
    RUN(test_version_parse);
    RUN(test_ota_version);
    RUN(test_ota_button);
    RUN(test_base64);
    RUN(test_serial_lines);
    RUN(test_serial_messages);
    RUN(test_serial_no_update);
    RUN(test_error_payloads);
    relay_tests();
    printf("%d checks, %d failed\n", checks, failures);
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
