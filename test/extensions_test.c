// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Host tests of components/extensions/extensions.c against a fake image
// partition, saved list and saved values, and of the extension commands
// through af_command() and over serial.

#include <stdlib.h>
#include <string.h>

#include "check.h"
#include "command.h"
#include "ext_command.h"
#include "extensions.h"
#include "serial.h"
#include "sha256.h"

int failures;
int checks;
const char *current;

// Room for the most extensions and an update of one.
#define SECTORS (2u * AF_EXTENSIONS_MAX)
#define PART_SIZE (SECTORS * AF_EXT_SECTOR)
#define LIST_MAX 4096u
#define VALUES_MAX 32u
#define NO_CRASH (-1)

// fake_t's fail_load.
#define LOAD_LENGTH 1
#define LOAD_DATA 2

// NOR flash: erase sets bytes to 0xFF and a write can only clear bits.
// From the crash_at'th call that changes state, every such call fails
// without effect, as after a power loss.
typedef struct fake {
    uint8_t flash[PART_SIZE];
    uint8_t list[LIST_MAX];
    size_t list_len;
    char values[VALUES_MAX][AF_EXT_NS_MAX];
    int64_t now;
    int changes;
    int crash_at;
    bool fail_save;
    bool fail_write;
    int fail_load;
    // The longest list that can be saved, LIST_MAX when 0.
    size_t list_room;
} fake_t;

static fake_t fake;
static int conn_a;
static int conn_b;
#define A ((const void *)&conn_a)
#define B ((const void *)&conn_b)

static bool change(void) {
    return fake.crash_at == NO_CRASH || fake.changes++ < fake.crash_at;
}

static bool f_read(void *ctx, uint32_t offset, void *buf, size_t len) {
    (void)ctx;
    if (offset > PART_SIZE || len > PART_SIZE - offset) {
        return false;
    }
    memcpy(buf, fake.flash + offset, len);
    return true;
}

static bool f_write(void *ctx, uint32_t offset, const void *buf, size_t len) {
    (void)ctx;
    if (fake.fail_write || offset > PART_SIZE || len > PART_SIZE - offset ||
        !change()) {
        return false;
    }
    const uint8_t *p = buf;
    for (size_t i = 0; i < len; i++) {
        fake.flash[offset + i] &= p[i];
    }
    return true;
}

static bool f_erase(void *ctx, uint32_t offset, uint32_t len) {
    (void)ctx;
    CHECK(offset % AF_EXT_SECTOR == 0 && len % AF_EXT_SECTOR == 0);
    if (offset > PART_SIZE || len > PART_SIZE - offset || !change()) {
        return false;
    }
    memset(fake.flash + offset, 0xFF, len);
    return true;
}

static bool f_load(void *ctx, void *buf, size_t *len) {
    (void)ctx;
    if ((fake.fail_load == LOAD_LENGTH && !buf) ||
        (fake.fail_load == LOAD_DATA && buf)) {
        return false;
    }
    if (buf) {
        if (*len < fake.list_len) {
            return false;
        }
        memcpy(buf, fake.list, fake.list_len);
    }
    *len = fake.list_len;
    return true;
}

static af_ext_result_t f_save(void *ctx, const void *buf, size_t len) {
    (void)ctx;
    if (len > (fake.list_room ? fake.list_room : LIST_MAX)) {
        return AF_EXT_NO_SPACE;
    }
    if (fake.fail_save || !change()) {
        return AF_EXT_INTERNAL_ERROR;
    }
    memcpy(fake.list, buf, len);
    fake.list_len = len;
    return AF_EXT_OK;
}

static bool has_values(const char *ns) {
    for (size_t i = 0; i < VALUES_MAX; i++) {
        if (strcmp(fake.values[i], ns) == 0) {
            return true;
        }
    }
    return false;
}

static void put_values(const char *ns) {
    for (size_t i = 0; i < VALUES_MAX; i++) {
        if (fake.values[i][0] == '\0') {
            strcpy(fake.values[i], ns);
            return;
        }
    }
}

static bool f_values_erase(void *ctx, const char *ns) {
    (void)ctx;
    if (!change()) {
        return false;
    }
    for (size_t i = 0; i < VALUES_MAX; i++) {
        if (strcmp(fake.values[i], ns) == 0) {
            fake.values[i][0] = '\0';
        }
    }
    return true;
}

static int64_t f_now_ms(void *ctx) {
    (void)ctx;
    return fake.now;
}

static const af_ext_platform_t pf = {
    .size = PART_SIZE,
    .read = f_read,
    .write = f_write,
    .erase = f_erase,
    .load = f_load,
    .save = f_save,
    .values_erase = f_values_erase,
    .now_ms = f_now_ms,
};

static af_ext_store_t store;

static void stop(af_ext_store_t *s) {
    free(s->exts);
    s->exts = NULL;
    s->count = 0;
}

// A blank Airfrog.
static void reset(void) {
    stop(&store);
    memset(&fake, 0, sizeof(fake));
    memset(fake.flash, 0xFF, sizeof(fake.flash));
    fake.now = 1000;
    fake.crash_at = NO_CRASH;
    CHECK(af_ext_start(&store, &pf));
}

// Airfrog after a restart.
static void restart(void) {
    stop(&store);
    fake.crash_at = NO_CRASH;
    fake.changes = 0;
    CHECK(af_ext_start(&store, &pf));
}

// ---------------------------------------------------------------------------
// Images
// ---------------------------------------------------------------------------

typedef struct image {
    uint8_t data[PART_SIZE];
    uint32_t size;
} image_t;

typedef struct spec {
    const char *name;
    // 0 makes 1 byte of metadata.
    uint32_t metadata_len;
    // Bytes after the metadata, so the image fills more sectors.
    uint32_t pad;
    // The metadata's first byte, so two versions differ.
    uint8_t version;
} spec_t;

static void put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

static void make(image_t *img, spec_t s) {
    memset(img, 0, sizeof(*img));
    if (s.metadata_len == 0) {
        s.metadata_len = 1;
    }
    uint8_t *d = img->data;
    size_t name_len = strlen(s.name);
    uint32_t header_len = AF_EXT_IMAGE_HEAD + 2 + (uint32_t)name_len;
    memcpy(d, AF_EXT_IMAGE_MAGIC, 4);
    put32(d + AF_EXT_IMAGE_METADATA_OFFSET_OFFSET, header_len);
    put32(d + AF_EXT_IMAGE_METADATA_LEN_OFFSET, s.metadata_len);
    put16(d + AF_EXT_IMAGE_HEAD, (uint16_t)name_len);
    memcpy(d + AF_EXT_IMAGE_HEAD + 2, s.name, name_len);
    for (uint32_t i = 0; i < s.metadata_len; i++) {
        d[header_len + i] = (uint8_t)(s.version + i);
    }
    img->size = header_len + s.metadata_len + s.pad;
}

static image_t img;

static void sha(const image_t *i, uint8_t *out) {
    af_sha256_t h;
    af_sha256_init(&h);
    af_sha256_update(&h, i->data, i->size);
    af_sha256_final(&h, out);
}

// The test release key.
static uint8_t secret[64];
static uint8_t key[32];

// Writes the test key's signature of data[0..len) as Airfrog receives it.
static void sign(uint8_t *signature, const uint8_t *data, size_t len) {
    if (key[0] == 0 && key[1] == 0) {
        uint8_t seed[32];
        memset(seed, 7, sizeof(seed));
        crypto_ed25519_key_pair(secret, key, seed);
    }
    memcpy(signature, "Ed", 2);
    memcpy(signature + 2, key, 8);
    crypto_ed25519_sign(signature + 10, secret, data, len);
}

// Begins installing i, signed unless flags has AF_EXT_FLAG_UNSIGNED.
static af_ext_result_t begin(const image_t *i, uint16_t flags) {
    uint8_t digest[AF_SHA256_LEN];
    sha(i, digest);
    uint8_t signature[AF_SIGNATURE_LEN];
    sign(signature, i->data, i->size);
    af_verify_t v;
    CHECK(af_verify_begin(&v, signature, key, 1) == AF_SIGNATURE_SIGNED);
    return af_ext_begin(&store, A, i->size, digest,
                        flags & (uint16_t)~AF_EXT_FLAG_UNSIGNED,
                        flags & AF_EXT_FLAG_UNSIGNED ? NULL : &v, false, false);
}

static af_ext_result_t write_all(const image_t *i) {
    for (uint32_t off = 0; off < i->size; off += 1000) {
        uint32_t n = i->size - off < 1000 ? i->size - off : 1000;
        af_ext_result_t r = af_ext_write(&store, A, off, i->data + off, n);
        if (r != AF_EXT_OK) {
            return r;
        }
    }
    return AF_EXT_OK;
}

static af_ext_result_t install_image(const image_t *i, uint16_t flags) {
    af_ext_result_t r = begin(i, flags);
    if (r == AF_EXT_OK) {
        r = write_all(i);
    }
    if (r == AF_EXT_OK) {
        r = af_ext_finish(&store, A);
    }
    return r;
}

static af_ext_result_t install(spec_t s, uint16_t flags) {
    make(&img, s);
    return install_image(&img, flags);
}

static size_t name_at(size_t index, char *out) {
    af_ext_entry_t e;
    af_ext_entry(&store, index, &e);
    size_t len = e.header[AF_EXT_IMAGE_HEAD] |
                 e.header[AF_EXT_IMAGE_HEAD + 1] << 8;
    memcpy(out, e.header + AF_EXT_IMAGE_HEAD + 2, len);
    out[len] = '\0';
    return len;
}

// The list's names in order, joined by spaces.
static const char *names(void) {
    static char out[512];
    out[0] = '\0';
    for (size_t i = 0; i < af_ext_count(&store); i++) {
        char name[AF_EXT_NAME_MAX + 1];
        name_at(i, name);
        if (i) {
            strcat(out, " ");
        }
        strcat(out, name);
    }
    return out;
}

static long index_of(const char *name) {
    for (size_t i = 0; i < store.count; i++) {
        char n[AF_EXT_NAME_MAX + 1];
        name_at(i, n);
        if (strcmp(n, name) == 0) {
            return (long)i;
        }
    }
    return -1;
}

static const af_ext_t *ext(const char *name) {
    long i = index_of(name);
    return i < 0 ? NULL : &store.exts[i];
}

static bool same_ext(const af_ext_t *a, const af_ext_t *b) {
    return a->offset == b->offset && a->size == b->size &&
           a->flags == b->flags && strcmp(a->ns, b->ns) == 0 &&
           a->header_len == b->header_len &&
           memcmp(a->header, b->header, a->header_len) == 0;
}

static uint8_t metadata_first(const char *name) {
    uint8_t out[AF_EXT_METADATA_MAX];
    size_t len = 0;
    CHECK(af_ext_metadata(&store, name, strlen(name), out, &len) ==
          AF_EXT_OK);
    return len ? out[0] : 0;
}

// ---------------------------------------------------------------------------
// Header checks
// ---------------------------------------------------------------------------

static af_ext_result_t install_changed(spec_t s, uint32_t offset,
                                       const void *bytes, size_t len) {
    make(&img, s);
    memcpy(img.data + offset, bytes, len);
    return install_image(&img, 0);
}

static void test_valid_images(void) {
    reset();
    CHECK(install((spec_t){.name = "a"}, 0) == AF_EXT_OK);
    CHECK(install((spec_t){.name = "watchdog-2", .metadata_len = 100}, 0) ==
          AF_EXT_OK);
    CHECK(install((spec_t){.name = "abcdefghijklmnopqrstuvwxyz012345",
                           .metadata_len = AF_EXT_METADATA_MAX},
                  0) == AF_EXT_OK);
    CHECK(install((spec_t){.name = "0-9"}, 0) == AF_EXT_OK);
    CHECK(strcmp(names(),
                 "a watchdog-2 abcdefghijklmnopqrstuvwxyz012345 0-9") == 0);
}

