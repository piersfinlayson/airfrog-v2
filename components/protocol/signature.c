// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

#include "signature.h"

#include <string.h>

#include "monocypher.h"

#define ALGORITHM "Ed"
#define KEY_ID_OFFSET 2u
#define ED25519_OFFSET (KEY_ID_OFFSET + AF_KEY_ID_LEN)

_Static_assert(ED25519_OFFSET + 64u == AF_SIGNATURE_LEN,
               "a signature is Ed, the key ID and the Ed25519 signature");

af_signature_kind_t af_verify_begin(af_verify_t *v, const uint8_t *signature,
                                    const uint8_t *keys, size_t count) {
    memset(v, 0, sizeof(*v));
    uint8_t any = 0;
    for (size_t i = 0; i < AF_SIGNATURE_LEN; i++) {
        any |= signature[i];
    }
    if (any == 0) {
        return AF_SIGNATURE_NONE;
    }
    if (memcmp(signature, ALGORITHM, 2) != 0) {
        return AF_SIGNATURE_BAD;
    }
    for (size_t i = 0; i < count; i++) {
        const uint8_t *key = keys + i * AF_RELEASE_KEY_LEN;
        if (memcmp(signature + KEY_ID_OFFSET, key, AF_KEY_ID_LEN) == 0) {
            v->key = key;
        }
    }
    if (!v->key) {
        return AF_SIGNATURE_BAD;
    }
    memcpy(v->signature, signature + ED25519_OFFSET, 64);
    // Ed25519's h is SHA-512(R ‖ A ‖ M).
    crypto_sha512_init(&v->hash);
    crypto_sha512_update(&v->hash, v->signature, 32);
    crypto_sha512_update(&v->hash, v->key, AF_RELEASE_KEY_LEN);
    return AF_SIGNATURE_SIGNED;
}

void af_verify_update(af_verify_t *v, const void *data, size_t len) {
    crypto_sha512_update(&v->hash, data, len);
}

bool af_verify_end(af_verify_t *v) {
    uint8_t hash[64];
    uint8_t h[32];
    crypto_sha512_final(&v->hash, hash);
    crypto_eddsa_reduce(h, hash);
    return crypto_eddsa_check_equation(v->signature, v->key, h) == 0;
}
