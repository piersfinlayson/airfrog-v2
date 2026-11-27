// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

#include "extensions.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The saved list: format (2), count (2), then count records.
#define LIST_FORMAT 1u
#define LIST_HEAD 4u
// A record: offset (4), size (4), flags (2), reserved (2), ns (8).
#define RECORD_LEN 20u
#define RECORD_OFFSET 0u
#define RECORD_SIZE 4u
#define RECORD_FLAGS 8u
#define RECORD_NS 12u

#define FLAGS (AF_EXT_FLAG_TAB | AF_EXT_FLAG_UNSIGNED)

static uint16_t get16(const uint8_t *p) {
    return (uint16_t)(p[0] | p[1] << 8);
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

static void put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

static uint32_t sectors(uint32_t size) {
    return (size + AF_EXT_SECTOR - 1) / AF_EXT_SECTOR * AF_EXT_SECTOR;
}

static bool name_valid(const uint8_t *name, size_t len) {
    if (len == 0 || len > AF_EXT_NAME_MAX || name[0] == '-' ||
        name[len - 1] == '-') {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        uint8_t c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) {
            return false;
        }
    }
    return true;
}

// A part of len bytes at offset lies within the image and after its header.
// An empty part's offset is only checked against the image's size.
static bool part_inside(uint32_t offset, uint32_t len, uint32_t header_len,
                        uint32_t size) {
    if (len == 0) {
        return offset <= size;
    }
    return offset >= header_len && offset <= size && len <= size - offset;
}

// The header's layout, checked at install and at start. h is the image's
// first min(size, AF_EXT_HEADER_MAX) bytes.
static af_ext_result_t check_header(const uint8_t *h, uint32_t size,
                                    uint8_t *header_len) {
    if (size < AF_EXT_HEADER_MIN || memcmp(h, AF_EXT_IMAGE_MAGIC, 4) != 0) {
        return AF_EXT_EXTENSION_INVALID;
    }
    size_t name_len = get16(h + AF_EXT_IMAGE_HEAD);
    uint32_t len = AF_EXT_IMAGE_HEAD + 2u + (uint32_t)name_len;
    if (name_len > AF_EXT_NAME_MAX || len > size ||
        !name_valid(h + AF_EXT_IMAGE_HEAD + 2, name_len)) {
        return AF_EXT_EXTENSION_INVALID;
    }
    uint32_t metadata_offset = get32(h + AF_EXT_IMAGE_METADATA_OFFSET_OFFSET);
    uint32_t metadata_len = get32(h + AF_EXT_IMAGE_METADATA_LEN_OFFSET);
    uint32_t module_offset = get32(h + AF_EXT_IMAGE_MODULE_OFFSET_OFFSET);
    uint32_t module_len = get32(h + AF_EXT_IMAGE_MODULE_LEN_OFFSET);
    if (metadata_len == 0 || metadata_len > AF_EXT_METADATA_MAX ||
        !part_inside(metadata_offset, metadata_len, len, size) ||
        !part_inside(module_offset, module_len, len, size)) {
        return AF_EXT_EXTENSION_INVALID;
    }
    *header_len = (uint8_t)len;
    return AF_EXT_OK;
}

static bool has_module(const uint8_t *h) {
    return get32(h + AF_EXT_IMAGE_MODULE_LEN_OFFSET) > 0;
}

// Whether the image's module is for this firmware's model and WAMR
// version.
static bool runnable(const af_ext_platform_t *pf, const uint8_t *h) {
    return pf->model != 0 &&
           get16(h + AF_EXT_IMAGE_MODEL_OFFSET) == pf->model &&
           memcmp(h + AF_EXT_IMAGE_WAMR_OFFSET, pf->wamr, 3) == 0;
}

// Whether this firmware can install the image, whose header has passed
// check_header().
static af_ext_result_t check_runnable(const af_ext_platform_t *pf,
                                      const uint8_t *h) {
    if (has_module(h)) {
        return runnable(pf, h) ? AF_EXT_OK : AF_EXT_EXTENSION_UNSUPPORTED;
    }
    const uint8_t *wamr = h + AF_EXT_IMAGE_WAMR_OFFSET;
    if (get16(h + AF_EXT_IMAGE_MODEL_OFFSET) != 0 ||
        (wamr[0] | wamr[1] | wamr[2]) != 0) {
        return AF_EXT_EXTENSION_INVALID;
    }
    return AF_EXT_OK;
}

