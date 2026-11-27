// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Airfrog v0.2.0's connector pins, J1 and J2, and the levels each supports.

#ifndef AF_CONNECTOR_H
#define AF_CONNECTOR_H

#include <stdbool.h>
#include <stdint.h>

#include "airfrog_awp.h"

// Airfrog's GPIOs that reach a connector pin, named by their J1 pin where
// they have one. J2-2 is wired to J1-3 and J2-3 to J1-5.
typedef enum af_line {
    AF_LINE_NONE,
    AF_LINE_J1_3,
    AF_LINE_J1_4,
    AF_LINE_J1_5,
    AF_LINE_J1_6,
    AF_LINE_J1_8,
    AF_LINE_J1_10,
    AF_LINE_J2_6,
    AF_LINE_J2_7,
    AF_LINE_J2_8,
    AF_LINE_COUNT,
} af_line_t;

#define AF_LINE_BIT(line) (1u << (line))
#define AF_LINES_SWD (AF_LINE_BIT(AF_LINE_J1_3) | AF_LINE_BIT(AF_LINE_J1_5))
#define AF_LINES_I2C (AF_LINE_BIT(AF_LINE_J1_8) | AF_LINE_BIT(AF_LINE_J1_10))
#define AF_LINES_CONSOLE (AF_LINE_BIT(AF_LINE_J2_7) | AF_LINE_BIT(AF_LINE_J2_8))

#define AF_LEVEL_BIT(level) (1u << (level))

typedef struct af_connector_pin {
    const char *name;
    af_line_t line;
    // AF_LEVEL_BIT() of each level the pin supports.
    uint8_t levels;
    bool readable;
} af_connector_pin_t;

// The connector pin with name, or NULL.
const af_connector_pin_t *af_connector_pin(const char *name);

#endif
