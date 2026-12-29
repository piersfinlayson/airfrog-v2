// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

#include "rules.h"

#include <string.h>

#include "proto.h"

// ---------------------------------------------------------------------------
// MCUs
// ---------------------------------------------------------------------------

#define DESIGNER_RASPBERRY_PI 0x493u
#define DESIGNER_ST 0x020u

// TARGETID values, RP2040 datasheet 2.3.4.2 and RP2350 datasheet 3.5.1.
#define RP2040_TARGETID 0x01002927u
#define RP2350_TARGETID 0x00040927u
#define TARGETID_PART(v) ((uint16_t)((v) >> 12))

const af_mcu_t af_mcus[] = {
    {AF_MCU_RP2040, DESIGNER_RASPBERRY_PI, {TARGETID_PART(RP2040_TARGETID)},
     0x01002927u, 0, 0x4000u, false, 7},
    {AF_MCU_RP2350, DESIGNER_RASPBERRY_PI, {TARGETID_PART(RP2350_TARGETID)},
     0, 0x2000u, 0x8000u, true, 3},
    // STM32 DBGMCU device IDs, which their ROM tables contain as the part.
    {AF_MCU_STM32F103, DESIGNER_ST, {0x410, 0x412, 0x414, 0x430}, 0, 0, 0,
     false, 0},
    {AF_MCU_STM32F401, DESIGNER_ST, {0x423, 0x433}, 0, 0, 0, false, 0},
    {AF_MCU_STM32F411, DESIGNER_ST, {0x431}, 0, 0, 0, false, 0},
};
const size_t af_mcu_count = sizeof(af_mcus) / sizeof(af_mcus[0]);

const af_mcu_t *af_mcu_find(uint32_t targetid) {
    uint16_t designer = (targetid >> 1) & 0x7FFu;
    uint16_t part = TARGETID_PART(targetid);
    for (size_t i = 0; i < af_mcu_count; i++) {
        if (af_mcus[i].designer != designer) {
            continue;
        }
        for (unsigned j = 0; j < AF_MCU_PARTS_MAX; j++) {
            if (af_mcus[i].parts[j] && af_mcus[i].parts[j] == part) {
                return &af_mcus[i];
            }
        }
    }
    return NULL;
}

// ---------------------------------------------------------------------------
// Boards
// ---------------------------------------------------------------------------

// On most One ROM boards SWDIO and SWCLK are also image select pins SEL_D
// and SEL_C.
static const af_pin_name_t onerom_pins[] = {
    {"SWDIO", "J1-3", AF_PIN_ROLE_NONE, 0},
    {"SEL_D", "J1-3", AF_PIN_ROLE_NONE, 0},
    {"RUN", "J1-4", AF_PIN_ROLE_RESET, AF_PIN_LEVEL_LOW},
    {"SWCLK", "J1-5", AF_PIN_ROLE_NONE, 0},
    {"SEL_C", "J1-5", AF_PIN_ROLE_NONE, 0},
    {"BOOTSEL", "J1-6", AF_PIN_ROLE_BOOT, AF_PIN_LEVEL_LOW},
    {"SEL_B", "J1-8", AF_PIN_ROLE_NONE, 0},
    {"SEL_A", "J1-10", AF_PIN_ROLE_NONE, 0},
};

// fire-24-c, fire-28-a and fire-28-b don't have a GPIO on SWDIO or SWCLK.
static const af_pin_name_t onerom_swd_only_pins[] = {
    {"SWDIO", "J1-3", AF_PIN_ROLE_NONE, 0},
    {"RUN", "J1-4", AF_PIN_ROLE_RESET, AF_PIN_LEVEL_LOW},
    {"SWCLK", "J1-5", AF_PIN_ROLE_NONE, 0},
    {"BOOTSEL", "J1-6", AF_PIN_ROLE_BOOT, AF_PIN_LEVEL_LOW},
    {"SEL_B", "J1-8", AF_PIN_ROLE_NONE, 0},
    {"SEL_A", "J1-10", AF_PIN_ROLE_NONE, 0},
};

