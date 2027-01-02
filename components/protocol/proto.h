// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The Airfrog WebSocket Protocol (AWP), docs/websocket-protocol.md: framing,
// the counters and hmac, login, the claim and request checks. It doesn't
// depend on ESP-IDF.
//
// A message buffer holds the AF_HEADER_LEN-byte frame header followed by the
// payload. The caller owns one af_core_t and an af_conn_t per connection, and
// calls every function from one task. The claim functions can also be called
// from another task when af_core_t's lock is set.

#ifndef AF_PROTO_H
#define AF_PROTO_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "airfrog_awp.h"
#include "airfrog_image.h"
#include "sha256.h"
#include "signature.h"

// The PBKDF2 iteration count of a password Airfrog stores.
#define AF_ITERATIONS 100000u

#define AF_MAX_TRANSFER 4096u

// TARGET_CMD's service and operation, then a PICOBOOT COMMAND's timeout_ms,
// packet and OUT data.
#define AF_MAX_REQUEST \
    (AF_HEADER_LEN + AF_TARGET_CMD_HEAD + AF_PICOBOOT_HEAD + AF_MAX_TRANSFER)
_Static_assert(AF_MAX_REQUEST >= AF_HEADER_LEN + 2u + AF_EXT_NAME_MAX +
                                     AF_MAX_TRANSFER_MIN,
               "EXT_CMD with the longest name and data fits a request");

// BUSY's extension name and a terminator.
#define AF_NAME_MAX (AF_EXT_NAME_MAX + 1u)

#define AF_MAX_SESSIONS 16u

// With a password set, a session that hasn't logged in this long after HELLO is
// closed, so connections that never log in can't hold every session.
#define AF_LOGIN_MS 5000

typedef struct af_password {
    bool set;
    uint8_t key[AF_KEY_LEN];
    uint8_t salt[AF_SALT_LEN];
} af_password_t;

// owner is the af_conn_t with the claim, or NULL. module is the id of the
// extension module with the claim, or 0. At most one is set.
typedef struct af_claim {
    const void *owner;
    uint32_t module;
    // The module's extension name while module is set.
    char module_name[AF_NAME_MAX];
    // The owner has a request the claim covers and hasn't had its response.
    bool in_request;
    int64_t last_reply_ms;
    // The claim's number while it is held, from count, the claims taken.
    uint32_t number;
    uint32_t count;
} af_claim_t;

typedef struct af_conn {
    uint64_t rx_counter;
    uint64_t tx_counter;
    uint8_t ns[AF_NONCE_LEN];
    uint8_t session_key[AF_KEY_LEN];
    bool rx_signed;
    bool tx_signed;
    // Past login, or Airfrog didn't have a password at HELLO.
    bool ready;
    bool pending;
    uint16_t pending_type;
    // The pending request renews the claim with its response.
    bool pending_claim;
    // A session, from af_open() until af_closed().
    bool open;
    int64_t hello_ms;
} af_conn_t;

// The start of a firmware image that contains its version and model number.
#define AF_IMAGE_HEAD_LEN (AF_IMAGE_MODEL_OFFSET + 2u)
// esp_app_desc_t's version, after the image header and the first segment's
// header.
#define AF_IMAGE_VERSION_OFFSET 48u
#define AF_IMAGE_VERSION_LEN 32u
_Static_assert(AF_IMAGE_VERSION_OFFSET + AF_IMAGE_VERSION_LEN <=
                   AF_IMAGE_HEAD_LEN,
               "the image's head contains its version");

// A firmware update. owner is the connection that started it, or NULL.
typedef struct af_ota {
    const void *owner;
    uint32_t size;
    // Bytes received. The first AF_IMAGE_HEAD_LEN are held in head, and
    // aren't written until the image's model and version are checked.
    uint32_t written;
    uint8_t head[AF_IMAGE_HEAD_LEN];
    uint8_t sha256[AF_SHA256_LEN];
    af_sha256_t hash;
    // Started over the access point started with the recovery button, whose
    // rights the update keeps after the button's 5 minutes.
    bool button;
    bool signed_image;
    af_verify_t verify;
    // The last OTA_BEGIN or OTA_WRITE.
    int64_t last_ms;
} af_ota_t;

typedef struct af_core {
    af_password_t password;
    // The release keys, key_count of AF_RELEASE_KEY_LEN bytes each, the
    // release key first, and the Airfrog manifest's address.
    const uint8_t *keys;
    size_t key_count;
    const char *manifest_url;
    af_claim_t claim;
    af_ota_t ota;
    // A graceful RESTART is waiting. CLAIM, OTA_BEGIN and EXT_BEGIN fail
    // with RESTARTING.
    atomic_bool restarting;
    // Called around every use of claim, which an extension module's task
    // shares. NULL when one task uses it.
    void (*lock)(void);
    void (*unlock)(void);
    void (*random)(void *buf, size_t len);
    unsigned login_failures;
    int64_t login_blocked_until_ms;
    af_conn_t conns[AF_MAX_SESSIONS];
} af_core_t;

// The connection a request comes from.
typedef struct af_caller {
    // The connection, or the serial port.
    const void *conn;
    af_interface_t interface;
    // S, the connection's key, when the client has logged in, or NULL.
    const uint8_t *session_key;
} af_caller_t;

typedef enum af_action {
    // Close the connection with close_code.
    AF_ACT_CLOSE,
    // Respond with reply_type and reply[0..reply_len).
    AF_ACT_REPLY,
    // Respond with TARGET.
    AF_ACT_TARGET,
    // Run the AIRFROG_CMD in payload.
    AF_ACT_COMMAND,
    // Pass the IDENTIFY or TARGET_CMD in payload to the target.
    AF_ACT_TARGET_REQUEST,
    // Respond to the EXT_CMD in payload.
    AF_ACT_EXT_CMD,
} af_action_t;

