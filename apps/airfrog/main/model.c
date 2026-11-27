// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The model number every Airfrog firmware image contains at
// AF_IMAGE_MODEL_OFFSET. ESP-IDF places .rodata_custom_desc right after
// esp_app_desc_t, which follows the image header and the first segment's
// header.

#include <stdint.h>

#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "airfrog_image.h"

_Static_assert(AF_IMAGE_MODEL_OFFSET == sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) +
                                             sizeof(esp_app_desc_t),
               "AF_IMAGE_MODEL_OFFSET isn't after esp_app_desc_t");

__attribute__((used, section(".rodata_custom_desc"))) const uint16_t af_image_model = AF_MODEL;