static void test_invalid_names(void) {
    const char *bad[] = {"", "-a", "a-", "A", "a_b", "a.b", "a b",
                         "abcdefghijklmnopqrstuvwxyz0123456"};
    reset();
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK(install((spec_t){.name = bad[i], .metadata_len = 10}, 0) ==
              AF_EXT_EXTENSION_INVALID);
    }
    // A name length past the image.
    uint8_t len[2] = {200, 0};
    CHECK(install_changed((spec_t){.name = "ab"}, AF_EXT_IMAGE_HEAD, len,
                          2) == AF_EXT_EXTENSION_INVALID);
    CHECK(af_ext_count(&store) == 0);
}

static void test_invalid_headers(void) {
    reset();
    uint8_t v[4];
    CHECK(install_changed((spec_t){.name = "ab"}, 0, "AFXJ", 4) ==
          AF_EXT_EXTENSION_INVALID);
    put32(v, AF_EXT_METADATA_MAX + 1);
    CHECK(install_changed((spec_t){.name = "ab",
                                   .metadata_len = AF_EXT_METADATA_MAX + 1},
                          AF_EXT_IMAGE_METADATA_LEN_OFFSET, v,
                          4) == AF_EXT_EXTENSION_INVALID);
    // Metadata past the end of the image.
    put32(v, 11);
    CHECK(install_changed((spec_t){.name = "ab", .metadata_len = 10},
                          AF_EXT_IMAGE_METADATA_LEN_OFFSET, v,
                          4) == AF_EXT_EXTENSION_INVALID);
    // Metadata inside the header.
    put32(v, 4);
    CHECK(install_changed((spec_t){.name = "ab", .metadata_len = 10},
                          AF_EXT_IMAGE_METADATA_OFFSET_OFFSET, v,
                          4) == AF_EXT_EXTENSION_INVALID);
    // A module past the end of the image.
    put32(v, 1000);
    CHECK(install_changed((spec_t){.name = "ab", .pad = 100},
                          AF_EXT_IMAGE_MODULE_OFFSET_OFFSET, v,
                          4) == AF_EXT_EXTENSION_INVALID);
    // A model or WAMR version without a module.
    put16(v, 1);
    CHECK(install_changed((spec_t){.name = "ab"},
                          AF_EXT_IMAGE_MODEL_OFFSET, v,
                          2) == AF_EXT_EXTENSION_INVALID);
    for (uint32_t i = 0; i < 3; i++) {
        CHECK(install_changed((spec_t){.name = "ab"},
                              AF_EXT_IMAGE_WAMR_OFFSET + i, "\x01",
                              1) == AF_EXT_EXTENSION_INVALID);
    }
    // Without metadata.
    put32(v, 0);
    CHECK(install_changed((spec_t){.name = "ab", .pad = 10},
                          AF_EXT_IMAGE_METADATA_LEN_OFFSET, v,
                          4) == AF_EXT_EXTENSION_INVALID);
    // Shorter than the header.
    make(&img, (spec_t){.name = "ab"});
    img.size = AF_EXT_IMAGE_HEAD + 3;
    CHECK(install_image(&img, 0) == AF_EXT_EXTENSION_INVALID);
    CHECK(af_ext_count(&store) == 0);
}

// Makes the image's last 64 bytes a module for model 1 and WAMR 2.4.5.
static void add_module(uint8_t *header, uint32_t size) {
    put32(header + AF_EXT_IMAGE_MODULE_OFFSET_OFFSET, size - 64);
    put32(header + AF_EXT_IMAGE_MODULE_LEN_OFFSET, 64);
    put16(header + AF_EXT_IMAGE_MODEL_OFFSET, 1);
    memcpy(header + AF_EXT_IMAGE_WAMR_OFFSET, "\x02\x04\x05", 3);
}

static void test_module_unsupported(void) {
    reset();
    make(&img, (spec_t){.name = "watchdog", .pad = 64});
    add_module(img.data, img.size);
    CHECK(install_image(&img, 0) == AF_EXT_EXTENSION_UNSUPPORTED);
    CHECK(af_ext_count(&store) == 0);
}

static void test_sha256(void) {
    reset();
    make(&img, (spec_t){.name = "ab", .metadata_len = 10});
    uint8_t digest[AF_SHA256_LEN];
    sha(&img, digest);
    digest[0] ^= 1;
    CHECK(af_ext_begin(&store, A, img.size, digest, 0, NULL, false, false) == AF_EXT_OK);
    CHECK(write_all(&img) == AF_EXT_OK);
    CHECK(af_ext_finish(&store, A) == AF_EXT_EXTENSION_INVALID);
    // Not every byte written. The bytes not written are erased flash, the
    // same as the image's.
    make(&img, (spec_t){.name = "ab", .pad = 10});
    memset(img.data + img.size - 10, 0xFF, 10);
    CHECK(begin(&img, 0) == AF_EXT_OK);
    CHECK(af_ext_write(&store, A, 0, img.data, img.size - 10) == AF_EXT_OK);
    CHECK(af_ext_finish(&store, A) == AF_EXT_EXTENSION_INVALID);
    CHECK(af_ext_count(&store) == 0);
}

// The hash is of what reached flash, not of what was sent.
static void test_sha256_of_flash(void) {
    reset();
    make(&img, (spec_t){.name = "ab", .metadata_len = 10});
    CHECK(begin(&img, 0) == AF_EXT_OK);
    CHECK(af_ext_write(&store, A, 0, img.data, img.size) == AF_EXT_OK);
    fake.flash[store.install.offset + img.size - 1] = 0;
    CHECK(af_ext_finish(&store, A) == AF_EXT_EXTENSION_INVALID);
}

// ---------------------------------------------------------------------------
// The install
// ---------------------------------------------------------------------------

static void test_one_install(void) {
    reset();
    make(&img, (spec_t){.name = "ab"});
    uint8_t digest[AF_SHA256_LEN];
    sha(&img, digest);
    CHECK(af_ext_begin(&store, A, img.size, digest, 0, NULL, false, false) == AF_EXT_OK);
    CHECK(af_ext_begin(&store, B, img.size, digest, 0, NULL, false, false) ==
          AF_EXT_INSTALL_IN_PROGRESS);
    CHECK(af_ext_begin(&store, B, img.size, digest, 0, NULL, false, true) ==
          AF_EXT_INSTALL_IN_PROGRESS);
    CHECK(af_ext_write(&store, B, 0, img.data, img.size) ==
          AF_EXT_NOT_INSTALLING);
    CHECK(af_ext_finish(&store, B) == AF_EXT_NOT_INSTALLING);
    // Another owner's close doesn't end it.
    af_ext_abort(&store, B);
    CHECK(af_ext_write(&store, A, 0, img.data, img.size) == AF_EXT_OK);
    // The owner's close does.
    af_ext_abort(&store, A);
    CHECK(af_ext_finish(&store, A) == AF_EXT_NOT_INSTALLING);
    CHECK(af_ext_begin(&store, B, img.size, digest, 0, NULL, false, false) == AF_EXT_OK);
}

static void test_begin_again(void) {
    reset();
    make(&img, (spec_t){.name = "ab"});
    CHECK(begin(&img, 0) == AF_EXT_OK);
    CHECK(af_ext_write(&store, A, 0, img.data, 10) == AF_EXT_OK);
    // A second begin starts a new install from offset 0.
    CHECK(begin(&img, 0) == AF_EXT_OK);
    CHECK(af_ext_write(&store, A, 10, img.data + 10, 10) ==
          AF_EXT_OUT_OF_RANGE);
    CHECK(write_all(&img) == AF_EXT_OK);
    CHECK(af_ext_finish(&store, A) == AF_EXT_OK);
    // finish ends the install, successful or not.
    CHECK(af_ext_finish(&store, A) == AF_EXT_NOT_INSTALLING);
    CHECK(begin(&img, 0) == AF_EXT_OK);
    CHECK(af_ext_finish(&store, A) == AF_EXT_EXTENSION_INVALID);
    CHECK(af_ext_write(&store, A, 0, img.data, 10) == AF_EXT_NOT_INSTALLING);
}

static void test_timeout(void) {
    reset();
    make(&img, (spec_t){.name = "ab", .metadata_len = 100});
    uint8_t digest[AF_SHA256_LEN];
    sha(&img, digest);
    CHECK(begin(&img, 0) == AF_EXT_OK);
    fake.now += AF_INSTALL_MS - 1;
    CHECK(af_ext_write(&store, A, 0, img.data, 10) == AF_EXT_OK);
    // 10 s after the last write, not the begin.
    fake.now += AF_INSTALL_MS - 1;
    CHECK(af_ext_begin(&store, B, img.size, digest, 0, NULL, false, false) ==
          AF_EXT_INSTALL_IN_PROGRESS);
    fake.now += 1;
    CHECK(af_ext_write(&store, A, 10, img.data + 10, 10) ==
          AF_EXT_NOT_INSTALLING);
    CHECK(af_ext_begin(&store, B, img.size, digest, 0, NULL, false, false) == AF_EXT_OK);
    fake.now += AF_INSTALL_MS;
    CHECK(af_ext_finish(&store, B) == AF_EXT_NOT_INSTALLING);

    // af_ext_expire() ends it without a request.
    CHECK(begin(&img, 0) == AF_EXT_OK);
    fake.now += AF_INSTALL_MS - 1;
    CHECK(!af_ext_expire(&store) && store.install.owner == A);
    fake.now += 1;
    CHECK(af_ext_expire(&store) && store.install.owner == NULL);
    CHECK(!af_ext_expire(&store));
}

static void test_restarting(void) {
    reset();
    make(&img, (spec_t){.name = "ab"});
    uint8_t digest[AF_SHA256_LEN];
    sha(&img, digest);
    CHECK(af_ext_begin(&store, A, img.size, digest, 0, NULL, false, true) ==
          AF_EXT_RESTARTING);
    CHECK(af_ext_write(&store, A, 0, img.data, img.size) ==
          AF_EXT_NOT_INSTALLING);
}

// Every EXT_BEGIN ends the caller's install, whatever its result.
static void test_begin_ends_install(void) {
    reset();
    make(&img, (spec_t){.name = "ab", .metadata_len = 100});
    uint8_t digest[AF_SHA256_LEN];
    sha(&img, digest);
    const struct {
        uint32_t size;
        uint16_t flags;
        bool restarting;
        af_ext_result_t result;
    } again[] = {
        {img.size, 0, true, AF_EXT_RESTARTING},
        {0, 0, false, AF_EXT_OUT_OF_RANGE},
        {img.size, 0x0004, false, AF_EXT_OUT_OF_RANGE},
        {PART_SIZE + 1, 0, false, AF_EXT_NO_SPACE},
    };
    for (size_t i = 0; i < sizeof(again) / sizeof(again[0]); i++) {
        CHECK(begin(&img, 0) == AF_EXT_OK);
        CHECK(af_ext_write(&store, A, 0, img.data, 10) == AF_EXT_OK);
        CHECK(af_ext_begin(&store, A, again[i].size, digest, again[i].flags, NULL, false, again[i].restarting) == again[i].result);
        CHECK(store.install.owner == NULL);
        CHECK(af_ext_write(&store, A, 10, img.data + 10, 10) ==
              AF_EXT_NOT_INSTALLING);
    }
    // Another connection's EXT_BEGIN doesn't end it.
    CHECK(begin(&img, 0) == AF_EXT_OK);
    CHECK(af_ext_begin(&store, B, img.size, digest, 0, NULL, false, true) ==
          AF_EXT_INSTALL_IN_PROGRESS);
    CHECK(write_all(&img) == AF_EXT_OK);
    CHECK(af_ext_finish(&store, A) == AF_EXT_OK);
}

static void test_begin_range(void) {
    reset();
    uint8_t digest[AF_SHA256_LEN] = {0};
    CHECK(af_ext_begin(&store, A, 0, digest, 0, NULL, false, false) == AF_EXT_OUT_OF_RANGE);
    // Larger than the partition: no gap fits it.
    CHECK(af_ext_begin(&store, A, PART_SIZE + 1, digest, 0, NULL, false, false) ==
          AF_EXT_NO_SPACE);
    CHECK(af_ext_begin(&store, A, UINT32_MAX, digest, 0, NULL, false, false) ==
          AF_EXT_NO_SPACE);
    CHECK(af_ext_begin(&store, A, PART_SIZE, digest, 0, NULL, false, false) == AF_EXT_OK);
    CHECK(af_ext_begin(&store, A, 100, digest, 0x0004, NULL, false, false) ==
          AF_EXT_OUT_OF_RANGE);
    // A client sets TAB only. UNSIGNED is Airfrog's.
    CHECK(af_ext_begin(&store, A, 100, digest,
                       AF_EXT_FLAG_TAB | AF_EXT_FLAG_UNSIGNED,
                       NULL, false, false) == AF_EXT_OUT_OF_RANGE);
    CHECK(af_ext_begin(&store, A, 100, digest, AF_EXT_FLAG_TAB, NULL, false,
                       false) == AF_EXT_OK);
}

