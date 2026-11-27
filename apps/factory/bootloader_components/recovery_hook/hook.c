// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The bootloader hook: components/recovery's recovery_hook() with the
// bootloader's I/O.

#include <string.h>

#include "bootloader_common.h"
#include "bootloader_config.h"
#include "bootloader_flash_priv.h"
#include "bootloader_utility.h"
#include "esp_cpu.h"
#include "esp_flash_partitions.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_rom_gpio.h"
#include "esp_rom_sys.h"
#include "hal/gpio_ll.h"
#include "hal/wdt_hal.h"
#include "pins.h"
#include "recovery.h"
#include "soc/gpio_sig_map.h"

#define SETTLE_US 1000u
#define ERASE_BLOCK 0x10000u

static const char *TAG = "recovery";

static const char *const SETTINGS[] = {"nvs", "extensions", "ext_values"};

typedef struct hook {
    uint32_t ticks_per_us;
    uint32_t next;
    uint32_t button_from;
    bool settled;
    // A line read low.
    bool low;
} hook_t;

// The position of the partition labelled label, or a zero size.
static esp_partition_pos_t partition(const char *label) {
    esp_partition_pos_t pos = {0};
    const esp_partition_info_t *table =
        bootloader_mmap(ESP_PARTITION_TABLE_OFFSET, ESP_PARTITION_TABLE_MAX_LEN);
    if (!table) {
        return pos;
    }
    int n;
    if (esp_partition_table_verify(table, false, &n) == ESP_OK) {
        for (int i = 0; i < n; i++) {
            if (strncmp((const char *)table[i].label, label,
                        sizeof(table[i].label)) == 0) {
                pos = table[i].pos;
                break;
            }
        }
    }
    bootloader_munmap(table);
    return pos;
}

static void input(uint32_t pin, bool pull_up) {
    esp_rom_gpio_pad_select_gpio(pin);
    gpio_ll_input_enable(&GPIO, pin);
    gpio_ll_pulldown_dis(&GPIO, pin);
    if (pull_up) {
        gpio_ll_pullup_en(&GPIO, pin);
    } else {
        gpio_ll_pullup_dis(&GPIO, pin);
    }
}

static bool read_sector(void *ctx, uint8_t *buf) {
    (void)ctx;
    esp_partition_pos_t pos = partition("recovery");
    return pos.size >= RECOVERY_SECTOR_LEN &&
           bootloader_flash_read(pos.offset, buf, RECOVERY_SECTOR_LEN, false) ==
               ESP_OK;
}

static bool line(void *ctx, recovery_line_t l) {
    hook_t *h = ctx;
    bool high = gpio_ll_get_level(&GPIO, l == RECOVERY_J1_10 ? PIN_J1_10 : PIN_J1_8);
    if (!high) {
        h->low = true;
    }
    return high;
}

static void hold_j1_10(void *ctx, bool hold) {
    (void)ctx;
    if (hold) {
        gpio_ll_set_level(&GPIO, PIN_J1_10, 0);
        esp_rom_gpio_connect_out_signal(PIN_J1_10, SIG_GPIO_OUT_IDX, false, false);
        gpio_ll_output_enable(&GPIO, PIN_J1_10);
    } else {
        gpio_ll_output_disable(&GPIO, PIN_J1_10);
    }
}

static bool button(void *ctx) {
    hook_t *h = ctx;
    if (!h->settled) {
        while (esp_cpu_get_cycle_count() - h->button_from < SETTLE_US * h->ticks_per_us) {
        }
        h->settled = true;
    }
    return gpio_ll_get_level(&GPIO, PIN_RECOVERY) == 0;
}

static void start_samples(void *ctx) {
    hook_t *h = ctx;
    h->next = esp_cpu_get_cycle_count();
}

static void wait_sample(void *ctx) {
    hook_t *h = ctx;
    h->next += RECOVERY_SAMPLE_US * h->ticks_per_us;
    while ((int32_t)(esp_cpu_get_cycle_count() - h->next) < 0) {
    }
}