// J1-6 is the Pico's BOOTSEL test point.
static const af_pin_name_t pico_pins[] = {
    {"SWDIO", "J1-3", AF_PIN_ROLE_NONE, 0},
    {"RUN", "J1-4", AF_PIN_ROLE_RESET, AF_PIN_LEVEL_LOW},
    {"SWCLK", "J1-5", AF_PIN_ROLE_NONE, 0},
    {"BOOTSEL", "J1-6", AF_PIN_ROLE_BOOT, AF_PIN_LEVEL_LOW},
};

// BOOT0 selects the STM32's bootloader when high, and J1-6 can only pull low,
// so the pin map doesn't have a boot pin.
static const af_pin_name_t pill_pins[] = {
    {"SWDIO", "J1-3", AF_PIN_ROLE_NONE, 0},
    {"NRST", "J1-4", AF_PIN_ROLE_RESET, AF_PIN_LEVEL_LOW},
    {"SWCLK", "J1-5", AF_PIN_ROLE_NONE, 0},
};

#define ONEROM_TARGET "One ROM"
#define PINS(pins) pins, sizeof(pins) / sizeof(pins[0])
#define ONEROM(id, name) \
    {id, ONEROM_TARGET, name, PINS(onerom_pins), 20, 10, 100}
#define ONEROM_SWD_ONLY(id, name) \
    {id, ONEROM_TARGET, name, PINS(onerom_swd_only_pins), 20, 10, 100}

static const af_board_t boards[] = {
    {1, "Pico", "", PINS(pico_pins), 20, 10, 100},
    {2, "Pico 2", "", PINS(pico_pins), 20, 10, 100},
    {3, "Blue Pill", "", PINS(pill_pins), 20, 0, 0},
    {4, "Black Pill", "", PINS(pill_pins), 20, 0, 0},
    ONEROM_SWD_ONLY(0x100, "fire-24-c"),
    ONEROM(0x101, "fire-24-d"),
    ONEROM(0x102, "fire-24-e"),
    ONEROM(0x103, "fire-24-eadb01"),
    ONEROM(0x104, "fire-24-f"),
    ONEROM(0x105, "fire-24-g"),
    ONEROM_SWD_ONLY(0x106, "fire-28-a"),
    ONEROM_SWD_ONLY(0x107, "fire-28-b"),
    ONEROM(0x108, "fire-28-c"),
    ONEROM(0x109, "fire-28-d"),
    ONEROM(0x10A, "fire-32-a"),
    ONEROM(0x10B, "fire-32-b"),
    ONEROM(0x10C, "fire-32-c"),
    ONEROM(0x10D, "fire-40-a"),
    ONEROM(0x10E, "fire-40-b"),
    ONEROM(0x10F, "fire-40-c"),
};

static bool onerom_board(const af_board_t *b) {
    return strcmp(b->target, ONEROM_TARGET) == 0 && b->name[0] != '\0';
}

const af_board_t *af_board_find(uint32_t id) {
    for (size_t i = 0; i < sizeof(boards) / sizeof(boards[0]); i++) {
        if (boards[i].id == id) {
            return &boards[i];
        }
    }
    return NULL;
}

uint32_t af_board_by_hw_rev(const char *hw_rev) {
    for (size_t i = 0; i < sizeof(boards) / sizeof(boards[0]); i++) {
        if (onerom_board(&boards[i]) && strcmp(boards[i].name, hw_rev) == 0) {
            return boards[i].id;
        }
    }
    return 0;
}

bool af_board_valid(uint32_t board) {
    const af_board_t *b = af_board_find(board);
    return board == 0 || (b && b->pins);
}

const af_pin_name_t *af_board_role(uint32_t board, uint16_t role) {
    const af_board_t *b = af_board_find(board);
    for (size_t i = 0; b && i < b->pin_count; i++) {
        if (b->pins[i].role == role) {
            return &b->pins[i];
        }
    }
    return NULL;
}