static void test_write_range(void) {
    reset();
    make(&img, (spec_t){.name = "ab", .metadata_len = 100});
    CHECK(begin(&img, 0) == AF_EXT_OK);
    CHECK(af_ext_write(&store, A, 1, img.data + 1, 10) == AF_EXT_OUT_OF_RANGE);
    CHECK(af_ext_write(&store, A, 0, img.data, 0) == AF_EXT_OUT_OF_RANGE);
    CHECK(af_ext_write(&store, A, 0, img.data, img.size + 1) ==
          AF_EXT_OUT_OF_RANGE);
    // The install continues after an offset outside it.
    CHECK(write_all(&img) == AF_EXT_OK);
    CHECK(af_ext_finish(&store, A) == AF_EXT_OK);
}

static void test_write_failure(void) {
    reset();
    make(&img, (spec_t){.name = "ab"});
    CHECK(begin(&img, 0) == AF_EXT_OK);
    fake.fail_write = true;
    CHECK(af_ext_write(&store, A, 0, img.data, img.size) ==
          AF_EXT_INTERNAL_ERROR);
    fake.fail_write = false;
    CHECK(af_ext_write(&store, A, 0, img.data, img.size) ==
          AF_EXT_NOT_INSTALLING);
}

// ---------------------------------------------------------------------------
// Space
// ---------------------------------------------------------------------------

// An image of n sectors.
static spec_t sized(const char *name, uint32_t n) {
    return (spec_t){.name = name,
                    .pad = n * AF_EXT_SECTOR - AF_EXT_IMAGE_HEAD - 2 -
                           (uint32_t)strlen(name) - 1};
}

static void test_first_gap(void) {
    reset();
    CHECK(install(sized("a", 2), 0) == AF_EXT_OK);
    CHECK(install(sized("b", 3), 0) == AF_EXT_OK);
    CHECK(install(sized("c", 2), 0) == AF_EXT_OK);
    CHECK(install(sized("d", 3), 0) == AF_EXT_OK);
    CHECK(ext("a")->offset == 0);
    CHECK(ext("b")->offset == 2 * AF_EXT_SECTOR);
    CHECK(ext("c")->offset == 5 * AF_EXT_SECTOR);
    CHECK(ext("d")->offset == 7 * AF_EXT_SECTOR);
    CHECK(af_ext_remove(&store, "a", 1) == AF_EXT_OK);
    CHECK(af_ext_remove(&store, "b", 1) == AF_EXT_OK);
    CHECK(af_ext_count(&store) == 2);
    // Images aren't moved.
    CHECK(ext("c")->offset == 5 * AF_EXT_SECTOR);
    CHECK(ext("d")->offset == 7 * AF_EXT_SECTOR);
    // Removing a and b joined their gaps into one of 5 sectors at 0.
    CHECK(install(sized("e", 4), 0) == AF_EXT_OK);
    CHECK(ext("e")->offset == 0);
    CHECK(install(sized("f", 1), 0) == AF_EXT_OK);
    CHECK(ext("f")->offset == 4 * AF_EXT_SECTOR);
    CHECK(install(sized("g", 6), 0) == AF_EXT_OK);
    CHECK(ext("g")->offset == 10 * AF_EXT_SECTOR);
    CHECK(strcmp(names(), "c d e f g") == 0);
}

static void test_no_space(void) {
    const uint32_t n = SECTORS / 8;
    reset();
    for (int i = 0; i < 8; i++) {
        char name[2] = {(char)('a' + i), '\0'};
        CHECK(install(sized(name, n), 0) == AF_EXT_OK);
    }
    make(&img, sized("z", 1));
    CHECK(begin(&img, 0) == AF_EXT_NO_SPACE);
    // Two gaps of n sectors don't fit n + 1.
    CHECK(af_ext_remove(&store, "b", 1) == AF_EXT_OK);
    CHECK(af_ext_remove(&store, "d", 1) == AF_EXT_OK);
    make(&img, sized("z", n + 1));
    CHECK(begin(&img, 0) == AF_EXT_NO_SPACE);
    CHECK(install(sized("z", n), 0) == AF_EXT_OK);
    CHECK(ext("z")->offset == n * AF_EXT_SECTOR);
}

// With the most extensions installed, a new one fails at finish and an
// update works.
static void test_most_extensions(void) {
    reset();
    char name[8];
    for (unsigned i = 0; i < AF_EXTENSIONS_MAX; i++) {
        snprintf(name, sizeof(name), "e%u", i);
        CHECK(install((spec_t){.name = name}, 0) == AF_EXT_OK);
    }
    make(&img, (spec_t){.name = "new"});
    CHECK(begin(&img, 0) == AF_EXT_OK);
    CHECK(write_all(&img) == AF_EXT_OK);
    CHECK(af_ext_finish(&store, A) == AF_EXT_NO_SPACE);
    CHECK(af_ext_count(&store) == AF_EXTENSIONS_MAX && !ext("new"));
    CHECK(install((spec_t){.name = "e0", .version = 2}, 0) == AF_EXT_OK);
    CHECK(metadata_first("e0") == 2);
    CHECK(af_ext_count(&store) == AF_EXTENSIONS_MAX);
    CHECK(af_ext_remove(&store, "e1", 2) == AF_EXT_OK);
    CHECK(install((spec_t){.name = "new"}, 0) == AF_EXT_OK);
    restart();
    CHECK(af_ext_count(&store) == AF_EXTENSIONS_MAX);
    CHECK(metadata_first("e0") == 2 && ext("new") && !ext("e1"));
}

static void test_last_byte(void) {
    reset();
    CHECK(install(sized("a", SECTORS), 0) == AF_EXT_OK);
    restart();
    CHECK(strcmp(names(), "a") == 0);
}

// ---------------------------------------------------------------------------
// Update
// ---------------------------------------------------------------------------

static void test_update(void) {
    reset();
    CHECK(install((spec_t){.name = "a", .metadata_len = 8, .version = 1},
                  AF_EXT_FLAG_TAB) == AF_EXT_OK);
    CHECK(install((spec_t){.name = "b", .metadata_len = 8, .version = 1},
                  AF_EXT_FLAG_UNSIGNED) == AF_EXT_OK);
    CHECK(install((spec_t){.name = "c"}, 0) == AF_EXT_OK);
    char ns[AF_EXT_NS_MAX];
    strcpy(ns, ext("b")->ns);
    put_values(ns);
    uint32_t old_offset = ext("b")->offset;
    // TAB is ignored and UNSIGNED replaced.
    CHECK(install((spec_t){.name = "b", .metadata_len = 8, .version = 2},
                  AF_EXT_FLAG_TAB) == AF_EXT_OK);
    CHECK(strcmp(names(), "a b c") == 0);
    CHECK(ext("b")->flags == 0);
    CHECK(ext("b")->offset != old_offset);
    CHECK(strcmp(ext("b")->ns, ns) == 0);
    CHECK(has_values(ns));
    CHECK(metadata_first("b") == 2);
    CHECK(install((spec_t){.name = "a", .metadata_len = 8, .version = 2},
                  AF_EXT_FLAG_UNSIGNED) == AF_EXT_OK);
    CHECK(ext("a")->flags == (AF_EXT_FLAG_TAB | AF_EXT_FLAG_UNSIGNED));
    // The old image's space is free.
    CHECK(install((spec_t){.name = "d"}, 0) == AF_EXT_OK);
    CHECK(ext("d")->offset == 0);
    restart();
    CHECK(strcmp(names(), "a b c d") == 0);
    CHECK(metadata_first("a") == 2);
    CHECK(metadata_first("b") == 2);
}

// Without room for the new image beside the old one, an update fails.
static void test_update_no_space(void) {
    reset();
    const uint32_t n = SECTORS / 2;
    CHECK(install(sized("a", n + 1), 0) == AF_EXT_OK);
    make(&img, sized("a", n));
    CHECK(begin(&img, 0) == AF_EXT_NO_SPACE);
    CHECK(install(sized("a", n - 1), 0) == AF_EXT_OK);
    CHECK(ext("a")->offset == (n + 1) * AF_EXT_SECTOR);
}

static void test_failed_update(void) {
    reset();
    CHECK(install((spec_t){.name = "a", .metadata_len = 8, .version = 1},
                  AF_EXT_FLAG_TAB) == AF_EXT_OK);
    const af_ext_t before = *ext("a");
    make(&img, (spec_t){.name = "a", .metadata_len = 8, .version = 2});
    uint8_t digest[AF_SHA256_LEN] = {0};
    CHECK(af_ext_begin(&store, A, img.size, digest, 0, NULL, false, false) == AF_EXT_OK);
    CHECK(write_all(&img) == AF_EXT_OK);
    CHECK(af_ext_finish(&store, A) == AF_EXT_EXTENSION_INVALID);
    CHECK(same_ext(ext("a"), &before));
    CHECK(metadata_first("a") == 1);
    // A failed save.
    fake.fail_save = true;
    CHECK(install((spec_t){.name = "a", .metadata_len = 8, .version = 2},
                  0) == AF_EXT_INTERNAL_ERROR);
    fake.fail_save = false;
    CHECK(same_ext(ext("a"), &before));
    restart();
    CHECK(same_ext(ext("a"), &before));
    CHECK(metadata_first("a") == 1);
}

// ---------------------------------------------------------------------------
// The list
// ---------------------------------------------------------------------------

static void test_new_at_end(void) {
    reset();
    CHECK(install((spec_t){.name = "c"}, AF_EXT_FLAG_TAB) == AF_EXT_OK);
    CHECK(install((spec_t){.name = "a"}, AF_EXT_FLAG_UNSIGNED) ==
          AF_EXT_OK);
    CHECK(install((spec_t){.name = "b"}, 0) == AF_EXT_OK);
    CHECK(strcmp(names(), "c a b") == 0);
    af_ext_entry_t e;
    af_ext_entry(&store, 0, &e);
    CHECK(e.flags == AF_EXT_FLAG_TAB && e.wasm_state == AF_WASM_STATE_NO_MODULE &&
          e.wasm_reason == AF_WASM_REASON_NONE);
    CHECK(e.header_len == AF_EXT_IMAGE_HEAD + 3);
    CHECK(memcmp(e.header, AF_EXT_IMAGE_MAGIC, 4) == 0);
    af_ext_entry(&store, 1, &e);
    CHECK(e.flags == AF_EXT_FLAG_UNSIGNED);
    af_ext_entry(&store, 2, &e);
    CHECK(e.flags == 0);
}

static void test_remove(void) {
    reset();
    CHECK(install((spec_t){.name = "a"}, 0) == AF_EXT_OK);
    CHECK(install((spec_t){.name = "b"}, 0) == AF_EXT_OK);
    CHECK(install((spec_t){.name = "c"}, 0) == AF_EXT_OK);
    char ns[AF_EXT_NS_MAX];
    strcpy(ns, ext("b")->ns);
    put_values(ns);
    put_values(ext("c")->ns);
    CHECK(af_ext_remove(&store, "d", 1) == AF_EXT_OUT_OF_RANGE);
    CHECK(af_ext_remove(&store, "b-", 2) == AF_EXT_OUT_OF_RANGE);
    CHECK(af_ext_remove(&store, "b", 1) == AF_EXT_OK);
    CHECK(strcmp(names(), "a c") == 0);
    CHECK(!has_values(ns));
    CHECK(has_values(ext("c")->ns));
    CHECK(af_ext_remove(&store, "b", 1) == AF_EXT_OUT_OF_RANGE);
    uint8_t out[AF_EXT_METADATA_MAX];
    size_t len;
    CHECK(af_ext_metadata(&store, "b", 1, out, &len) == AF_EXT_OUT_OF_RANGE);
    restart();
    CHECK(strcmp(names(), "a c") == 0);
    fake.fail_save = true;
    CHECK(af_ext_remove(&store, "a", 1) == AF_EXT_INTERNAL_ERROR);
    fake.fail_save = false;
    CHECK(strcmp(names(), "a c") == 0);
}