static void sleep_ms(void *ctx, uint32_t ms) {
    (void)ctx;
    esp_rom_delay_us(ms * 1000u);
}

static void feed_watchdog(void *ctx) {
    (void)ctx;
    wdt_hal_context_t rwdt = RWDT_HAL_CONTEXT_DEFAULT();
    wdt_hal_write_protect_disable(&rwdt);
    wdt_hal_feed(&rwdt);
    wdt_hal_write_protect_enable(&rwdt);
}

static void erase_settings(void *ctx) {
    ESP_LOGW(TAG, "Recovery button held. Erasing settings");
    for (size_t i = 0; i < sizeof(SETTINGS) / sizeof(SETTINGS[0]); i++) {
        esp_partition_pos_t pos = partition(SETTINGS[i]);
        for (uint32_t done = 0; done < pos.size;) {
            uint32_t n = pos.size - done < ERASE_BLOCK ? pos.size - done : ERASE_BLOCK;
            if (bootloader_flash_erase_range(pos.offset + done, n) != ESP_OK) {
                ESP_LOGE(TAG, "Settings partition erase failed: %s", SETTINGS[i]);
                break;
            }
            done += n;
            feed_watchdog(ctx);
        }
    }
}

static void record(void *ctx, recovery_reason_t reason) {
    (void)ctx;
    // The reason word isn't in the retained memory's CRC, but the bootloader
    // clears the whole retained memory when its CRC doesn't match, as after
    // power-up. Counting a boot makes the CRC match: a CRC of the zeroed
    // memory is 0xFFFFFFFF, which never matches.
    if (!bootloader_common_get_rtc_retain_mem_partition()) {
        bootloader_common_update_rtc_retain_mem(NULL, true);
    }
    uint32_t word = recovery_reason_word(reason);
    memcpy(bootloader_common_get_rtc_retain_mem()->custom, &word, sizeof(word));
}

// Called by the bootloader once flash is set up, before it chooses a
// partition.
void bootloader_after_init(void) {
    hook_t h = {
        .ticks_per_us = esp_rom_get_cpu_ticks_per_us(),
    };
    input(PIN_J1_10, false);
    input(PIN_J1_8, false);
    input(PIN_RECOVERY, true);
    h.button_from = esp_cpu_get_cycle_count();
    const recovery_io_t io = {
        .ctx = &h,
        .read_sector = read_sector,
        .line = line,
        .hold_j1_10 = hold_j1_10,
        .button = button,
        .start_samples = start_samples,
        .wait_sample = wait_sample,
        .sleep_ms = sleep_ms,
        .feed_watchdog = feed_watchdog,
        .erase_settings = erase_settings,
        .record = record,
    };
#if CONFIG_AIRFROG_QEMU
    (void)io;
    record(&h, CONFIG_AIRFROG_QEMU_REASON);
    recovery_boot_t boot = CONFIG_AIRFROG_QEMU_REASON == RECOVERY_REASON_PATTERN
                               ? RECOVERY_BOOT_FACTORY
                               : RECOVERY_BOOT_NORMAL;
#else
    recovery_boot_t boot = recovery_hook(&io);
#endif
    if (boot == RECOVERY_BOOT_FACTORY) {
        ESP_LOGI(TAG, "Recovery requested by the target");
    } else if (h.low) {
        ESP_LOGI(TAG, "Recovery request not received");
    }
    // Without a valid factory app, the bootloader chooses a slot from otadata
    // as it does without the hook.
    bootloader_state_t bs = {0};
    esp_image_metadata_t data;
    if (boot == RECOVERY_BOOT_FACTORY && bootloader_utility_load_partition_table(&bs) &&
        bs.factory.size &&
        esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &bs.factory, &data) == ESP_OK) {
        bootloader_utility_load_boot_image(&bs, FACTORY_INDEX);
    }
}