static const uint8_t *ext_name(const af_ext_t *e, size_t *len) {
    *len = get16(e->header + AF_EXT_IMAGE_HEAD);
    return e->header + AF_EXT_IMAGE_HEAD + 2;
}

static bool same_name(const af_ext_t *a, const af_ext_t *b) {
    size_t a_len, b_len;
    const uint8_t *a_name = ext_name(a, &a_len);
    const uint8_t *b_name = ext_name(b, &b_len);
    return a_len == b_len && memcmp(a_name, b_name, a_len) == 0;
}

static long find(const af_ext_store_t *store, const char *name, size_t len) {
    for (size_t i = 0; i < store->count; i++) {
        size_t n;
        const uint8_t *s = ext_name(&store->exts[i], &n);
        if (n == len && memcmp(s, name, len) == 0) {
            return (long)i;
        }
    }
    return -1;
}

static bool overlaps(const af_ext_t *e, uint32_t offset, uint32_t len) {
    return e->offset < offset + len && e->offset + sectors(e->size) > offset;
}

// The first free gap, in partition order, of at least len bytes.
static bool find_gap(const af_ext_store_t *store, uint32_t len,
                     uint32_t *offset) {
    const af_ext_platform_t *pf = store->pf;
    uint32_t start = 0;
    for (;;) {
        if (len > pf->size - start) {
            return false;
        }
        bool moved = false;
        uint32_t end = pf->busy_end ? pf->busy_end(pf->ctx, start, len) : 0;
        if (end) {
            start = sectors(end);
            moved = true;
        }
        for (size_t i = 0; i < store->count; i++) {
            const af_ext_t *e = &store->exts[i];
            if (overlaps(e, start, len)) {
                start = e->offset + sectors(e->size);
                moved = true;
            }
        }
        if (!moved) {
            *offset = start;
            return true;
        }
    }
}

// Saves exts as the list and makes it the store's. exts is freed if the save
// fails.
static af_ext_result_t commit(af_ext_store_t *store, af_ext_t *exts,
                              size_t count) {
    size_t len = LIST_HEAD + RECORD_LEN * count;
    uint8_t *buf = calloc(1, len);
    af_ext_result_t res = AF_EXT_INTERNAL_ERROR;
    if (buf) {
        put16(buf, LIST_FORMAT);
        put16(buf + 2, (uint16_t)count);
        for (size_t i = 0; i < count; i++) {
            uint8_t *r = buf + LIST_HEAD + RECORD_LEN * i;
            put32(r + RECORD_OFFSET, exts[i].offset);
            put32(r + RECORD_SIZE, exts[i].size);
            put16(r + RECORD_FLAGS, exts[i].flags);
            memcpy(r + RECORD_NS, exts[i].ns, AF_EXT_NS_MAX);
        }
        res = store->pf->save(store->pf->ctx, buf, len);
    }
    free(buf);
    if (res != AF_EXT_OK) {
        free(exts);
        return res;
    }
    free(store->exts);
    store->exts = exts;
    store->count = count;
    return AF_EXT_OK;
}

// A copy of the list with room for one more.
static af_ext_t *copy_list(const af_ext_store_t *store) {
    af_ext_t *exts = malloc((store->count + 1) * sizeof(*exts));
    if (exts && store->count) {
        memcpy(exts, store->exts, store->count * sizeof(*exts));
    }
    return exts;
}

// Reads a saved record's image header, and checks the record against the
// records accepted before it.
static bool record_valid(const af_ext_store_t *store, af_ext_t *e) {
    const af_ext_platform_t *pf = store->pf;
    if (e->offset % AF_EXT_SECTOR != 0 || e->size == 0 ||
        e->offset >= pf->size || e->size > pf->size - e->offset ||
        e->ns[0] == '\0' || memchr(e->ns, '\0', AF_EXT_NS_MAX) == NULL) {
        return false;
    }
    uint32_t n = e->size < AF_EXT_HEADER_MAX ? e->size : AF_EXT_HEADER_MAX;
    if (!pf->read(pf->ctx, e->offset, e->header, n) ||
        check_header(e->header, e->size, &e->header_len) != AF_EXT_OK) {
        return false;
    }
    for (size_t i = 0; i < store->count; i++) {
        const af_ext_t *other = &store->exts[i];
        if (same_name(other, e) || strcmp(other->ns, e->ns) == 0 ||
            overlaps(other, e->offset, sectors(e->size))) {
            return false;
        }
    }
    return true;
}