static void test_namespaces(void) {
    reset();
    CHECK(install((spec_t){.name = "a"}, 0) == AF_EXT_OK);
    CHECK(install((spec_t){.name = "b"}, 0) == AF_EXT_OK);
    CHECK(install((spec_t){.name = "c"}, 0) == AF_EXT_OK);
    CHECK(strcmp(ext("a")->ns, "x0") == 0);
    CHECK(strcmp(ext("b")->ns, "x1") == 0);
    CHECK(strcmp(ext("c")->ns, "x2") == 0);
    CHECK(af_ext_ns_used(&store, "x1"));
    CHECK(!af_ext_ns_used(&store, "x3"));
    // A removal whose erase didn't happen leaves values, which the next
    // install with that namespace erases.
    put_values("x1");
    fake.crash_at = 1;
    fake.changes = 0;
    CHECK(af_ext_remove(&store, "b", 1) == AF_EXT_OK);
    fake.crash_at = NO_CRASH;
    CHECK(has_values("x1"));
    CHECK(!af_ext_ns_used(&store, "x1"));
    CHECK(install((spec_t){.name = "d"}, 0) == AF_EXT_OK);
    CHECK(strcmp(ext("d")->ns, "x1") == 0);
    CHECK(!has_values("x1"));
}

static void test_set_list(void) {
    reset();
    CHECK(install((spec_t){.name = "a"}, AF_EXT_FLAG_TAB) == AF_EXT_OK);
    CHECK(install((spec_t){.name = "b"}, AF_EXT_FLAG_UNSIGNED) ==
          AF_EXT_OK);
    CHECK(install((spec_t){.name = "c"}, 0) == AF_EXT_OK);
    af_ext_order_t order[4] = {
        {AF_SET_EXT_FLAG_TAB, "c", 1},
        {AF_SET_EXT_FLAG_TAB, "b", 1},
        {0, "a", 1},
    };
    CHECK(af_ext_set_list(&store, order, 3) == AF_EXT_OK);
    CHECK(strcmp(names(), "c b a") == 0);
    CHECK(ext("c")->flags == AF_EXT_FLAG_TAB);
    CHECK(ext("b")->flags == (AF_EXT_FLAG_TAB | AF_EXT_FLAG_UNSIGNED));
    CHECK(ext("a")->flags == 0);
    restart();
    CHECK(strcmp(names(), "c b a") == 0);
    CHECK(ext("b")->flags == (AF_EXT_FLAG_TAB | AF_EXT_FLAG_UNSIGNED));

    af_ext_order_t missing[] = {{0, "a", 1}, {0, "b", 1}};
    af_ext_order_t twice[] = {{0, "a", 1}, {0, "b", 1}, {0, "a", 1}};
    af_ext_order_t unknown[] = {{0, "a", 1}, {0, "b", 1}, {0, "d", 1}};
    af_ext_order_t extra[] = {{0, "a", 1}, {0, "b", 1}, {0, "c", 1},
                              {0, "d", 1}};
    af_ext_order_t reserved[] = {
        {0, "a", 1}, {0, "b", 1}, {AF_SET_EXT_FLAG_TAB << 1, "c", 1}};
    CHECK(af_ext_set_list(&store, missing, 2) == AF_EXT_OUT_OF_RANGE);
    CHECK(af_ext_set_list(&store, twice, 3) == AF_EXT_OUT_OF_RANGE);
    CHECK(af_ext_set_list(&store, unknown, 3) == AF_EXT_OUT_OF_RANGE);
    CHECK(af_ext_set_list(&store, extra, 4) == AF_EXT_OUT_OF_RANGE);
    CHECK(af_ext_set_list(&store, reserved, 3) == AF_EXT_OUT_OF_RANGE);
    fake.fail_save = true;
    CHECK(af_ext_set_list(&store, order, 3) == AF_EXT_INTERNAL_ERROR);
    fake.fail_save = false;
    CHECK(strcmp(names(), "c b a") == 0);
    CHECK(ext("c")->flags == AF_EXT_FLAG_TAB);
    CHECK(ext("b")->flags == (AF_EXT_FLAG_TAB | AF_EXT_FLAG_UNSIGNED));
}

static void test_metadata(void) {
    reset();
    CHECK(install((spec_t){.name = "a", .metadata_len = 300, .version = 7,
                           .pad = 50},
                  0) == AF_EXT_OK);
    CHECK(install((spec_t){.name = "b", .version = 9}, 0) == AF_EXT_OK);
    uint8_t out[AF_EXT_METADATA_MAX];
    size_t len = 0;
    CHECK(af_ext_metadata(&store, "a", 1, out, &len) == AF_EXT_OK);
    CHECK(len == 300 && out[0] == 7 && out[299] == (uint8_t)(7 + 299));
    CHECK(af_ext_metadata(&store, "b", 1, out, &len) == AF_EXT_OK);
    CHECK(len == 1 && out[0] == 9);
    CHECK(af_ext_metadata(&store, "c", 1, out, &len) == AF_EXT_OUT_OF_RANGE);
    CHECK(af_ext_installed(&store, "a", 1) &&
          af_ext_installed(&store, "b", 1));
    CHECK(!af_ext_installed(&store, "c", 1) &&
          !af_ext_installed(&store, "ab", 2));
    CHECK(!af_ext_installed(&store, "", 0));
}

// ---------------------------------------------------------------------------
// Restarts
// ---------------------------------------------------------------------------

static void test_restart_keeps_list(void) {
    reset();
    CHECK(install((spec_t){.name = "a", .metadata_len = 8}, AF_EXT_FLAG_TAB) ==
          AF_EXT_OK);
    CHECK(install((spec_t){.name = "b"}, AF_EXT_FLAG_UNSIGNED) ==
          AF_EXT_OK);
    af_ext_t before[2] = {*ext("a"), *ext("b")};
    restart();
    CHECK(af_ext_count(&store) == 2);
    CHECK(same_ext(&store.exts[0], &before[0]));
    CHECK(same_ext(&store.exts[1], &before[1]));
}

// At start a record whose header layout is no longer valid is left out, and
// one with a module is kept.
static void test_records_at_start(void) {
    reset();
    CHECK(install((spec_t){.name = "a"}, 0) == AF_EXT_OK);
    CHECK(install((spec_t){.name = "b"}, 0) == AF_EXT_OK);
    fake.flash[ext("a")->offset] = 0;
    restart();
    CHECK(strcmp(names(), "b") == 0);
    // An extension with a module, from firmware with WAMR, is kept with its
    // values and listed as not started.
    CHECK(install((spec_t){.name = "c", .pad = 64}, 0) == AF_EXT_OK);
    put_values(ext("c")->ns);
    const af_ext_t *c = ext("c");
    add_module(fake.flash + c->offset, c->size);
    restart();
    CHECK(strcmp(names(), "b c") == 0);
    CHECK(has_values(ext("c")->ns));
    af_ext_entry_t e;
    af_ext_entry(&store, 1, &e);
    CHECK(e.wasm_state == AF_WASM_STATE_NOT_STARTED &&
          e.wasm_reason == AF_WASM_REASON_OTHER_WAMR_VERSION);
    CHECK(memcmp(e.header + AF_EXT_IMAGE_WAMR_OFFSET, "\x02\x04\x05", 3) == 0);
    af_ext_entry(&store, 0, &e);
    CHECK(e.wasm_state == AF_WASM_STATE_NO_MODULE &&
          e.wasm_reason == AF_WASM_REASON_NONE);
    // A list in the wrong format or length is treated as empty, and the next
    // install replaces it.
    for (int i = 0; i < 2; i++) {
        restart();
        CHECK(af_ext_count(&store) == 2);
        if (i == 0) {
            fake.list[0] = 9;
        } else {
            fake.list_len--;
        }
        restart();
        CHECK(store.pf == &pf && af_ext_count(&store) == 0);
        CHECK(install((spec_t){.name = "d"}, 0) == AF_EXT_OK);
        restart();
        CHECK(strcmp(names(), "d") == 0);
        CHECK(install((spec_t){.name = "b"}, 0) == AF_EXT_OK);
        CHECK(install((spec_t){.name = "c", .pad = 64}, 0) == AF_EXT_OK);
        CHECK(af_ext_remove(&store, "d", 1) == AF_EXT_OK);
    }
}

typedef struct snapshot {
    char names[512];
    uint16_t flags[8];
    uint8_t first[8];
    uint8_t sha256[8][AF_SHA256_LEN];
} snapshot_t;

static void snap(snapshot_t *s) {
    memset(s, 0, sizeof(*s));
    strcpy(s->names, names());
    for (size_t i = 0; i < af_ext_count(&store); i++) {
        const af_ext_t *e = &store.exts[i];
        char name[AF_EXT_NAME_MAX + 1];
        name_at(i, name);
        s->flags[i] = e->flags;
        s->first[i] = metadata_first(name);
        af_sha256_t h;
        af_sha256_init(&h);
        af_sha256_update(&h, fake.flash + e->offset, e->size);
        af_sha256_final(&h, s->sha256[i]);
    }
}

static bool same(const snapshot_t *a, const snapshot_t *b) {
    return memcmp(a, b, sizeof(*a)) == 0;
}

static void setup_three(void) {
    reset();
    CHECK(install((spec_t){.name = "a", .metadata_len = 8, .version = 1},
                  AF_EXT_FLAG_TAB) == AF_EXT_OK);
    CHECK(install((spec_t){.name = "b", .metadata_len = 8, .version = 1}, 0) ==
          AF_EXT_OK);
    CHECK(install((spec_t){.name = "c", .metadata_len = 8, .version = 1}, 0) ==
          AF_EXT_OK);
}

typedef void (*operation_t)(void);

static void op_install(void) {
    install((spec_t){.name = "d", .metadata_len = 2000, .version = 1,
                     .pad = 5000},
            0);
}

static void op_update(void) {
    install((spec_t){.name = "b", .metadata_len = 2000, .version = 2,
                     .pad = 5000},
            AF_EXT_FLAG_UNSIGNED);
}

static void op_remove(void) {
    af_ext_remove(&store, "b", 1);
}

static void op_set_list(void) {
    af_ext_order_t order[] = {
        {0, "c", 1}, {AF_SET_EXT_FLAG_TAB, "b", 1}, {0, "a", 1}};
    af_ext_set_list(&store, order, 3);
}

// Power is lost at each step of op in turn. After the restart the list is
// either as it was before op or as it is after op, and every image in it is
// intact.
static void power_loss(operation_t op) {
    snapshot_t before, after, now;
    setup_three();
    snap(&before);
    fake.changes = 0;
    fake.crash_at = 1 << 30;
    op();
    int steps = fake.changes;
    snap(&after);
    CHECK(!same(&before, &after));
    for (int crash = 0; crash <= steps; crash++) {
        setup_three();
        fake.changes = 0;
        fake.crash_at = crash;
        op();
        restart();
        snap(&now);
        CHECK(same(&now, &before) || same(&now, &after));
        // Airfrog is usable after it.
        CHECK(install((spec_t){.name = "e"}, 0) == AF_EXT_OK);
    }
}

static void test_power_loss_install(void) {
    power_loss(op_install);
}

static void test_power_loss_update(void) {
    power_loss(op_update);
}

static void test_power_loss_remove(void) {
    power_loss(op_remove);
}

static void test_power_loss_set_list(void) {
    power_loss(op_set_list);
}

// ---------------------------------------------------------------------------
// AIRFROG_CMD and EXT_CMD
// ---------------------------------------------------------------------------

static af_core_t core;
// The interface the commands come over.
static af_interface_t iface;

static void extension(void *ctx, const af_core_t *c, const af_caller_t *caller,
                      uint16_t command, const uint8_t *p, size_t len,
                      af_command_result_t *result) {
    (void)ctx;
    af_ext_command(&store, c, caller, command, p, len, result);
}

