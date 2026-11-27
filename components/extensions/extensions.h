// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Installed extensions: their images, the list and the install of a new image.
// It doesn't depend on ESP-IDF. One task calls every function.
//
// Each image starts at a sector boundary of the image partition and is never
// moved. The list is one record per extension, saved as a single value by
// af_ext_platform_t's save. That save is the only step that changes what is
// installed, so a power loss at any point leaves the list as it was before
// the operation or as it is after it. An image outside the list is free
// space.

#ifndef AF_EXTENSIONS_H
#define AF_EXTENSIONS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "airfrog_awp.h"
#include "sha256.h"
#include "signature.h"

#define AF_EXT_SECTOR 4096u

// The image header's name is a text field at AF_EXT_IMAGE_HEAD, a 2-byte
// length and its bytes.
#define AF_EXT_HEADER_MIN (AF_EXT_IMAGE_HEAD + 2u + 1u)
#define AF_EXT_HEADER_MAX (AF_EXT_IMAGE_HEAD + 2u + AF_EXT_NAME_MAX)

// Each extension's share of the saved values partition.
#define AF_EXT_VALUES_QUOTA 4096u

// An extension's saved values namespace name, "x" and a number, with its
// terminator.
#define AF_EXT_NS_MAX 8u

// Each value except AF_EXT_OK and AF_EXT_NOT_INSTALLING is the AWP ERROR code
// of the same name.
typedef enum af_ext_result {
    AF_EXT_OK,
    AF_EXT_OUT_OF_RANGE,
    AF_EXT_INSTALL_IN_PROGRESS,
    AF_EXT_EXTENSION_INVALID,
    AF_EXT_EXTENSION_UNSUPPORTED,
    AF_EXT_NO_SPACE,
    AF_EXT_RESTARTING,
    AF_EXT_SIGNATURE_INVALID,
    // A flash or saved list operation failed.
    AF_EXT_INTERNAL_ERROR,
    // The caller doesn't have an install in progress. It ended or never
    // started.
    AF_EXT_NOT_INSTALLING,
} af_ext_result_t;

typedef struct af_ext_platform {
    void *ctx;
    // The image partition's size, a multiple of AF_EXT_SECTOR.
    uint32_t size;
    bool (*read)(void *ctx, uint32_t offset, void *buf, size_t len);
    bool (*write)(void *ctx, uint32_t offset, const void *buf, size_t len);
    // offset and len are multiples of AF_EXT_SECTOR.
    bool (*erase)(void *ctx, uint32_t offset, uint32_t len);
    // Reads the saved list into buf, or its length when buf is NULL. *len is
    // buf's size on entry and the list's length on return, 0 when nothing is
    // saved.
    bool (*load)(void *ctx, void *buf, size_t *len);
    // Replaces the saved list. A power loss leaves the old list or the new
    // one. Returns AF_EXT_NO_SPACE when the list doesn't fit and
    // AF_EXT_INTERNAL_ERROR on any other failure.
    af_ext_result_t (*save)(void *ctx, const void *buf, size_t len);
    // Deletes every saved value in the namespace.
    bool (*values_erase)(void *ctx, const char *ns);
    int64_t (*now_ms)(void *ctx);
    // The model and WAMR version of the modules this firmware runs. 0 when
    // it doesn't run modules.
    uint16_t model;
    uint8_t wamr[3];
    // GET_EXTENSIONS's state and reason of the module of a running
    // extension, whose image is at image_offset. NULL when the firmware
    // doesn't run modules.
    void (*module_state)(void *ctx, const char *name, size_t len,
                         uint32_t image_offset, af_wasm_state_t *state,
                         af_wasm_reason_t *reason);
    // The end of an image extent in [offset, offset + len) that isn't free
    // although no extension in the list has it, or 0. NULL when there can't
    // be one.
    uint32_t (*busy_end)(void *ctx, uint32_t offset, uint32_t len);
} af_ext_platform_t;

typedef struct af_ext {
    uint32_t offset;
    uint32_t size;
    uint16_t flags;
    char ns[AF_EXT_NS_MAX];
    uint8_t header_len;
    uint8_t header[AF_EXT_HEADER_MAX];
} af_ext_t;

