// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// J1-4 and J1-6 are each pulled low by an N-MOSFET, so they can't be driven
// high or read. The ground and power pins and J2's DTR, RTS and EN aren't
// Airfrog's GPIOs.

#include "connector.h"

#include <string.h>

#define RLH \
    (AF_LEVEL_BIT(AF_PIN_LEVEL_RELEASED) | AF_LEVEL_BIT(AF_PIN_LEVEL_LOW) | \
     AF_LEVEL_BIT(AF_PIN_LEVEL_HIGH))
#define RL \
    (AF_LEVEL_BIT(AF_PIN_LEVEL_RELEASED) | AF_LEVEL_BIT(AF_PIN_LEVEL_LOW))

static const af_connector_pin_t pins[] = {
    {"J1-1", AF_LINE_NONE, 0, false},   {"J1-2", AF_LINE_NONE, 0, false},
    {"J1-3", AF_LINE_J1_3, RLH, true},  {"J1-4", AF_LINE_J1_4, RL, false},
    {"J1-5", AF_LINE_J1_5, RLH, true},  {"J1-6", AF_LINE_J1_6, RL, false},
    {"J1-7", AF_LINE_NONE, 0, false},   {"J1-8", AF_LINE_J1_8, RLH, true},
    {"J1-9", AF_LINE_NONE, 0, false},   {"J1-10", AF_LINE_J1_10, RLH, true},
    {"J2-1", AF_LINE_NONE, 0, false},   {"J2-2", AF_LINE_J1_3, RLH, true},
    {"J2-3", AF_LINE_J1_5, RLH, true},  {"J2-4", AF_LINE_NONE, 0, false},
    {"J2-5", AF_LINE_NONE, 0, false},   {"J2-6", AF_LINE_J2_6, RLH, true},
    {"J2-7", AF_LINE_J2_7, RLH, true},  {"J2-8", AF_LINE_J2_8, RLH, true},
    {"J2-9", AF_LINE_NONE, 0, false},
};

const af_connector_pin_t *af_connector_pin(const char *name) {
    for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
        if (strcmp(pins[i].name, name) == 0) {
            return &pins[i];
        }
    }
    return NULL;
}