static const af_platform_t platform = {.extension = extension};

static uint8_t req[2 + 4 + AF_MAX_TRANSFER + 2];
static uint8_t reply[AF_COMMAND_REPLY_MAX];
// The last response's fields.
static uint8_t resp[1024 + AF_EXT_METADATA_MAX];
static size_t resp_len;

// Runs the AIRFROG_CMD with fields f[0..len) from conn.
static af_command_result_t cmd_from(const void *conn, uint16_t command,
                                    const void *f, size_t len) {
    put16(req, command);
    if (len) {
        memcpy(req + 2, f, len);
    }
    af_command_result_t res;
    const af_caller_t caller = {conn, iface, NULL};
    af_command(&core, &caller, &platform, req, 2 + len, reply, &res);
    resp_len = res.len;
    CHECK(res.msg != NULL || res.len == 0);
    if (res.msg) {
        memcpy(resp, res.msg + AF_HEADER_LEN, res.len);
        free(res.msg);
    }
    return res;
}

static af_command_result_t cmd(uint16_t command, const void *f, size_t len) {
    return cmd_from(A, command, f, len);
}

static bool ok(af_command_result_t r) {
    return !r.close && r.error == 0;
}

static bool failed(af_command_result_t r, af_err_t code) {
    return !r.close && r.error == code && r.len == 0 && r.msg == NULL;
}

// EXT_BEGIN for i, signed unless flags has AF_EXT_FLAG_UNSIGNED, which isn't
// sent.
static af_command_result_t ext_begin(const void *conn, const image_t *i,
                                     uint32_t size, uint16_t flags) {
    uint8_t f[AF_EXT_BEGIN_LEN] = {0};
    put32(f + AF_EXT_BEGIN_SIZE_OFFSET, size);
    sha(i, f + AF_EXT_BEGIN_SHA256_OFFSET);
    put16(f + AF_EXT_BEGIN_FLAGS_OFFSET, flags & (uint16_t)~AF_EXT_FLAG_UNSIGNED);
    if (!(flags & AF_EXT_FLAG_UNSIGNED)) {
        sign(f + AF_EXT_BEGIN_SIGNATURE_OFFSET, i->data, i->size);
    }
    return cmd_from(conn, AF_CMD_EXT_BEGIN, f, sizeof(f));
}

static af_command_result_t ext_write(const void *conn, uint32_t offset,
                                     const uint8_t *data, size_t len) {
    static uint8_t f[4 + AF_MAX_TRANSFER + 1];
    put32(f + AF_OTA_WRITE_OFFSET_OFFSET, offset);
    memcpy(f + AF_OTA_WRITE_HEAD, data, len);
    return cmd_from(conn, AF_CMD_EXT_WRITE, f, AF_OTA_WRITE_HEAD + len);
}

// Installs img with EXT_BEGIN, EXT_WRITE and EXT_FINISH. Returns the first
// failure's result, or EXT_FINISH's.
static af_command_result_t cmd_install(uint16_t flags) {
    af_command_result_t r = ext_begin(A, &img, img.size, flags);
    for (uint32_t off = 0; ok(r) && off < img.size; off += AF_MAX_TRANSFER) {
        uint32_t n = img.size - off;
        r = ext_write(A, off, img.data + off,
                      n < AF_MAX_TRANSFER ? n : AF_MAX_TRANSFER);
    }
    return ok(r) ? cmd(AF_CMD_EXT_FINISH, NULL, 0) : r;
}

static size_t name_field(uint8_t *p, const char *name) {
    size_t n = strlen(name);
    put16(p, (uint16_t)n);
    memcpy(p + 2, name, n);
    return 2 + n;
}

static void cmd_init(void) {
    reset();
    memset(&core, 0, sizeof(core));
    uint8_t signature[AF_SIGNATURE_LEN];
    sign(signature, NULL, 0);
    core.keys = key;
    core.key_count = 1;
    // Unsigned extensions install over serial. test_cmd_interfaces() tests
    // the others.
    iface = AF_INTERFACE_SERIAL;
}

static void test_cmd_get_extensions(void) {
    cmd_init();
    CHECK(ok(cmd(AF_CMD_GET_EXTENSIONS, NULL, 0)));
    CHECK(resp_len == AF_EXTENSIONS_HEAD && resp[0] == 0 && resp[1] == 0);
    CHECK(cmd(AF_CMD_GET_EXTENSIONS, "x", 1).close);

    make(&img, (spec_t){.name = "a", .pad = 64});
    CHECK(ok(cmd_install(AF_EXT_FLAG_TAB)));
    image_t first = img;
    make(&img, (spec_t){.name = "watchdog", .metadata_len = 10});
    CHECK(ok(cmd_install(AF_EXT_FLAG_UNSIGNED)));
    CHECK(ok(cmd(AF_CMD_GET_EXTENSIONS, NULL, 0)));
    size_t h1 = AF_EXT_IMAGE_HEAD + 2 + 1, h2 = AF_EXT_IMAGE_HEAD + 2 + 8;
    // Each entry and each header has a 2-byte length before it.
    size_t head = AF_EXTENSION_ENTRY_HEAD + 2;
    CHECK(resp_len == 2 + 2 + head + h1 + 2 + head + h2 && resp[0] == 2 &&
          resp[1] == 0);
    const uint8_t *e = resp + AF_EXTENSIONS_HEAD;
    CHECK(af_get16(e) == head + h1);
    e += 2;
    CHECK(e[0] == AF_EXT_FLAG_TAB && e[1] == 0 && e[2] == 0 && e[3] == 0 &&
          e[4] == 0 && e[5] == 0);
    CHECK(af_get16(e + AF_EXTENSION_ENTRY_HEAD) == h1);
    CHECK(memcmp(e + head, first.data, h1) == 0);
    e += head + h1;
    CHECK(af_get16(e) == head + h2);
    e += 2;
    CHECK(e[0] == AF_EXT_FLAG_UNSIGNED && e[2] == 0 && e[4] == 0);
    CHECK(af_get16(e + AF_EXTENSION_ENTRY_HEAD) == h2);
    CHECK(memcmp(e + head, img.data, h2) == 0);

    // An extension with a module, installed by firmware with WAMR.
    add_module(fake.flash + ext("a")->offset, ext("a")->size);
    restart();
    CHECK(ok(cmd(AF_CMD_GET_EXTENSIONS, NULL, 0)));
    e = resp + AF_EXTENSIONS_HEAD + 2;
    CHECK(e[2] == AF_WASM_STATE_NOT_STARTED && e[3] == 0 &&
          e[4] == AF_WASM_REASON_OTHER_WAMR_VERSION && e[5] == 0);
}

static void test_cmd_install(void) {
    cmd_init();
    make(&img, (spec_t){.name = "ab", .metadata_len = 100,
                        .pad = 2 * AF_MAX_TRANSFER});
    CHECK(ok(ext_begin(A, &img, img.size, 0)));
    CHECK(failed(ext_begin(B, &img, img.size, 0), AF_ERR_INSTALL_IN_PROGRESS));
    // Another connection's write or finish closes it.
    CHECK(ext_write(B, 0, img.data, 10).close);
    CHECK(cmd_from(B, AF_CMD_EXT_FINISH, NULL, 0).close);
    CHECK(ok(ext_write(A, 0, img.data, AF_MAX_TRANSFER)));
    CHECK(failed(ext_write(A, 0, img.data, 10), AF_ERR_OUT_OF_RANGE));
    CHECK(ext_write(A, AF_MAX_TRANSFER, img.data, 0).close);
    CHECK(ext_write(A, AF_MAX_TRANSFER, img.data, AF_MAX_TRANSFER + 1).close);
    // Finishing early fails and ends the install.
    CHECK(failed(cmd(AF_CMD_EXT_FINISH, NULL, 0), AF_ERR_EXTENSION_INVALID));
    CHECK(ext_write(A, AF_MAX_TRANSFER, img.data, 10).close);
    CHECK(cmd(AF_CMD_EXT_FINISH, NULL, 0).close);

    // The reserved field isn't checked.
    uint8_t f[AF_EXT_BEGIN_LEN + 1] = {0};
    put32(f + AF_EXT_BEGIN_SIZE_OFFSET, img.size);
    sha(&img, f + AF_EXT_BEGIN_SHA256_OFFSET);
    put16(f + AF_EXT_BEGIN_FLAGS_OFFSET + 2, 0xffff);
    CHECK(ok(cmd(AF_CMD_EXT_BEGIN, f, AF_EXT_BEGIN_LEN)));
    CHECK(cmd(AF_CMD_EXT_BEGIN, f, AF_EXT_BEGIN_LEN - 1).close);
    CHECK(cmd(AF_CMD_EXT_BEGIN, f, AF_EXT_BEGIN_LEN + 1).close);
    CHECK(ok(cmd_install(AF_EXT_FLAG_TAB)));
    CHECK(cmd(AF_CMD_EXT_FINISH, "x", 1).close);
    CHECK(strcmp(names(), "ab") == 0 && ext("ab")->flags == AF_EXT_FLAG_TAB);

    // EXT_BEGIN's ranges, and RESTARTING. Another connection's install wins.
    CHECK(failed(ext_begin(A, &img, 0, 0), AF_ERR_OUT_OF_RANGE));
    CHECK(failed(ext_begin(A, &img, PART_SIZE + 1, 0), AF_ERR_NO_SPACE));
    CHECK(failed(ext_begin(A, &img, img.size, AF_EXT_FLAG_UNSIGNED << 1),
                 AF_ERR_OUT_OF_RANGE));
    uint8_t flags[AF_EXT_BEGIN_LEN] = {0};
    put32(flags + AF_EXT_BEGIN_SIZE_OFFSET, img.size);
    put16(flags + AF_EXT_BEGIN_FLAGS_OFFSET, AF_EXT_FLAG_UNSIGNED);
    CHECK(failed(cmd(AF_CMD_EXT_BEGIN, flags, sizeof(flags)),
                 AF_ERR_OUT_OF_RANGE));
    CHECK(failed(ext_begin(A, &img, PART_SIZE, 0), AF_ERR_NO_SPACE));
    core.restarting = true;
    CHECK(failed(ext_begin(A, &img, img.size, 0), AF_ERR_RESTARTING));
    core.restarting = false;
    CHECK(ok(ext_begin(B, &img, img.size, 0)));
    core.restarting = true;
    CHECK(failed(ext_begin(A, &img, img.size, 0), AF_ERR_INSTALL_IN_PROGRESS));
    core.restarting = false;
    af_ext_abort(&store, B);

    // A failed flash write ends the install.
    CHECK(ok(ext_begin(A, &img, img.size, 0)));
    fake.fail_write = true;
    CHECK(failed(ext_write(A, 0, img.data, 10), AF_ERR_INTERNAL_ERROR));
    fake.fail_write = false;
    CHECK(ext_write(A, 0, img.data, 10).close);

    // A wrong SHA-256, a module, and a failed save.
    make(&img, (spec_t){.name = "cd"});
    CHECK(ok(ext_begin(A, &img, img.size, 0)));
    img.data[img.size - 1] ^= 1;
    CHECK(ok(ext_write(A, 0, img.data, img.size)));
    CHECK(failed(cmd(AF_CMD_EXT_FINISH, NULL, 0), AF_ERR_EXTENSION_INVALID));
    make(&img, (spec_t){.name = "cd", .pad = 64});
    add_module(img.data, img.size);
    CHECK(failed(cmd_install(0), AF_ERR_EXTENSION_UNSUPPORTED));
    make(&img, (spec_t){.name = "cd"});
    fake.fail_save = true;
    CHECK(failed(cmd_install(0), AF_ERR_INTERNAL_ERROR));
    fake.fail_save = false;
    CHECK(strcmp(names(), "ab") == 0);
}