bool af_ext_start(af_ext_store_t *store, const af_ext_platform_t *pf) {
    memset(store, 0, sizeof(*store));
    size_t len = 0;
    if (!pf->load(pf->ctx, NULL, &len)) {
        return false;
    }
    uint8_t *buf = NULL;
    if (len > 0) {
        buf = malloc(len);
        if (!buf || !pf->load(pf->ctx, buf, &len)) {
            free(buf);
            return false;
        }
    }
    bool valid = len >= LIST_HEAD && get16(buf) == LIST_FORMAT &&
                 len == LIST_HEAD + RECORD_LEN * (size_t)get16(buf + 2);
    size_t count = valid ? get16(buf + 2) : 0;
    if (count) {
        store->exts = calloc(count, sizeof(*store->exts));
        if (!store->exts) {
            free(buf);
            return false;
        }
    }
    store->pf = pf;
    for (size_t i = 0; i < count; i++) {
        const uint8_t *r = buf + LIST_HEAD + RECORD_LEN * i;
        af_ext_t *e = &store->exts[store->count];
        e->offset = get32(r + RECORD_OFFSET);
        e->size = get32(r + RECORD_SIZE);
        e->flags = get16(r + RECORD_FLAGS) & FLAGS;
        memcpy(e->ns, r + RECORD_NS, AF_EXT_NS_MAX);
        if (record_valid(store, e)) {
            store->count++;
        }
    }
    free(buf);
    return true;
}

static void end_install(af_ext_store_t *store) {
    memset(&store->install, 0, sizeof(store->install));
}

bool af_ext_expire(af_ext_store_t *store) {
    const af_ext_platform_t *pf = store->pf;
    if (store->install.owner &&
        pf->now_ms(pf->ctx) - store->install.last_ms >= AF_INSTALL_MS) {
        end_install(store);
        return true;
    }
    return false;
}

af_ext_result_t af_ext_begin(af_ext_store_t *store, const void *owner,
                             uint32_t size, const uint8_t *sha256,
                             uint16_t flags, const af_verify_t *verify,
                             bool button, bool restarting) {
    const af_ext_platform_t *pf = store->pf;
    af_ext_install_t *in = &store->install;
    af_ext_expire(store);
    if (in->owner != NULL && in->owner != owner) {
        return AF_EXT_INSTALL_IN_PROGRESS;
    }
    end_install(store);
    if (restarting) {
        return AF_EXT_RESTARTING;
    }
    if ((flags & ~AF_SET_EXT_FLAG_TAB) != 0 || size == 0) {
        return AF_EXT_OUT_OF_RANGE;
    }
    uint32_t offset;
    if (size > pf->size || !find_gap(store, sectors(size), &offset)) {
        return AF_EXT_NO_SPACE;
    }
    in->owner = owner;
    in->offset = offset;
    in->size = size;
    in->flags = verify ? flags : flags | AF_EXT_FLAG_UNSIGNED;
    in->button = button;
    in->signed_image = verify != NULL;
    if (verify) {
        in->verify = *verify;
    }
    memcpy(in->sha256, sha256, AF_SHA256_LEN);
    in->last_ms = pf->now_ms(pf->ctx);
    return AF_EXT_OK;
}

af_ext_result_t af_ext_write(af_ext_store_t *store, const void *owner,
                             uint32_t offset, const uint8_t *data,
                             size_t len) {
    const af_ext_platform_t *pf = store->pf;
    af_ext_install_t *in = &store->install;
    af_ext_expire(store);
    if (owner == NULL || in->owner != owner) {
        return AF_EXT_NOT_INSTALLING;
    }
    in->last_ms = pf->now_ms(pf->ctx);
    if (len == 0 || offset != in->written || len > in->size - in->written) {
        return AF_EXT_OUT_OF_RANGE;
    }
    uint32_t end = in->written + (uint32_t)len;
    while (in->erased < end) {
        if (!pf->erase(pf->ctx, in->offset + in->erased, AF_EXT_SECTOR)) {
            end_install(store);
            return AF_EXT_INTERNAL_ERROR;
        }
        in->erased += AF_EXT_SECTOR;
    }
    if (!pf->write(pf->ctx, in->offset + offset, data, len)) {
        end_install(store);
        return AF_EXT_INTERNAL_ERROR;
    }
    if (in->signed_image) {
        af_verify_update(&in->verify, data, len);
    }
    in->written = end;
    return AF_EXT_OK;
}

