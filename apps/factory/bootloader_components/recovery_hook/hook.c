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
    bool clock_started;
    uint32_t ms;
    // The cycle count at ms.
    uint32_t ms_cycles;
    // The settings partition being erased, the next to erase and how much of
    // it is erased.
    esp_partition_pos_t erasing;
    size_t next_settings;
    uint32_t erased;
    bool led_output;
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
    esp_partition_pos_t pos = partition("boot_settings");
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
    return gpio_ll_get_level(&GPIO, PIN_RECOVERY_BUTTON) == 0;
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

// The cycle count wraps after at least 17 s, which is longer than the time
// between calls.
static uint32_t now_ms(void *ctx) {
    hook_t *h = ctx;
    uint32_t now = esp_cpu_get_cycle_count();
    if (!h->clock_started) {
        h->clock_started = true;
        h->ms_cycles = now;
    }
    uint32_t per_ms = h->ticks_per_us * 1000u;
    uint32_t n = (now - h->ms_cycles) / per_ms;
    h->ms_cycles += n * per_ms;
    h->ms += n;
    return h->ms;
}

static void feed_watchdog(void *ctx) {
    (void)ctx;
    wdt_hal_context_t rwdt = RWDT_HAL_CONTEXT_DEFAULT();
    wdt_hal_write_protect_disable(&rwdt);
    wdt_hal_feed(&rwdt);
    wdt_hal_write_protect_enable(&rwdt);
}

static bool erase_block(void *ctx) {
    hook_t *h = ctx;
    while (h->erased >= h->erasing.size) {
        if (h->next_settings == sizeof(SETTINGS) / sizeof(SETTINGS[0])) {
            return false;
        }
        if (h->next_settings == 0) {
            ESP_LOGW(TAG, "Recovery button held. Erasing settings");
        }
        h->erasing = partition(SETTINGS[h->next_settings++]);
        h->erased = 0;
    }
    uint32_t left = h->erasing.size - h->erased;
    uint32_t n = left < ERASE_BLOCK ? left : ERASE_BLOCK;
    if (bootloader_flash_erase_range(h->erasing.offset + h->erased, n) == ESP_OK) {
        h->erased += n;
    } else {
        ESP_LOGE(TAG, "Settings partition erase failed: %s",
                 SETTINGS[h->next_settings - 1]);
        h->erased = h->erasing.size;
    }
    return true;
}

static void status_led(void *ctx, bool on) {
    hook_t *h = ctx;
    gpio_ll_set_level(&GPIO, PIN_STATUS_LED, !on);
    if (!h->led_output) {
        esp_rom_gpio_pad_select_gpio(PIN_STATUS_LED);
        esp_rom_gpio_connect_out_signal(PIN_STATUS_LED, SIG_GPIO_OUT_IDX, false, false);
        gpio_ll_output_enable(&GPIO, PIN_STATUS_LED);
        h->led_output = true;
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
    input(PIN_RECOVERY_BUTTON, true);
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
        .now_ms = now_ms,
        .feed_watchdog = feed_watchdog,
        .erase_block = erase_block,
        .status_led = status_led,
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