static void test_cmd_remove(void) {
    cmd_init();
    make(&img, (spec_t){.name = "ab"});
    CHECK(ok(cmd_install(0)));
    make(&img, (spec_t){.name = "cd"});
    CHECK(ok(cmd_install(0)));
    uint8_t f[64];
    size_t n = name_field(f, "a");
    CHECK(failed(cmd(AF_CMD_EXT_REMOVE, f, n), AF_ERR_OUT_OF_RANGE));
    n = name_field(f, "ab");
    CHECK(cmd(AF_CMD_EXT_REMOVE, f, n - 1).close);
    CHECK(cmd(AF_CMD_EXT_REMOVE, f, 1).close);
    f[n] = 0;
    CHECK(cmd(AF_CMD_EXT_REMOVE, f, n + 1).close);
    fake.fail_save = true;
    CHECK(failed(cmd(AF_CMD_EXT_REMOVE, f, n), AF_ERR_INTERNAL_ERROR));
    fake.fail_save = false;
    CHECK(ok(cmd(AF_CMD_EXT_REMOVE, f, n)) && resp_len == 0);
    CHECK(strcmp(names(), "cd") == 0);
    CHECK(failed(cmd(AF_CMD_EXT_REMOVE, f, n), AF_ERR_OUT_OF_RANGE));
}

// A SET_EXTENSIONS request. Returns its length.
static size_t set_req(uint8_t *f, const char *const *names_in,
                      const uint16_t *flags, uint16_t reserved, size_t count) {
    put16(f, (uint16_t)count);
    size_t n = AF_SET_EXTENSIONS_HEAD;
    for (size_t i = 0; i < count; i++) {
        uint8_t *e = f + n + 2;
        put16(e, flags[i]);
        put16(e + 2, reserved);
        size_t len = AF_SET_EXTENSIONS_ENTRY_HEAD;
        len += name_field(e + len, names_in[i]);
        put16(f + n, (uint16_t)len);
        n += 2 + len;
    }
    return n;
}

static void test_cmd_set_extensions(void) {
    cmd_init();
    uint8_t f[256];
    CHECK(ok(cmd(AF_CMD_SET_EXTENSIONS, f, set_req(f, NULL, NULL, 0, 0))));
    make(&img, (spec_t){.name = "a"});
    CHECK(ok(cmd_install(AF_EXT_FLAG_TAB)));
    make(&img, (spec_t){.name = "b"});
    CHECK(ok(cmd_install(AF_EXT_FLAG_UNSIGNED)));
    const char *ba[] = {"b", "a"};
    const uint16_t tab_none[] = {AF_SET_EXT_FLAG_TAB, 0};
    // The reserved field isn't checked.
    size_t n = set_req(f, ba, tab_none, 0xffff, 2);
    CHECK(ok(cmd(AF_CMD_SET_EXTENSIONS, f, n)) && resp_len == 0);
    CHECK(strcmp(names(), "b a") == 0);
    CHECK(ext("b")->flags == (AF_EXT_FLAG_TAB | AF_EXT_FLAG_UNSIGNED));
    CHECK(ext("a")->flags == 0);

    const uint16_t reserved_bit[] = {AF_SET_EXT_FLAG_TAB << 1, 0};
    CHECK(failed(cmd(AF_CMD_SET_EXTENSIONS, f,
                     set_req(f, ba, reserved_bit, 0, 2)),
                 AF_ERR_OUT_OF_RANGE));
    const char *bb[] = {"b", "b"};
    CHECK(failed(cmd(AF_CMD_SET_EXTENSIONS, f, set_req(f, bb, tab_none, 0, 2)),
                 AF_ERR_OUT_OF_RANGE));
    CHECK(failed(cmd(AF_CMD_SET_EXTENSIONS, f, set_req(f, ba, tab_none, 0, 1)),
                 AF_ERR_OUT_OF_RANGE));
    CHECK(strcmp(names(), "b a") == 0);

    // Wrong lengths.
    n = set_req(f, ba, tab_none, 0, 2);
    CHECK(cmd(AF_CMD_SET_EXTENSIONS, f, 1).close);
    CHECK(cmd(AF_CMD_SET_EXTENSIONS, f, n - 1).close);
    CHECK(cmd(AF_CMD_SET_EXTENSIONS, f, n + 1).close);
    CHECK(cmd(AF_CMD_SET_EXTENSIONS, f, AF_SET_EXTENSIONS_HEAD + 3).close);
    put16(f, 3);
    CHECK(cmd(AF_CMD_SET_EXTENSIONS, f, n).close);
    put16(f, 0xffff);
    CHECK(cmd(AF_CMD_SET_EXTENSIONS, f, n).close);
    fake.fail_save = true;
    CHECK(failed(cmd(AF_CMD_SET_EXTENSIONS, f, set_req(f, ba, tab_none, 0, 2)),
                 AF_ERR_INTERNAL_ERROR));
    fake.fail_save = false;
}

// Whether the request closes the connection and leaves the list of
// test_cmd_set_extensions_entry_lengths() as it was.
static bool closes_unchanged(const uint8_t *f, size_t n) {
    return cmd(AF_CMD_SET_EXTENSIONS, f, n).close &&
           strcmp(names(), "b a") == 0 && ext("a")->flags == 0 &&
           ext("b")->flags == 0;
}

static void test_cmd_set_extensions_entry_lengths(void) {
    cmd_init();
    make(&img, (spec_t){.name = "b"});
    CHECK(ok(cmd_install(0)));
    make(&img, (spec_t){.name = "a"});
    CHECK(ok(cmd_install(0)));
    // The request would put "a" first and tick its checkbox.
    const char *ab[] = {"a", "b"};
    const uint16_t flags[] = {AF_SET_EXT_FLAG_TAB, 0};
    uint8_t f[64];
    size_t n = set_req(f, ab, flags, 0, 2);
    size_t at = AF_SET_EXTENSIONS_HEAD;
    for (unsigned i = 0; i < 2; i++) {
        uint16_t len = af_get16(f + at);
        size_t end = at + 2 + len;

        // Past the end of the message.
        put16(f + at, (uint16_t)(n - at - 1));
        CHECK(closes_unchanged(f, n));
        put16(f + at, 0xFFFF);
        CHECK(closes_unchanged(f, n));

        // Shorter than the fields, and shorter than the fixed ones.
        put16(f + at, len - 1);
        CHECK(closes_unchanged(f, n));
        put16(f + at, AF_SET_EXTENSIONS_ENTRY_HEAD - 1);
        CHECK(closes_unchanged(f, n));
        put16(f + at, 0);
        CHECK(closes_unchanged(f, n));

        // One byte more than the fields, then one less, with the message's
        // length to match.
        uint8_t wrong[64];
        memcpy(wrong, f, end);
        wrong[end] = 0;
        memcpy(wrong + end + 1, f + end, n - end);
        put16(wrong + at, len + 1);
        CHECK(closes_unchanged(wrong, n + 1));
        memcpy(wrong + end - 1, f + end, n - end);
        put16(wrong + at, len - 1);
        CHECK(closes_unchanged(wrong, n - 1));

        put16(f + at, len);
        at = end;
    }
    CHECK(at == n);
    CHECK(ok(cmd(AF_CMD_SET_EXTENSIONS, f, n)) && strcmp(names(), "a b") == 0);
}

// A list that doesn't fit its storage fails with NO_SPACE and nothing
// changes.
static void test_cmd_list_full(void) {
    cmd_init();
    make(&img, (spec_t){.name = "ab"});
    CHECK(ok(cmd_install(0)));
    make(&img, (spec_t){.name = "cd"});
    CHECK(ok(cmd_install(0)));
    fake.list_room = fake.list_len;
    make(&img, (spec_t){.name = "ef"});
    CHECK(failed(cmd_install(0), AF_ERR_NO_SPACE));
    make(&img, (spec_t){.name = "ab", .version = 2});
    CHECK(ok(cmd_install(0)));
    CHECK(metadata_first("ab") == 2);
    uint8_t f[64];
    const char *ba[] = {"cd", "ab"};
    const uint16_t flags[] = {AF_SET_EXT_FLAG_TAB, 0};
    CHECK(ok(cmd(AF_CMD_SET_EXTENSIONS, f, set_req(f, ba, flags, 0, 2))));
    fake.list_room = 1;
    CHECK(failed(cmd(AF_CMD_SET_EXTENSIONS, f, set_req(f, ba, flags, 0, 2)),
                 AF_ERR_NO_SPACE));
    size_t n = name_field(f, "ab");
    CHECK(failed(cmd(AF_CMD_EXT_REMOVE, f, n), AF_ERR_NO_SPACE));
    CHECK(strcmp(names(), "cd ab") == 0);
    restart();
    CHECK(strcmp(names(), "cd ab") == 0);
}

static void test_cmd_most_extensions(void) {
    cmd_init();
    char name[8];
    for (unsigned i = 0; i < AF_EXTENSIONS_MAX; i++) {
        snprintf(name, sizeof(name), "e%u", i);
        make(&img, (spec_t){.name = name});
        CHECK(ok(cmd_install(0)));
    }
    make(&img, (spec_t){.name = "new"});
    CHECK(failed(cmd_install(0), AF_ERR_NO_SPACE));
}

static void test_cmd_metadata(void) {
    cmd_init();
    make(&img, (spec_t){.name = "ab", .metadata_len = AF_EXT_METADATA_MAX,
                        .version = 3});
    CHECK(ok(cmd_install(0)));
    uint8_t f[64];
    size_t n = name_field(f, "ab");
    CHECK(ok(cmd(AF_CMD_GET_EXTENSION_METADATA, f, n)));
    CHECK(resp_len == AF_EXT_METADATA_MAX &&
          memcmp(resp, img.data + AF_EXT_IMAGE_HEAD + 2 + 2,
                 AF_EXT_METADATA_MAX) == 0);
    CHECK(cmd(AF_CMD_GET_EXTENSION_METADATA, f, n - 1).close);
    CHECK(cmd(AF_CMD_GET_EXTENSION_METADATA, f, n + 1).close);
    n = name_field(f, "a");
    CHECK(failed(cmd(AF_CMD_GET_EXTENSION_METADATA, f, n),
                 AF_ERR_OUT_OF_RANGE));
}

// A list that can't be read leaves the store not started. Every command then
// fails with INTERNAL_ERROR and the saved list is kept.
static void test_cmd_not_started(void) {
    cmd_init();
    make(&img, (spec_t){.name = "ab"});
    CHECK(ok(cmd_install(0)));
    uint8_t list[LIST_MAX];
    size_t list_len = fake.list_len;
    memcpy(list, fake.list, list_len);
    const int fails[] = {LOAD_LENGTH, LOAD_DATA};
    for (size_t i = 0; i < sizeof(fails) / sizeof(fails[0]); i++) {
        stop(&store);
        fake.fail_load = fails[i];
        CHECK(!af_ext_start(&store, &pf));
        fake.fail_load = 0;
        CHECK(store.pf == NULL && af_ext_count(&store) == 0);
        CHECK(failed(cmd(AF_CMD_GET_EXTENSIONS, NULL, 0),
                     AF_ERR_INTERNAL_ERROR));
        CHECK(failed(ext_begin(A, &img, img.size, 0), AF_ERR_INTERNAL_ERROR));
        CHECK(failed(ext_write(A, 0, img.data, img.size),
                     AF_ERR_INTERNAL_ERROR));
        CHECK(failed(cmd(AF_CMD_EXT_FINISH, NULL, 0), AF_ERR_INTERNAL_ERROR));
        CHECK(failed(cmd(AF_CMD_SET_EXTENSIONS, "\0", 2),
                     AF_ERR_INTERNAL_ERROR));
        uint8_t f[64];
        size_t n = name_field(f, "ab");
        CHECK(failed(cmd(AF_CMD_EXT_REMOVE, f, n), AF_ERR_INTERNAL_ERROR));
        CHECK(failed(cmd(AF_CMD_GET_EXTENSION_METADATA, f, n),
                     AF_ERR_INTERNAL_ERROR));
        CHECK(!af_ext_expire(&store));
        af_ext_abort(&store, A);
        CHECK(fake.list_len == list_len &&
              memcmp(fake.list, list, list_len) == 0);
    }
    restart();
    CHECK(strcmp(names(), "ab") == 0);
}

