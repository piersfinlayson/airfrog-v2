/* image_commit.c's section follows esp_bootloader_desc_t while ESP-IDF's
   library is linked before this component's. */
ASSERT(af_bootloader_commit == esp_bootloader_desc + 80,
       "af_bootloader_commit isn't after esp_bootloader_desc_t")