static af_ext_result_t check_written(const af_ext_store_t *store,
                                     const af_ext_install_t *in) {
    const af_ext_platform_t *pf = store->pf;
    uint8_t buf[256];
    af_sha256_t hash;
    af_sha256_init(&hash);
    for (uint32_t done = 0; done < in->size;) {
        uint32_t n = in->size - done;
        n = n < sizeof(buf) ? n : sizeof(buf);
        if (!pf->read(pf->ctx, in->offset + done, buf, n)) {
            return AF_EXT_INTERNAL_ERROR;
        }
        af_sha256_update(&hash, buf, n);
        done += n;
    }
    uint8_t digest[AF_SHA256_LEN];
    af_sha256_final(&hash, digest);
    return af_equal(digest, in->sha256, AF_SHA256_LEN)
               ? AF_EXT_OK
               : AF_EXT_EXTENSION_INVALID;
}

// The lowest numbered namespace no extension has.
static void new_ns(const af_ext_store_t *store, char *ns) {
    for (unsigned n = 0;; n++) {
        snprintf(ns, AF_EXT_NS_MAX, "x%u", n);
        if (!af_ext_ns_used(store, ns)) {
            return;
        }
    }
}

af_ext_result_t af_ext_finish(af_ext_store_t *store, const void *owner) {
    const af_ext_platform_t *pf = store->pf;
    af_ext_expire(store);
    if (owner == NULL || store->install.owner != owner) {
        return AF_EXT_NOT_INSTALLING;
    }
    // Kept off the HTTP server task's stack.
    static af_ext_install_t in;
    in = store->install;
    end_install(store);
    if (in.written != in.size) {
        return AF_EXT_EXTENSION_INVALID;
    }
    af_ext_result_t r = check_written(store, &in);
    if (r != AF_EXT_OK) {
        return r;
    }
    if (in.signed_image && !af_verify_end(&in.verify)) {
        return AF_EXT_SIGNATURE_INVALID;
    }
    af_ext_t e = {.offset = in.offset, .size = in.size, .flags = in.flags};
    uint32_t n = in.size < AF_EXT_HEADER_MAX ? in.size : AF_EXT_HEADER_MAX;
    if (!pf->read(pf->ctx, in.offset, e.header, n)) {
        return AF_EXT_INTERNAL_ERROR;
    }
    r = check_header(e.header, in.size, &e.header_len);
    if (r == AF_EXT_OK) {
        r = check_runnable(pf, e.header);
    }
    if (r != AF_EXT_OK) {
        return r;
    }
    size_t name_len;
    const uint8_t *name = ext_name(&e, &name_len);
    long old = find(store, (const char *)name, name_len);
    if (old < 0 && store->count >= AF_EXTENSIONS_MAX) {
        return AF_EXT_NO_SPACE;
    }
    af_ext_t *exts = copy_list(store);
    if (!exts) {
        return AF_EXT_INTERNAL_ERROR;
    }
    size_t count = store->count;
    if (old >= 0) {
        const af_ext_t *o = &store->exts[old];
        e.flags = (o->flags & AF_EXT_FLAG_TAB) |
                  (in.flags & AF_EXT_FLAG_UNSIGNED);
        memcpy(e.ns, o->ns, AF_EXT_NS_MAX);
        exts[old] = e;
    } else {
        // The namespace may hold values left by a removal that didn't
        // finish.
        new_ns(store, e.ns);
        if (!pf->values_erase(pf->ctx, e.ns)) {
            free(exts);
            return AF_EXT_INTERNAL_ERROR;
        }
        exts[count++] = e;
    }
    return commit(store, exts, count);
}

void af_ext_abort(af_ext_store_t *store, const void *owner) {
    if (owner != NULL && store->install.owner == owner) {
        end_install(store);
    }
}

af_ext_result_t af_ext_remove(af_ext_store_t *store, const char *name,
                              size_t name_len) {
    const af_ext_platform_t *pf = store->pf;
    long i = find(store, name, name_len);
    if (i < 0) {
        return AF_EXT_OUT_OF_RANGE;
    }
    char ns[AF_EXT_NS_MAX];
    memcpy(ns, store->exts[i].ns, AF_EXT_NS_MAX);
    af_ext_t *exts = copy_list(store);
    if (!exts) {
        return AF_EXT_INTERNAL_ERROR;
    }
    memmove(&exts[i], &exts[i + 1],
            (store->count - (size_t)i - 1) * sizeof(*exts));
    af_ext_result_t r = commit(store, exts, store->count - 1);
    if (r != AF_EXT_OK) {
        return r;
    }
    // Values a failed erase leaves are erased at the next start
    // (storage.c) or when the namespace is next assigned.
    pf->values_erase(pf->ctx, ns);
    return AF_EXT_OK;
}