#define AF_REPLY_MAX (4u + AF_NAME_MAX + AF_PROOF_LEN)
#define AF_CLOSE_REASON_MAX 12u

typedef struct af_request {
    af_action_t action;
    uint16_t close_code;
    // The close message's reason, or empty.
    char close_reason[AF_CLOSE_REASON_MAX];
    uint16_t type;
    // The request's payload, inside the message.
    const uint8_t *payload;
    size_t len;
    // For AF_ACT_TARGET_REQUEST, the number of the claim the request runs
    // under, or 0 when its service doesn't require the claim.
    uint32_t claim;
    uint16_t reply_type;
    uint8_t reply[AF_REPLY_MAX];
    size_t reply_len;
} af_request_t;

// HELLO's payload length.
size_t af_hello_len(const af_core_t *core);

// Starts a connection over interface. Writes HELLO, sealed, to msg, which
// holds at least AF_HEADER_LEN + af_hello_len() bytes. Returns the message
// length.
size_t af_hello(af_core_t *core, af_conn_t *conn, af_interface_t interface,
                int64_t now_ms, uint8_t *msg);

// Writes HELLO's payload, af_hello_len() bytes, with ns as its ns.
void af_hello_payload(const af_core_t *core, const uint8_t *ns,
                      af_interface_t interface, uint8_t *p);

// Opens a session in core->conns and writes its HELLO as af_hello() does.
// Returns NULL when every session is open. The caller then closes the
// connection with AF_CLOSE_TOO_MANY_CONNECTIONS.
af_conn_t *af_open(af_core_t *core, af_interface_t interface, int64_t now_ms,
                   uint8_t *msg, size_t *len);

// The session's index in core->conns.
size_t af_index(const af_core_t *core, const af_conn_t *conn);

// Whether the session is to be closed with AF_CLOSE_LOGIN_TIMEOUT.
bool af_login_overdue(const af_conn_t *conn, int64_t now_ms);

// Checks a received message, from a connection over interface now, and sets
// the action to run.
void af_receive(af_core_t *core, af_conn_t *conn, af_interface_t interface,
                const uint8_t *msg, size_t len, int64_t now_ms,
                af_request_t *req);

// The connection's key S once its client has logged in, otherwise NULL.
const uint8_t *af_session_key(const af_conn_t *conn);

// Seals the response to the pending request. The payload is at
// msg + AF_HEADER_LEN. Returns the message length.
size_t af_reply(af_core_t *core, af_conn_t *conn, uint8_t *msg, uint16_t type,
                size_t payload_len, int64_t now_ms);

// Seals a message sent without a request.
size_t af_push(af_conn_t *conn, uint8_t *msg, uint16_t type,
               size_t payload_len);

// Writes an ERROR payload and returns its length. buf holds at least
// 4 + AF_NAME_MAX bytes. extension is BUSY's extension name, or NULL when a
// client holds the claim.
size_t af_error_payload(uint8_t *buf, af_err_t code, const char *extension);

// Whether the service's operation requires the claim.
bool af_operation_claimed(uint16_t service, uint16_t op);

typedef enum af_check {
    AF_CHECK_OK,
    // An unknown operation or a wrong field length.
    AF_CHECK_CLOSE,
    // An unknown service.
    AF_CHECK_NOT_OFFERED,
} af_check_t;

// Checks a TARGET_CMD's operation and the length of its fields f[0..n).
// Range checks are the target's.
af_check_t af_target_cmd_check(uint16_t service, uint16_t op,
                               const uint8_t *f, size_t n);

// The longest payload af_target_run() writes in reply to the IDENTIFY or
// TARGET_CMD payload req[0..len) of message type type, or an ERROR's if that
// is longer. af_receive() or af_target_cmd_check() has accepted the payload.
size_t af_target_reply_max(uint16_t type, const uint8_t *req, size_t len);

// Whether TARGET's payload report[0..len) lists the service and operation.
bool af_target_offers(const uint8_t *report, size_t len, uint16_t service,
                      uint16_t op);

// The connection holding the claim, or NULL.
const af_conn_t *af_claim_holder(const af_core_t *core, int64_t now_ms);
bool af_claim_held(const af_core_t *core, const void *owner, int64_t now_ms);
void af_claim_release(af_core_t *core, const void *owner);

// The number of the claim held by a connection or a module, or 0 when
// nobody holds it.
uint32_t af_claim_number(const af_core_t *core, int64_t now_ms);

// Claims the target for the extension module id, which isn't 0, whose
// extension is name.
// The claim doesn't end until af_claim_module_release(). Returns 0,
// AF_ERR_BUSY or AF_ERR_RESTARTING.
af_err_t af_claim_module(af_core_t *core, uint32_t id, const char *name,
                         int64_t now_ms);

// The number of the claim the module holds, or 0.
uint32_t af_claim_module_number(const af_core_t *core, uint32_t id);

// Ends the module's claim. Returns its number, or 0 when the module didn't
// hold the claim.
uint32_t af_claim_module_release(af_core_t *core, uint32_t id);

// Called when a connection closes. It frees the session.
void af_closed(af_core_t *core, af_conn_t *conn);

uint32_t af_get32(const uint8_t *p);
void af_put32(uint8_t *p, uint32_t v);
uint16_t af_get16(const uint8_t *p);
void af_put16(uint8_t *p, uint16_t v);
// Writes s as a variable-length field and returns the field's length.
size_t af_put_text(uint8_t *p, const char *s);

#endif
