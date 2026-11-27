// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Checks an image's signature against Airfrog's release keys as the image
// arrives, so the image is never held in memory. A signature is minisign's
// legacy Ed25519 signature: "Ed", the key ID, which is the key's first 8
// bytes, then the 64-byte signature.

#ifndef AF_SIGNATURE_H
#define AF_SIGNATURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "airfrog_awp.h"
#include "monocypher-ed25519.h"

#define AF_KEY_ID_LEN 8u

typedef enum af_signature_kind {
    // 74 zero bytes.
    AF_SIGNATURE_NONE,
    // Signed with one of the keys. The check has started.
    AF_SIGNATURE_SIGNED,
    // Neither, or signed with a key that isn't one of the keys.
    AF_SIGNATURE_BAD,
} af_signature_kind_t;

typedef struct af_verify {
    crypto_sha512_ctx hash;
    uint8_t signature[64];
    const uint8_t *key;
} af_verify_t;

// Reads signature, AF_SIGNATURE_LEN bytes. For a signature by one of keys,
// count keys of AF_RELEASE_KEY_LEN bytes each, starts the check in v.
af_signature_kind_t af_verify_begin(af_verify_t *v, const uint8_t *signature,
                                    const uint8_t *keys, size_t count);

// Adds the image's next len bytes.
void af_verify_update(af_verify_t *v, const void *data, size_t len);

// Whether the signature is of the bytes added.
bool af_verify_end(af_verify_t *v);

#endif
