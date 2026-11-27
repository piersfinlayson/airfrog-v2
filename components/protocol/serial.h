// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Messages over serial: lines of "@af " then base64 of a message, its header
// and payload. Only HELLO, TARGET and AIRFROG_CMD are accepted, without
// AIRFROG_CMD's firmware update commands.

#ifndef AF_SERIAL_H
#define AF_SERIAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "command.h"
#include "proto.h"

#define AF_SERIAL_WHY_MAX 64u

typedef struct af_serial {
    // The line, a carriage return and a terminator.
    char line[AF_SERIAL_LINE_MAX + 2];
    size_t len;
    // The line being received is longer than AF_SERIAL_LINE_MAX.
    bool too_long;
} af_serial_t;

typedef struct af_serial_result {
    // The response line and its newline, from malloc(), or NULL. The caller
    // frees it.
    char *reply;
    size_t reply_len;
    // Why a message line was discarded, or empty.
    char why[AF_SERIAL_WHY_MAX];
    // The request ran but its response line couldn't be allocated.
    bool unsent;
    // The AIRFROG_CMD's command and result, or 0 when the line wasn't one.
    uint16_t command;
    af_command_result_t result;
} af_serial_result_t;

// Adds a byte received over serial. Returns true when it ends a line of at most
// AF_SERIAL_LINE_MAX bytes, which is then in `serial->line` without its line end.
bool af_serial_feed(af_serial_t *serial, uint8_t c);

// Handles the line in `serial->line`. A line that isn't a message has no result.
void af_serial_request(af_serial_t *serial, af_core_t *core,
                   const af_platform_t *platform, af_serial_result_t *result);

// Base64 with the standard alphabet and padding. af_base64_decode decodes
// in place and returns false on anything else.
size_t af_base64_encode(const uint8_t *in, size_t len, char *out);
bool af_base64_decode(char *text, size_t len, size_t *out_len);

#endif