typedef struct af_ext_install {
    // NULL when no install is in progress.
    const void *owner;
    uint32_t offset;
    uint32_t size;
    uint32_t written;
    // The image's sectors below this are erased.
    uint32_t erased;
    uint16_t flags;
    uint8_t sha256[AF_SHA256_LEN];
    int64_t last_ms;
    // Started over the access point started with the recovery button.
    bool button;
    // The image's signature check, when it is signed.
    bool signed_image;
    af_verify_t verify;
} af_ext_install_t;

typedef struct af_ext_store {
    // NULL when the store isn't started.
    const af_ext_platform_t *pf;
    // In list order.
    af_ext_t *exts;
    size_t count;
    af_ext_install_t install;
} af_ext_store_t;

// GET_EXTENSIONS's entry.
typedef struct af_ext_entry {
    uint16_t flags;
    af_wasm_state_t wasm_state;
    af_wasm_reason_t wasm_reason;
    const uint8_t *header;
    size_t header_len;
} af_ext_entry_t;

// The WASM module of an extension, in the image partition. name isn't
// terminated.
typedef struct af_ext_module {
    const char *name;
    size_t name_len;
    const char *ns;
    uint32_t image_offset;
    // The image's sectors.
    uint32_t image_size;
    uint32_t module_offset;
    uint32_t module_len;
} af_ext_module_t;

// SET_EXTENSIONS's entry. name isn't terminated.
typedef struct af_ext_order {
    uint16_t flags;
    const char *name;
    size_t name_len;
} af_ext_order_t;

// Reads the saved list and each image's header. A record whose header layout
// isn't valid is left out. One with a WASM module is kept, and listed as not
// started. A list in the wrong format is treated as empty. Returns false, and
// leaves the store not started, when the list can't be read or memory can't
// be allocated.
bool af_ext_start(af_ext_store_t *store, const af_ext_platform_t *pf);

// EXT_BEGIN. owner is the caller's connection. verify is the signature's
// check, or NULL for an unsigned image. button is true over the access point
// started with the recovery button. restarting is true while a graceful
// restart waits.
af_ext_result_t af_ext_begin(af_ext_store_t *store, const void *owner,
                             uint32_t size, const uint8_t *sha256,
                             uint16_t flags, const af_verify_t *verify,
                             bool button, bool restarting);

// EXT_WRITE.
af_ext_result_t af_ext_write(af_ext_store_t *store, const void *owner,
                             uint32_t offset, const uint8_t *data,
                             size_t len);

// EXT_FINISH. The install ends whatever the result.
af_ext_result_t af_ext_finish(af_ext_store_t *store, const void *owner);

// Ends owner's install, if it has one. Called when its connection closes.
void af_ext_abort(af_ext_store_t *store, const void *owner);

// Ends an install AF_INSTALL_MS after its last begin or write. Returns
// true when it ended one.
bool af_ext_expire(af_ext_store_t *store);

// EXT_REMOVE. name isn't terminated.
af_ext_result_t af_ext_remove(af_ext_store_t *store, const char *name,
                              size_t name_len);

size_t af_ext_count(const af_ext_store_t *store);

// The extension at index in list order, index below af_ext_count().
void af_ext_entry(const af_ext_store_t *store, size_t index,
                  af_ext_entry_t *entry);

// SET_EXTENSIONS.
af_ext_result_t af_ext_set_list(af_ext_store_t *store,
                                const af_ext_order_t *order, size_t count);

// GET_EXTENSION_METADATA. out has room for AF_EXT_METADATA_MAX bytes.
af_ext_result_t af_ext_metadata(const af_ext_store_t *store,
                                const char *name, size_t name_len,
                                uint8_t *out, size_t *len);

// The module of the extension at index in list order, index below
// af_ext_count(). Returns false when the extension doesn't have a module for
// this firmware's model and WAMR version.
bool af_ext_module(const af_ext_store_t *store, size_t index,
                   af_ext_module_t *module);

// Whether the extension is installed. name isn't terminated.
bool af_ext_installed(const af_ext_store_t *store, const char *name,
                      size_t name_len);

// Whether an installed extension has the saved values namespace ns.
bool af_ext_ns_used(const af_ext_store_t *store, const char *ns);

#endif