const af_connector_pin_t *af_pin_resolve(const uint8_t *name,
                                         uint32_t board) {
    char s[AF_PIN_NAME_LEN + 1] = {0};
    memcpy(s, name, AF_PIN_NAME_LEN);
    // Bytes after the name are zero.
    size_t n = strlen(s);
    for (size_t i = n; i < AF_PIN_NAME_LEN; i++) {
        if (name[i] != 0) {
            return NULL;
        }
    }
    const af_connector_pin_t *pin = af_connector_pin(s);
    if (pin) {
        return pin;
    }
    const af_board_t *b = af_board_find(board);
    for (size_t i = 0; b && i < b->pin_count; i++) {
        if (strcmp(b->pins[i].name, s) == 0) {
            return af_connector_pin(b->pins[i].pin);
        }
    }
    return NULL;
}

static void put_name(uint8_t *p, const char *s) {
    memset(p, 0, AF_PIN_NAME_LEN);
    memcpy(p, s, strlen(s));
}

size_t af_pin_map_payload(uint32_t board, uint8_t *out) {
    const af_board_t *b = af_board_find(board);
    if (!b || !b->pins) {
        memset(out, 0, AF_PIN_MAP_HEAD);
        return AF_PIN_MAP_HEAD;
    }
    af_put32(out + AF_PIN_MAP_BOARD_OFFSET, b->id);
    af_put16(out + AF_PIN_MAP_RESET_MS_OFFSET, b->reset_ms);
    af_put16(out + AF_PIN_MAP_BOOT_DELAY_MS_OFFSET, b->boot_delay_ms);
    af_put16(out + AF_PIN_MAP_BOOT_HOLD_MS_OFFSET, b->boot_hold_ms);
    af_put16(out + AF_PIN_MAP_COUNT_OFFSET, (uint16_t)b->pin_count);
    uint8_t *e = out + AF_PIN_MAP_HEAD;
    for (size_t i = 0; i < b->pin_count; i++, e += AF_PIN_MAP_ENTRY_LEN) {
        memset(e, 0, AF_PIN_MAP_ENTRY_LEN);
        put_name(e + AF_PIN_MAP_ENTRY_NAME_OFFSET, b->pins[i].name);
        put_name(e + AF_PIN_MAP_ENTRY_PIN_OFFSET, b->pins[i].pin);
        af_put16(e + AF_PIN_MAP_ENTRY_ROLE_OFFSET, b->pins[i].role);
        af_put16(e + AF_PIN_MAP_ENTRY_ACTIVE_LEVEL_OFFSET,
                 b->pins[i].active_level);
    }
    return AF_PIN_MAP_HEAD + AF_PIN_MAP_ENTRY_LEN * b->pin_count;
}

size_t af_boards_payload(uint8_t *out) {
    size_t count = sizeof(boards) / sizeof(boards[0]);
    af_put16(out + AF_BOARDS_COUNT_OFFSET, (uint16_t)count);
    size_t n = AF_BOARDS_HEAD;
    for (size_t i = 0; i < count; i++) {
        uint8_t *e = out + n + 2;
        af_put32(e + AF_BOARD_ENTRY_BOARD_OFFSET, boards[i].id);
        size_t len = AF_BOARD_ENTRY_HEAD;
        len += af_put_text(e + len, boards[i].target);
        len += af_put_text(e + len, boards[i].name);
        af_put16(out + n, (uint16_t)len);
        n += 2 + len;
    }
    return n;
}

// ---------------------------------------------------------------------------
// Firmware
// ---------------------------------------------------------------------------

// One ROM's onerom_info_t at the start of flash, and the structures it points
// to, from One ROM's rust/metadata/metadata_schema.toml and One ROM Lab's
// rust/lab-metadata/metadata_schema.toml.
#define FLASH_BASE 0x10000000u
#define INFO_ADDR (FLASH_BASE + 0x200u)
#define INFO_LEN 64u
#define INFO_MAJOR 4u
#define INFO_MINOR 6u
#define INFO_METADATA 28u
#define INFO_FIRMWARE_TYPE 40u
#define FIRMWARE_TYPE_ONEROM 0xFFFFu
#define FIRMWARE_TYPE_LAB 1u
#define METADATA_MAGIC_LEN 16u
#define METADATA_HW 20u
#define HW_REV_MAX 32u

