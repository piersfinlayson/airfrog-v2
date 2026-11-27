// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The MCUs, firmware and boards Airfrog supports. All of Airfrog's MCU,
// firmware and board knowledge is here.

#ifndef AF_RULES_H
#define AF_RULES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "connector.h"

// MCUs

typedef enum af_mcu_id {
    AF_MCU_NONE,
    AF_MCU_RP2040,
    AF_MCU_RP2350,
    AF_MCU_STM32F103,
    AF_MCU_STM32F401,
    AF_MCU_STM32F411,
} af_mcu_id_t;

#define AF_MCU_PARTS_MAX 4

typedef struct af_mcu {
    af_mcu_id_t id;
    // TARGETID's TDESIGNER and TPARTNO.
    uint16_t designer;
    uint16_t parts[AF_MCU_PARTS_MAX];
    // TARGETSEL of core 0 on a multidrop SWD bus, 0 for none.
    uint32_t targetsel;
    // Core 0's MEM-AP on an ADIv6 debug port.
    uint64_t ap;
    // The end of the boot ROM, 0 for an MCU whose boot ROM Airfrog doesn't
    // check (stage 4).
    uint32_t boot_rom_end;
    // Stage 4 requires Secure access and an Arm core 0.
    bool secure_boot_rom;
    // The PICOBOOT service offered while the boot ROM runs.
    uint16_t picoboot;
} af_mcu_t;

extern const af_mcu_t af_mcus[];
extern const size_t af_mcu_count;

// The MCU a TARGETID identifies, or NULL.
const af_mcu_t *af_mcu_find(uint32_t targetid);

// Firmware

typedef struct af_firmware_rule {
    uint32_t id;
    // The MCU the SWD check applies to.
    af_mcu_id_t mcu;
    // The running test passes when VTOR is vector_table. 0 for none.
    uint32_t vector_table;
    // ORICP over I2C is the firmware's own protocol.
    bool oricp;
    // Airfrog may run SWD change checks while the firmware runs.
    bool swd_change_checks;
    // Offered while the own protocol responds.
    uint16_t services[2];
    size_t service_count;
    uint16_t boot_window_ms;
} af_firmware_rule_t;

// The firmware rules with id, or NULL.
const af_firmware_rule_t *af_firmware_find(uint32_t id);

// Reads len bytes of target memory at addr.
typedef bool (*af_read_t)(void *ctx, uint32_t addr, uint8_t *buf, size_t len);

// Runs the SWD check of every firmware whose rules include mcu. Returns the
// firmware found, or AF_FIRMWARE_NONE, and sets *board to the board it
// reports, or 0.
uint32_t af_firmware_swd_check(af_mcu_id_t mcu, af_read_t read, void *ctx,
                               uint32_t *board);

// The longest boot window of any supported firmware.
uint16_t af_boot_window_auto(void);

// The line ORICP's SDA is on for a board, or AF_LINE_NONE when the board
// doesn't identify it.
af_line_t af_oricp_sda(uint32_t board);

// Boards

typedef struct af_pin_name {
    const char *name;
    const char *pin;
    uint16_t role;
    // For reset and boot, the level that asserts it.
    uint16_t active_level;
} af_pin_name_t;

typedef struct af_board {
    uint32_t id;
    const char *target;
    // The board within the target. Empty when the target has only one board.
    // A One ROM board's name is the hw_rev its firmware reports.
    const char *name;
    // The pin map on Airfrog v0.2.0.
    const af_pin_name_t *pins;
    size_t pin_count;
    uint16_t reset_ms;
    uint16_t boot_delay_ms;
    uint16_t boot_hold_ms;
} af_board_t;

// The board with id, or NULL.
const af_board_t *af_board_find(uint32_t id);

// The board a firmware's hw_rev identifies, or 0.
uint32_t af_board_by_hw_rev(const char *hw_rev);

// Whether board is 0 or a board with a pin map on this Airfrog.
bool af_board_valid(uint32_t board);

// The entry of board's pin map with role, or NULL.
const af_pin_name_t *af_board_role(uint32_t board, uint16_t role);

// The connector pin a pin name, 8 bytes padded with zero bytes, refers to: a
// connector name or a name in board's pin map. NULL when it isn't one.
const af_connector_pin_t *af_pin_resolve(const uint8_t *name, uint32_t board);

// Writes GET_PIN_MAP's response for board and returns its length.
size_t af_pin_map_payload(uint32_t board, uint8_t *out);

// Writes GET_BOARDS's response and returns its length.
size_t af_boards_payload(uint8_t *out);

#endif
