// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The commit every factory app image contains at AF_IMAGE_COMMIT_OFFSET.
// ESP-IDF places .rodata_custom_desc right after esp_app_desc_t, which follows
// the image header and the first segment's header.

#include "airfrog_commit.h"
#include "airfrog_image.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"

_Static_assert(AF_IMAGE_COMMIT_OFFSET == sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) +
                                             sizeof(esp_app_desc_t),
               "AF_IMAGE_COMMIT_OFFSET isn't after esp_app_desc_t");
_Static_assert(sizeof(AIRFROG_COMMIT) - 1 <= AF_IMAGE_COMMIT_LEN,
               "the commit is longer than AF_IMAGE_COMMIT_LEN");

__attribute__((used, section(".rodata_custom_desc")))
const char af_image_commit[AF_IMAGE_COMMIT_LEN] = AIRFROG_COMMIT;