static void test_ext_cmd(void) {
    cmd_init();
    make(&img, (spec_t){.name = "ab"});
    CHECK(ok(cmd_install(0)));
    uint8_t p[64];
    name_field(p, "ab");
    CHECK(af_ext_cmd(&store, p) == AF_ERR_NOT_RUNNING);
    name_field(p, "a");
    CHECK(af_ext_cmd(&store, p) == AF_ERR_OUT_OF_RANGE);
    name_field(p, "abc");
    CHECK(af_ext_cmd(&store, p) == AF_ERR_OUT_OF_RANGE);
    name_field(p, "");
    CHECK(af_ext_cmd(&store, p) == AF_ERR_OUT_OF_RANGE);
}

// The extension commands over serial, where the serial install has no connection to
// close.
static af_serial_t serial;
static af_serial_result_t serialres;

// Sends the AIRFROG_CMD over serial. Returns the response's type, or 0 without
// one. The response's fields are in resp.
static uint16_t serial_cmd(uint16_t command, const void *f, size_t len) {
    static uint8_t msg[AF_HEADER_LEN + 2 + 4 + AF_MAX_TRANSFER];
    memset(msg, 0, AF_HEADER_LEN);
    put16(msg + AF_TYPE_OFFSET, AF_MSG_AIRFROG_CMD);
    put16(msg + AF_HEADER_LEN, command);
    if (len) {
        memcpy(msg + AF_HEADER_LEN + 2, f, len);
    }
    strcpy(serial.line, AF_SERIAL_PREFIX);
    serial.len = strlen(AF_SERIAL_PREFIX) +
             af_base64_encode(msg, AF_HEADER_LEN + 2 + len, serial.line + 4);
    free(serialres.reply);
    af_serial_request(&serial, &core, &platform, &serialres);
    resp_len = 0;
    if (!serialres.reply) {
        return 0;
    }
    static char text[2 * AF_SERIAL_LINE_MAX];
    size_t n = serialres.reply_len - 5;
    memcpy(text, serialres.reply + 4, n);
    if (!af_base64_decode(text, n, &n) || n < AF_HEADER_LEN) {
        CHECK(false);
        return 0;
    }
    const uint8_t *m = (const uint8_t *)text;
    CHECK(af_get16(m + AF_FLAGS_OFFSET) == AF_HEADER_FLAG_RESPONSE);
    resp_len = n - AF_HEADER_LEN;
    memcpy(resp, m + AF_HEADER_LEN, resp_len);
    return af_get16(m + AF_TYPE_OFFSET);
}

static void test_serial_install(void) {
    cmd_init();
    memset(&serial, 0, sizeof(serial));
    make(&img, (spec_t){.name = "serial1", .metadata_len = 50});
    uint8_t f[4 + 1000];
    put32(f, img.size);
    sha(&img, f + 4);
    memset(f + 36, 0, 4 + AF_SIGNATURE_LEN);
    CHECK(serial_cmd(AF_CMD_EXT_BEGIN, f, AF_EXT_BEGIN_LEN) == AF_MSG_AIRFROG_CMD &&
          resp_len == 0);
    // The install is the serial connection's.
    CHECK(failed(ext_begin(A, &img, img.size, 0), AF_ERR_INSTALL_IN_PROGRESS));
    CHECK(ext_write(A, 0, img.data, 10).close);
    put32(f, 0);
    memcpy(f + 4, img.data, img.size);
    CHECK(serial_cmd(AF_CMD_EXT_WRITE, f, 4 + img.size) == AF_MSG_AIRFROG_CMD &&
          resp_len == 0);
    CHECK(serial_cmd(AF_CMD_EXT_FINISH, NULL, 0) == AF_MSG_AIRFROG_CMD &&
          resp_len == 0);
    CHECK(serial_cmd(AF_CMD_GET_EXTENSIONS, NULL, 0) == AF_MSG_AIRFROG_CMD &&
          resp[0] == 1 && resp_len == 2 + 2 + AF_EXTENSION_ENTRY_HEAD + 2 +
                          AF_EXT_IMAGE_HEAD + 2 + 7);
    size_t n = name_field(f, "serial1");
    CHECK(serial_cmd(AF_CMD_GET_EXTENSION_METADATA, f, n) == AF_MSG_AIRFROG_CMD &&
          resp_len == 50);
    // ERROR, and a write without an install, which a WebSocket closes.
    CHECK(serial_cmd(AF_CMD_EXT_REMOVE, f, 3) == 0 &&
          strstr(serialres.why, "0x1b") != NULL);
    n = name_field(f, "over");
    CHECK(serial_cmd(AF_CMD_EXT_REMOVE, f, n) == AF_MSG_ERROR &&
          af_get16(resp) == AF_ERR_OUT_OF_RANGE);
    put32(f, 0);
    CHECK(serial_cmd(AF_CMD_EXT_WRITE, f, 14) == 0 &&
          strcmp(serialres.why, "AIRFROG_CMD 0x19: unknown command, wrong length "
                            "or no install") == 0);
    // The serial install ends 10 s after its last request.
    put32(f, img.size);
    sha(&img, f + 4);
    memset(f + 36, 0, 4 + AF_SIGNATURE_LEN);
    CHECK(serial_cmd(AF_CMD_EXT_BEGIN, f, AF_EXT_BEGIN_LEN) == AF_MSG_AIRFROG_CMD);
    fake.now += AF_INSTALL_MS;
    CHECK(af_ext_expire(&store));
    CHECK(ok(ext_begin(A, &img, img.size, 0)));
    free(serialres.reply);
    serialres.reply = NULL;
}

// EXT_BEGIN's signature over each interface.
static void test_cmd_interfaces(void) {
    const af_interface_t all[] = {AF_INTERFACE_STATION, AF_INTERFACE_SERIAL,
                                  AF_INTERFACE_AP, AF_INTERFACE_AP_FIRST_SETUP,
                                  AF_INTERFACE_AP_BUTTON};
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        cmd_init();
        iface = all[i];
        bool unsigned_ok = iface == AF_INTERFACE_SERIAL ||
                           iface == AF_INTERFACE_AP_BUTTON;
        make(&img, (spec_t){.name = "u", .metadata_len = 10});
        af_command_result_t r = cmd_install(AF_EXT_FLAG_UNSIGNED);
        CHECK(unsigned_ok ? ok(r) : failed(r, AF_ERR_NOT_PERMITTED));
        CHECK(af_ext_count(&store) == (unsigned_ok ? 1u : 0u));
        CHECK(store.install.owner == NULL);
        make(&img, (spec_t){.name = "s", .metadata_len = 10});
        CHECK(ok(cmd_install(AF_EXT_FLAG_TAB)));
        CHECK(ext("s") && ext("s")->flags == AF_EXT_FLAG_TAB);
        if (unsigned_ok) {
            CHECK(ext("u")->flags == AF_EXT_FLAG_UNSIGNED);
        }

        // A key ID that isn't Airfrog's, or neither 0 nor Ed.
        uint8_t f[AF_EXT_BEGIN_LEN] = {0};
        put32(f + AF_EXT_BEGIN_SIZE_OFFSET, img.size);
        sha(&img, f + AF_EXT_BEGIN_SHA256_OFFSET);
        sign(f + AF_EXT_BEGIN_SIGNATURE_OFFSET, img.data, img.size);
        f[AF_EXT_BEGIN_SIGNATURE_OFFSET + 9] ^= 1;
        CHECK(failed(cmd(AF_CMD_EXT_BEGIN, f, sizeof(f)),
                     AF_ERR_SIGNATURE_INVALID));
        memset(f + AF_EXT_BEGIN_SIGNATURE_OFFSET, 0, AF_SIGNATURE_LEN);
        f[AF_EXT_BEGIN_SIGNATURE_OFFSET] = 'E';
        CHECK(failed(cmd(AF_CMD_EXT_BEGIN, f, sizeof(f)),
                     AF_ERR_SIGNATURE_INVALID));
        CHECK(store.install.owner == NULL);
    }
    // A refused EXT_BEGIN leaves the caller's install as it was.
    cmd_init();
    iface = AF_INTERFACE_STATION;
    make(&img, (spec_t){.name = "s", .metadata_len = 10});
    CHECK(ok(ext_begin(A, &img, img.size, 0)));
    CHECK(ok(ext_write(A, 0, img.data, 10)));
    CHECK(failed(ext_begin(A, &img, img.size, AF_EXT_FLAG_UNSIGNED),
                 AF_ERR_NOT_PERMITTED));
    CHECK(store.install.owner == A && store.install.written == 10);
}

// A signature of other bytes fails EXT_FINISH, and the installed version
// stays. A signed update clears UNSIGNED.
static void test_cmd_signature(void) {
    cmd_init();
    make(&img, (spec_t){.name = "ab", .metadata_len = 100});
    CHECK(ok(cmd_install(AF_EXT_FLAG_UNSIGNED)));
    const af_ext_t was = *ext("ab");
    image_t *other = malloc(sizeof(*other));
    if (!other) {
        CHECK(false);
        return;
    }
    make(other, (spec_t){.name = "ab", .metadata_len = 100, .version = 1});
    uint8_t f[AF_EXT_BEGIN_LEN] = {0};
    put32(f + AF_EXT_BEGIN_SIZE_OFFSET, other->size);
    sha(other, f + AF_EXT_BEGIN_SHA256_OFFSET);
    sign(f + AF_EXT_BEGIN_SIGNATURE_OFFSET, img.data, img.size);
    CHECK(ok(cmd(AF_CMD_EXT_BEGIN, f, sizeof(f))));
    CHECK(ok(ext_write(A, 0, other->data, other->size)));
    CHECK(failed(cmd(AF_CMD_EXT_FINISH, NULL, 0), AF_ERR_SIGNATURE_INVALID));
    CHECK(af_ext_count(&store) == 1 && same_ext(ext("ab"), &was));
    CHECK(store.install.owner == NULL);

    img = *other;
    free(other);
    CHECK(ok(cmd_install(0)) && ext("ab")->flags == 0);
    CHECK(metadata_first("ab") == 1);
}

// A firmware that runs modules for model 1 and WAMR 2.4.5.
static uint32_t busy_offset;
static uint32_t busy_len;

static void f_module_state(void *ctx, const char *name, size_t len,
                           uint32_t image_offset, af_wasm_state_t *state,
                           af_wasm_reason_t *reason) {
    (void)ctx;
    (void)image_offset;
    *state = AF_WASM_STATE_STOPPED;
    *reason = len == 8 && memcmp(name, "watchdog", 8) == 0
                  ? AF_WASM_REASON_TIMED_OUT
                  : AF_WASM_REASON_CRASHED;
}

static uint32_t f_busy_end(void *ctx, uint32_t offset, uint32_t len) {
    (void)ctx;
    return busy_len && busy_offset < offset + len &&
                   busy_offset + busy_len > offset
               ? busy_offset + busy_len
               : 0;
}

static af_ext_platform_t pf_wamr;

static void reset_wamr(void) {
    reset();
    pf_wamr = pf;
    pf_wamr.model = 1;
    memcpy(pf_wamr.wamr, "\x02\x04\x05", 3);
    pf_wamr.module_state = f_module_state;
    pf_wamr.busy_end = f_busy_end;
    busy_len = 0;
    stop(&store);
    CHECK(af_ext_start(&store, &pf_wamr));
}

