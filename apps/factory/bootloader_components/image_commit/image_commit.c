// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The commit every bootloader image contains at AF_BOOTLOADER_COMMIT_OFFSET.
// ESP-IDF places .data_bootloader_desc.* sections after esp_bootloader_desc_t,
// which follows the image header and the first segment's header. image_commit.ld
// checks it at the link.

#include "airfrog_commit.h"
#include "airfrog_image.h"
#include "esp_app_format.h"
#include "esp_bootloader_desc.h"

_Static_assert(AF_BOOTLOADER_COMMIT_OFFSET == sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) +
                                                  sizeof(esp_bootloader_desc_t),
               "AF_BOOTLOADER_COMMIT_OFFSET isn't after esp_bootloader_desc_t");
_Static_assert(sizeof(AIRFROG_COMMIT) - 1 <= AF_IMAGE_COMMIT_LEN,
               "the commit is longer than AF_IMAGE_COMMIT_LEN");

// aligned(16) pads it to the 16-byte alignment of the section after it. A gap
// there would split the image's first segment.
__attribute__((used, section(".data_bootloader_desc.airfrog_commit")))
const struct __attribute__((aligned(16))) {
    char text[AF_IMAGE_COMMIT_LEN];
} af_bootloader_commit = {AIRFROG_COMMIT};
