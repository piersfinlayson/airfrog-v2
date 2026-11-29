// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// A connector pin's name is its line's name in AF_LINES with a hyphen for the
// underscore, for example J1-7. J2-2 and J2-3 are wired to J1-3 and J1-5. The
// ground and power pins and J2's DTR, RTS and EN aren't Airfrog's GPIOs.

#include "connector.h"

#include <string.h>

#define RLH \
    (AF_LEVEL_BIT(AF_PIN_LEVEL_RELEASED) | AF_LEVEL_BIT(AF_PIN_LEVEL_LOW) | \
     AF_LEVEL_BIT(AF_PIN_LEVEL_HIGH))
#define RL \
    (AF_LEVEL_BIT(AF_PIN_LEVEL_RELEASED) | AF_LEVEL_BIT(AF_PIN_LEVEL_LOW))

#define LINE(name, mini, pro, drive) \
    {AF_LINE_##name, AF_IS_PULL_LOW(drive) ? RL : RLH, !AF_IS_PULL_LOW(drive)},
static const af_connector_pin_t lines[] = {AF_LINES(LINE)};
#undef LINE

#define NAME(name, mini, pro, drive) #name,
static const char *const names[] = {AF_LINES(NAME)};
#undef NAME

static const struct {
    const char *name;
    af_line_t line;
} wired[] = {{"J2-2", AF_LINE_J1_3}, {"J2-3", AF_LINE_J1_5}};

static bool is_pin(const char *line, const char *name) {
    for (; *line && *name; line++, name++) {
        if (*name != (*line == '_' ? '-' : *line)) {
            return false;
        }
    }
    return *line == *name;
}

const af_connector_pin_t *af_connector_pin(const char *name) {
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (is_pin(names[i], name)) {
            return &lines[i];
        }
    }
    for (unsigned i = 0; i < sizeof(wired) / sizeof(wired[0]); i++) {
        if (strcmp(wired[i].name, name) == 0) {
            return &lines[wired[i].line - 1];
        }
    }
    return NULL;
}
