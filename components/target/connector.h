// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Airfrog's connector pins, J1 and J2, and the levels each supports.

#ifndef AF_CONNECTOR_H
#define AF_CONNECTOR_H

#include <stdbool.h>
#include <stdint.h>

#include "airfrog_awp.h"
#include "pins.h"

// AF_LINES (pins.h)
typedef enum af_line {
    AF_LINE_NONE,
#define AF_LINE_ENUM(name, mini, pro, drive) AF_LINE_##name,
    AF_LINES(AF_LINE_ENUM)
#undef AF_LINE_ENUM
    AF_LINE_COUNT,
} af_line_t;

#define AF_LINE_BIT(line) (1u << (line))
#define AF_LINES_SWD (AF_LINE_BIT(AF_LINE_J1_3) | AF_LINE_BIT(AF_LINE_J1_5))
#define AF_LINES_I2C (AF_LINE_BIT(AF_LINE_J1_8) | AF_LINE_BIT(AF_LINE_J1_10))
#define AF_LINES_CONSOLE (AF_LINE_BIT(AF_LINE_J2_7) | AF_LINE_BIT(AF_LINE_J2_8))

#define AF_LEVEL_BIT(level) (1u << (level))

typedef struct af_connector_pin {
    af_line_t line;
    // AF_LEVEL_BIT() of each level the pin supports.
    uint8_t levels;
    bool readable;
} af_connector_pin_t;

// The connector pin with name, or NULL.
const af_connector_pin_t *af_connector_pin(const char *name);

#endif