size_t af_ext_count(const af_ext_store_t *store) {
    return store->count;
}

void af_ext_entry(const af_ext_store_t *store, size_t index,
                  af_ext_entry_t *entry) {
    const af_ext_t *e = &store->exts[index];
    entry->flags = e->flags;
    entry->wasm_state = AF_WASM_STATE_NO_MODULE;
    entry->wasm_reason = AF_WASM_REASON_NONE;
    if (has_module(e->header) && runnable(store->pf, e->header) &&
        store->pf->module_state) {
        size_t len;
        const uint8_t *name = ext_name(e, &len);
        store->pf->module_state(store->pf->ctx, (const char *)name, len,
                                e->offset, &entry->wasm_state,
                                &entry->wasm_reason);
    } else if (has_module(e->header)) {
        // A module installed by firmware with another WAMR version.
        entry->wasm_state = AF_WASM_STATE_NOT_STARTED;
        entry->wasm_reason = AF_WASM_REASON_OTHER_WAMR_VERSION;
    }
    entry->header = e->header;
    entry->header_len = e->header_len;
}

af_ext_result_t af_ext_set_list(af_ext_store_t *store,
                                const af_ext_order_t *order, size_t count) {
    if (count != store->count) {
        return AF_EXT_OUT_OF_RANGE;
    }
    af_ext_t *exts = copy_list(store);
    bool *listed = calloc(count + 1, sizeof(*listed));
    if (!exts || !listed) {
        free(exts);
        free(listed);
        return AF_EXT_INTERNAL_ERROR;
    }
    for (size_t i = 0; i < count; i++) {
        long j = find(store, order[i].name, order[i].name_len);
        if ((order[i].flags & ~AF_SET_EXT_FLAG_TAB) != 0 || j < 0 ||
            listed[j]) {
            free(exts);
            free(listed);
            return AF_EXT_OUT_OF_RANGE;
        }
        listed[j] = true;
        exts[i] = store->exts[j];
        exts[i].flags &= (uint16_t)~AF_EXT_FLAG_TAB;
        if (order[i].flags & AF_SET_EXT_FLAG_TAB) {
            exts[i].flags |= AF_EXT_FLAG_TAB;
        }
    }
    free(listed);
    return commit(store, exts, count);
}

af_ext_result_t af_ext_metadata(const af_ext_store_t *store,
                                const char *name, size_t name_len,
                                uint8_t *out, size_t *len) {
    const af_ext_platform_t *pf = store->pf;
    long i = find(store, name, name_len);
    if (i < 0) {
        return AF_EXT_OUT_OF_RANGE;
    }
    const af_ext_t *e = &store->exts[i];
    uint32_t offset = get32(e->header + AF_EXT_IMAGE_METADATA_OFFSET_OFFSET);
    *len = get32(e->header + AF_EXT_IMAGE_METADATA_LEN_OFFSET);
    if (*len && !pf->read(pf->ctx, e->offset + offset, out, *len)) {
        return AF_EXT_INTERNAL_ERROR;
    }
    return AF_EXT_OK;
}

bool af_ext_module(const af_ext_store_t *store, size_t index,
                   af_ext_module_t *module) {
    const af_ext_t *e = &store->exts[index];
    if (!has_module(e->header) || !runnable(store->pf, e->header)) {
        return false;
    }
    module->name = (const char *)ext_name(e, &module->name_len);
    module->ns = e->ns;
    module->image_offset = e->offset;
    module->image_size = sectors(e->size);
    module->module_offset =
        e->offset + get32(e->header + AF_EXT_IMAGE_MODULE_OFFSET_OFFSET);
    module->module_len = get32(e->header + AF_EXT_IMAGE_MODULE_LEN_OFFSET);
    return true;
}

bool af_ext_installed(const af_ext_store_t *store, const char *name,
                      size_t name_len) {
    return find(store, name, name_len) >= 0;
}

bool af_ext_ns_used(const af_ext_store_t *store, const char *ns) {
    for (size_t i = 0; i < store->count; i++) {
        if (strcmp(store->exts[i].ns, ns) == 0) {
            return true;
        }
    }
    return false;
}
