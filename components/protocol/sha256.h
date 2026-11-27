// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// SHA-256 and HMAC-SHA256, FIPS 180-4 and RFC 2104.

#ifndef AF_SHA256_H
#define AF_SHA256_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AF_SHA256_LEN 32
#define AF_SHA256_BLOCK 64

typedef struct af_sha256 {
    uint32_t h[8];
    uint64_t len;
    uint8_t block[AF_SHA256_BLOCK];
    size_t used;
} af_sha256_t;

void af_sha256_init(af_sha256_t *ctx);
void af_sha256_update(af_sha256_t *ctx, const void *data, size_t len);
void af_sha256_final(af_sha256_t *ctx, uint8_t out[AF_SHA256_LEN]);

typedef struct af_hmac {
    af_sha256_t inner;
    uint8_t opad_key[AF_SHA256_BLOCK];
} af_hmac_t;

void af_hmac_init(af_hmac_t *ctx, const uint8_t *key, size_t key_len);
void af_hmac_update(af_hmac_t *ctx, const void *data, size_t len);
void af_hmac_final(af_hmac_t *ctx, uint8_t out[AF_SHA256_LEN]);

// Compares in a time that doesn't depend on where a and b differ.
bool af_equal(const uint8_t *a, const uint8_t *b, size_t len);

#endif