// One ROM before v0.7.0 isn't supported.
#define ONEROM_MIN_MINOR 7u

// Both firmware's vector tables are at the start of flash. Lab's boot window
// is unmeasured on hardware.
static const af_firmware_rule_t firmware[] = {
    {AF_FIRMWARE_ONE_ROM, AF_MCU_RP2350, FLASH_BASE, true, false,
     {AF_SVC_PICOBOOT_ORICP, AF_SVC_RBCP_ORICP}, 2, 25},
    {AF_FIRMWARE_ONE_ROM_LAB, AF_MCU_RP2350, FLASH_BASE, false, true, {0}, 0,
     0},
};

const af_firmware_rule_t *af_firmware_find(uint32_t id) {
    for (size_t i = 0; i < sizeof(firmware) / sizeof(firmware[0]); i++) {
        if (firmware[i].id == id) {
            return &firmware[i];
        }
    }
    return NULL;
}

uint16_t af_boot_window_auto(void) {
    uint16_t ms = 0;
    for (size_t i = 0; i < sizeof(firmware) / sizeof(firmware[0]); i++) {
        if (firmware[i].boot_window_ms > ms) {
            ms = firmware[i].boot_window_ms;
        }
    }
    return ms;
}

// Follows a metadata pointer to the hw_rev string: the metadata header's
// magic, its hardware pointer at METADATA_HW, then the hw_rev pointer at the
// start of the hardware structure.
static uint32_t board_of(af_read_t read, void *ctx, uint32_t metadata,
                         const char *magic) {
    uint8_t head[METADATA_HW + 4];
    uint8_t ptr[4];
    char hw_rev[HW_REV_MAX + 1] = {0};
    if (metadata < FLASH_BASE ||
        !read(ctx, metadata, head, sizeof(head)) ||
        memcmp(head, magic, METADATA_MAGIC_LEN) != 0 ||
        !read(ctx, af_get32(head + METADATA_HW), ptr, sizeof(ptr)) ||
        af_get32(ptr) == 0 ||
        !read(ctx, af_get32(ptr), (uint8_t *)hw_rev, HW_REV_MAX)) {
        return 0;
    }
    return af_board_by_hw_rev(hw_rev);
}

uint32_t af_firmware_swd_check(af_mcu_id_t mcu, af_read_t read, void *ctx,
                               uint32_t *board) {
    uint8_t info[INFO_LEN];
    *board = 0;
    if (mcu != AF_MCU_RP2350 || !read(ctx, INFO_ADDR, info, sizeof(info))) {
        return AF_FIRMWARE_NONE;
    }
    uint32_t metadata = af_get32(info + INFO_METADATA);
    if (memcmp(info, "ORRM", 4) == 0) {
        switch (af_get16(info + INFO_FIRMWARE_TYPE)) {
        case FIRMWARE_TYPE_ONEROM:
            *board = board_of(read, ctx, metadata, "ONEROM_METADATA");
            return AF_FIRMWARE_ONE_ROM;
        case FIRMWARE_TYPE_LAB:
            *board = board_of(read, ctx, metadata, "ONEROM_LAB_META");
            return AF_FIRMWARE_ONE_ROM_LAB;
        default:
            return AF_FIRMWARE_NONE;
        }
    }
    // One ROM before v0.8.0 wrote SDRR.
    if (memcmp(info, "SDRR", 4) == 0 &&
        (af_get16(info + INFO_MAJOR) > 0 ||
         af_get16(info + INFO_MINOR) >= ONEROM_MIN_MINOR)) {
        *board = board_of(read, ctx, metadata, "ONEROM_METADATA");
        return AF_FIRMWARE_ONE_ROM;
    }
    return AF_FIRMWARE_NONE;
}

af_line_t af_oricp_sda(uint32_t board) {
    const af_board_t *b = af_board_find(board);
    if (!b || !onerom_board(b)) {
        return AF_LINE_NONE;
    }
    // SEL_B on fire-24-d, -e and -eadb01, and SEL_A on the other One ROM
    // boards.
    if (board >= 0x101 && board <= 0x103) {
        return AF_LINE_J1_8;
    }
    return AF_LINE_J1_10;
}