static void test_module_runnable(void) {
    reset_wamr();
    make(&img, (spec_t){.name = "watchdog", .pad = 64});
    add_module(img.data, img.size);
    uint32_t size = img.size;
    CHECK(install_image(&img, 0) == AF_EXT_OK);
    CHECK(install((spec_t){.name = "ui"}, 0) == AF_EXT_OK);
    af_ext_entry_t e;
    af_ext_entry(&store, 0, &e);
    CHECK(e.wasm_state == AF_WASM_STATE_STOPPED &&
          e.wasm_reason == AF_WASM_REASON_TIMED_OUT);
    af_ext_module_t m;
    CHECK(af_ext_module(&store, 0, &m));
    CHECK(m.name_len == 8 && memcmp(m.name, "watchdog", 8) == 0);
    CHECK(strcmp(m.ns, ext("watchdog")->ns) == 0);
    CHECK(m.image_offset == ext("watchdog")->offset);
    CHECK(m.image_size == AF_EXT_SECTOR);
    CHECK(m.module_offset == m.image_offset + size - 64 &&
          m.module_len == 64);
    CHECK(!af_ext_module(&store, 1, &m));
    af_ext_entry(&store, 1, &e);
    CHECK(e.wasm_state == AF_WASM_STATE_NO_MODULE);

    // Another model or WAMR version.
    make(&img, (spec_t){.name = "other", .pad = 64});
    add_module(img.data, img.size);
    put16(img.data + AF_EXT_IMAGE_MODEL_OFFSET, 2);
    CHECK(install_image(&img, 0) == AF_EXT_EXTENSION_UNSUPPORTED);
    add_module(img.data, img.size);
    img.data[AF_EXT_IMAGE_WAMR_OFFSET + 2] = 4;
    CHECK(install_image(&img, 0) == AF_EXT_EXTENSION_UNSUPPORTED);
    CHECK(af_ext_count(&store) == 2);

    // An image installed by firmware with another WAMR version.
    const af_ext_t *w = ext("watchdog");
    fake.flash[w->offset + AF_EXT_IMAGE_WAMR_OFFSET + 1] = 3;
    stop(&store);
    CHECK(af_ext_start(&store, &pf_wamr));
    af_ext_entry(&store, 0, &e);
    CHECK(e.wasm_state == AF_WASM_STATE_NOT_STARTED &&
          e.wasm_reason == AF_WASM_REASON_OTHER_WAMR_VERSION);
    CHECK(!af_ext_module(&store, 0, &m));
}

// An image a module still runs from isn't free space.
static void test_busy(void) {
    reset_wamr();
    CHECK(install(sized("a", 2), 0) == AF_EXT_OK);
    CHECK(install(sized("b", 2), 0) == AF_EXT_OK);
    CHECK(af_ext_remove(&store, "a", 1) == AF_EXT_OK);
    busy_offset = 0;
    busy_len = 2 * AF_EXT_SECTOR;
    CHECK(install(sized("c", 1), 0) == AF_EXT_OK);
    CHECK(ext("c")->offset == 4 * AF_EXT_SECTOR);
    busy_len = 0;
    CHECK(install(sized("d", 2), 0) == AF_EXT_OK);
    CHECK(ext("d")->offset == 0);
}

// ---------------------------------------------------------------------------
// A module's claim (proto.c)
// ---------------------------------------------------------------------------

static int lock_depth;
static int lock_max;
// When set, the next lock sets its restarting, as a graceful RESTART on the
// server's task can while the extension task waits for the lock.
static af_core_t *restart_at_lock;

static void claim_lock(void) {
    if (++lock_depth > lock_max) {
        lock_max = lock_depth;
    }
    if (restart_at_lock) {
        restart_at_lock->restarting = true;
        restart_at_lock = NULL;
    }
}

static void claim_unlock(void) {
    lock_depth--;
}

static uint8_t claim_msg[AF_HEADER_LEN + 16];

// Sends a request of type with payload p[0..len) from conn, and replies to
// it when af_receive() does. Returns the request.
static af_request_t claim_send(af_core_t *c, af_conn_t *conn, uint16_t type,
                               const uint8_t *p, size_t len, int64_t now) {
    memset(claim_msg, 0, AF_HEADER_LEN);
    claim_msg[AF_TYPE_OFFSET] = (uint8_t)type;
    uint64_t counter = conn->rx_counter + 1;
    for (int i = 0; i < 8; i++) {
        claim_msg[AF_COUNTER_OFFSET + i] = (uint8_t)(counter >> (8 * i));
    }
    if (len > 0) {
        memcpy(claim_msg + AF_HEADER_LEN, p, len);
    }
    af_request_t req;
    af_receive(c, conn, AF_INTERFACE_STATION, claim_msg, AF_HEADER_LEN + len, now, &req);
    uint8_t out[AF_HEADER_LEN + AF_REPLY_MAX];
    af_reply(c, conn, out, req.reply_type, 0, now);
    return req;
}

static void test_module_claim(void) {
    static af_core_t c;
    memset(&c, 0, sizeof(c));
    c.lock = claim_lock;
    c.unlock = claim_unlock;
    c.manifest_url = "";
    uint8_t hello[AF_HEADER_LEN + AF_HELLO_HEAD + 2];
    size_t n;
    af_conn_t *conn = af_open(&c, AF_INTERFACE_STATION, 0, hello, &n);
    uint8_t gpio[AF_TARGET_CMD_HEAD + AF_GPIO_GET_LEN] = {AF_SVC_GPIO, 0,
                                                          AF_OP_GPIO_GET, 0};
    uint8_t read[AF_TARGET_CMD_HEAD + AF_SWD_READ_LEN] = {
        AF_SVC_SWD_MEMORY, 0, AF_OP_SWD_MEMORY_READ, 0};

    CHECK(af_claim_module(&c, 7, "watchdog", 0) == 0);
    uint32_t first = af_claim_module_number(&c, 7);
    CHECK(first != 0 && af_claim_number(&c, 0) == first);
    CHECK(af_claim_holder(&c, 0) == NULL);

    // A client's CLAIM is BUSY with the extension's name.
    af_request_t r = claim_send(&c, conn, AF_MSG_CLAIM, NULL, 0, 100);
    const char *busy = "watchdog";
    CHECK(r.reply_type == AF_MSG_ERROR && af_get16(r.reply) == AF_ERR_BUSY);
    CHECK(af_get16(r.reply + AF_BUSY_HEAD) == strlen(busy) &&
          memcmp(r.reply + AF_BUSY_HEAD + 2, busy, strlen(busy)) == 0);

    // The holder again, another module, and no time limit.
    CHECK(af_claim_module(&c, 7, "watchdog", 200) == 0);
    CHECK(af_claim_module_number(&c, 7) == first);
    CHECK(af_claim_module(&c, 8, "other", 300) == AF_ERR_BUSY);
    CHECK(af_claim_module_number(&c, 8) == 0);
    CHECK(af_claim_number(&c, 10 * AF_CLAIM_MS) == first);

    // The client's requests: NOT_CLAIMED, and a service without the claim.
    r = claim_send(&c, conn, AF_MSG_TARGET_CMD, gpio, sizeof(gpio), 400);
    CHECK(r.reply_type == AF_MSG_ERROR &&
          af_get16(r.reply) == AF_ERR_NOT_CLAIMED);
    r = claim_send(&c, conn, AF_MSG_TARGET_CMD, read, sizeof(read), 500);
    CHECK(r.action == AF_ACT_TARGET_REQUEST && r.claim == 0);
    CHECK(af_claim_module_number(&c, 7) == first);

    // Release.
    CHECK(af_claim_module_release(&c, 8) == 0);
    CHECK(af_claim_module_release(&c, 7) == first);
    CHECK(af_claim_module_release(&c, 7) == 0);
    CHECK(af_claim_number(&c, 600) == 0);

    // A client's claim: BUSY for a module, and a new number.
    r = claim_send(&c, conn, AF_MSG_CLAIM, NULL, 0, 1000);
    CHECK(r.reply_type == AF_MSG_CLAIM);
    uint32_t client = af_claim_number(&c, 1000);
    CHECK(client != 0 && client != first);
    CHECK(af_claim_module(&c, 7, "watchdog", 1000) == AF_ERR_BUSY);
    r = claim_send(&c, conn, AF_MSG_CLAIM, NULL, 0, 2000);
    CHECK(af_claim_number(&c, 2000) == client);
    r = claim_send(&c, conn, AF_MSG_TARGET_CMD, gpio, sizeof(gpio), 3000);
    CHECK(r.action == AF_ACT_TARGET_REQUEST && r.claim == client);

    // A module takes a claim that has lapsed. A client's RELEASE doesn't end
    // it.
    CHECK(af_claim_module(&c, 7, "watchdog", 3000 + AF_CLAIM_MS - 1) ==
          AF_ERR_BUSY);
    CHECK(af_claim_module(&c, 7, "watchdog", 3000 + AF_CLAIM_MS) == 0);
    uint32_t again = af_claim_module_number(&c, 7);
    CHECK(again != 0 && again != client);
    r = claim_send(&c, conn, AF_MSG_RELEASE, NULL, 0, 20000);
    CHECK(af_claim_number(&c, 20000) == again);
    af_closed(&c, conn);
    CHECK(af_claim_number(&c, 20000) == again);

    // RESTARTING, also for the holder, which keeps the claim.
    c.restarting = true;
    CHECK(af_claim_module(&c, 7, "watchdog", 21000) == AF_ERR_RESTARTING);
    CHECK(af_claim_module(&c, 8, "other", 21000) == AF_ERR_RESTARTING);
    CHECK(af_claim_number(&c, 21000) == again);

    // restarting set while the extension task waits for the lock.
    c.restarting = false;
    CHECK(af_claim_module_release(&c, 7) == again);
    restart_at_lock = &c;
    CHECK(af_claim_module(&c, 8, "other", 22000) == AF_ERR_RESTARTING);
    CHECK(af_claim_number(&c, 22000) == 0);

    CHECK(lock_depth == 0 && lock_max == 1);
}

static void test_target_offers(void) {
    uint8_t r[AF_TARGET_HEAD + 2 + 2 * AF_SERVICE_ENTRY_LEN] = {0};
    uint8_t *e = r + AF_TARGET_HEAD;
    e[0] = 2 * AF_SERVICE_ENTRY_LEN;
    e[2] = AF_SVC_SWD_MEMORY;
    e[6] = AF_SVC_GPIO;
    e[8] = AF_OP_GPIO_SET;
    CHECK(af_target_offers(r, sizeof(r), AF_SVC_SWD_MEMORY,
                           AF_OP_SWD_MEMORY_READ));
    CHECK(af_target_offers(r, sizeof(r), AF_SVC_GPIO, AF_OP_GPIO_SET));
    CHECK(!af_target_offers(r, sizeof(r), AF_SVC_GPIO, AF_OP_GPIO_GET));
    CHECK(!af_target_offers(r, sizeof(r), AF_SVC_RESET, AF_OP_RESET_RESET));
    // A count beyond the payload.
    CHECK(!af_target_offers(r, sizeof(r) - AF_SERVICE_ENTRY_LEN, AF_SVC_GPIO,
                            AF_OP_GPIO_SET));
    CHECK(!af_target_offers(r, AF_TARGET_HEAD, AF_SVC_SWD_MEMORY,
                            AF_OP_SWD_MEMORY_READ));
}

int main(void) {
    RUN(test_valid_images);
    RUN(test_invalid_names);
    RUN(test_invalid_headers);
    RUN(test_module_unsupported);
    RUN(test_sha256);
    RUN(test_sha256_of_flash);
    RUN(test_one_install);
    RUN(test_begin_again);
    RUN(test_timeout);
    RUN(test_restarting);
    RUN(test_begin_ends_install);
    RUN(test_begin_range);
    RUN(test_write_range);
    RUN(test_write_failure);
    RUN(test_first_gap);
    RUN(test_no_space);
    RUN(test_most_extensions);
    RUN(test_last_byte);
    RUN(test_update);
    RUN(test_update_no_space);
    RUN(test_failed_update);
    RUN(test_new_at_end);
    RUN(test_remove);
    RUN(test_namespaces);
    RUN(test_set_list);
    RUN(test_metadata);
    RUN(test_restart_keeps_list);
    RUN(test_records_at_start);
    RUN(test_power_loss_install);
    RUN(test_power_loss_update);
    RUN(test_power_loss_remove);
    RUN(test_power_loss_set_list);
    RUN(test_cmd_get_extensions);
    RUN(test_cmd_install);
    RUN(test_cmd_remove);
    RUN(test_cmd_set_extensions);
    RUN(test_cmd_set_extensions_entry_lengths);
    RUN(test_cmd_list_full);
    RUN(test_cmd_most_extensions);
    RUN(test_cmd_metadata);
    RUN(test_cmd_not_started);
    RUN(test_ext_cmd);
    RUN(test_module_runnable);
    RUN(test_busy);
    RUN(test_serial_install);
    RUN(test_cmd_interfaces);
    RUN(test_cmd_signature);
    RUN(test_module_claim);
    RUN(test_target_offers);
    stop(&store);
    printf("extensions: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
