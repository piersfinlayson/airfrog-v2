// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// J1-4 and J1-6, each pulled low by an N-MOSFET, and the recovery button.

#ifndef BOARD_H
#define BOARD_H

#include <stdbool.h>
#include <stdint.h>

typedef enum board_line {
    BOARD_J1_4,
    BOARD_J1_6,
} board_line_t;

// Sets every pin to its safe state and samples the recovery button. J1-10 and
// J1-8 are left as inputs. Call it first.
void board_init(void);

// Pulls the line low until board_release().
void board_hold(board_line_t line);
void board_release(board_line_t line);

bool board_recovery_at_boot(void);
bool board_recovery_now(void);

#endif
