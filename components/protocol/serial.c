// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

#include "serial.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PREFIX_LEN (sizeof(AF_SERIAL_PREFIX) - 1)

static const char alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

size_t af_base64_encode(const uint8_t *in, size_t len, char *out) {
    size_t o = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < len) {
            v |= (uint32_t)in[i + 1] << 8;
        }
        if (i + 2 < len) {
            v |= in[i + 2];
        }
        out[o++] = alphabet[v >> 18 & 63];
        out[o++] = alphabet[v >> 12 & 63];
        out[o++] = i + 1 < len ? alphabet[v >> 6 & 63] : '=';
        out[o++] = i + 2 < len ? alphabet[v & 63] : '=';
    }
    return o;
}

static int value(char c) {
    const char *p = c ? strchr(alphabet, c) : NULL;
    return p ? (int)(p - alphabet) : -1;
}

bool af_base64_decode(char *text, size_t len, size_t *out_len) {
    if (len % 4 != 0) {
        return false;
    }
    uint8_t *out = (uint8_t *)text;
    size_t o = 0;
    for (size_t i = 0; i < len; i += 4) {
        bool last = i + 4 == len;
        size_t pad = 0;
        if (last && text[i + 3] == '=') {
            pad = text[i + 2] == '=' ? 2 : 1;
        }
        uint32_t v = 0;
        for (size_t k = 0; k < 4; k++) {
            int d = k < 4 - pad ? value(text[i + k]) : 0;
            if (d < 0) {
                return false;
            }
            v = v << 6 | (uint32_t)d;
        }
        out[o++] = (uint8_t)(v >> 16);
        if (pad < 2) {
            out[o++] = (uint8_t)(v >> 8);
        }
        if (pad < 1) {
            out[o++] = (uint8_t)v;
        }
    }
    *out_len = o;
    return true;
}

bool af_serial_feed(af_serial_t *serial, uint8_t c) {
    if (c == '\n') {
        bool whole = !serial->too_long;
        if (whole && serial->len > 0 && serial->line[serial->len - 1] == '\r') {
            serial->len--;
        }
        if (!whole) {
            serial->len = 0;
        }
        serial->line[serial->len] = '\0';
        serial->too_long = false;
        return whole;
    }
    if (serial->too_long) {
        return false;
    }
    // Past AF_SERIAL_LINE_MAX bytes only the carriage return of a line end fits.
    if (serial->len > AF_SERIAL_LINE_MAX || (serial->len == AF_SERIAL_LINE_MAX && c != '\r')) {
        serial->too_long = true;
        serial->len = 0;
        return false;
    }
    serial->line[serial->len++] = (char)c;
    return false;
}

// Writes the response line for the message in msg, whose payload is len
// bytes at AF_HEADER_LEN.
static void respond(af_serial_result_t *res, uint16_t type, uint8_t *msg,
                    size_t len) {
    memset(msg, 0, AF_HEADER_LEN);
    af_put16(msg + AF_TYPE_OFFSET, type);
    af_put16(msg + AF_FLAGS_OFFSET, AF_HEADER_FLAG_RESPONSE);
    size_t n = AF_HEADER_LEN + len;
    res->reply = malloc(PREFIX_LEN + 4 * ((n + 2) / 3) + 2);
    if (!res->reply) {
        res->unsent = true;
        return;
    }
    memcpy(res->reply, AF_SERIAL_PREFIX, PREFIX_LEN);
    n = PREFIX_LEN + af_base64_encode(msg, n, res->reply + PREFIX_LEN);
    res->reply[n++] = '\n';
    res->reply[n] = '\0';
    res->reply_len = n;
}

void af_serial_request(af_serial_t *serial, af_core_t *core, const af_platform_t *pf,
                   af_serial_result_t *res) {
    memset(res, 0, sizeof(*res));
    size_t line_len = serial->len;
    serial->len = 0;
    if (line_len < PREFIX_LEN ||
        memcmp(serial->line, AF_SERIAL_PREFIX, PREFIX_LEN) != 0) {
        return;
    }
    size_t n;
    if (!af_base64_decode(serial->line + PREFIX_LEN, line_len - PREFIX_LEN, &n)) {
        snprintf(res->why, sizeof(res->why), "not base64");
        return;
    }
    const uint8_t *msg = (const uint8_t *)serial->line + PREFIX_LEN;
    if (n < AF_HEADER_LEN) {
        snprintf(res->why, sizeof(res->why), "shorter than the header");
        return;
    }
    uint16_t type = af_get16(msg + AF_TYPE_OFFSET);
    const uint8_t *p = msg + AF_HEADER_LEN;
    n -= AF_HEADER_LEN;
    static uint8_t out[AF_HEADER_LEN + AF_COMMAND_REPLY_MAX];
    if (type == AF_MSG_HELLO) {
        if (n != 0) {
            snprintf(res->why, sizeof(res->why), "HELLO with a payload");
            return;
        }
        static const uint8_t ns[AF_NONCE_LEN];
        size_t hello_len = af_hello_len(core);
        uint8_t *hello = malloc(AF_HEADER_LEN + hello_len);
        if (!hello) {
            res->unsent = true;
            return;
        }
        af_hello_payload(core, ns, AF_INTERFACE_SERIAL, hello + AF_HEADER_LEN);
        respond(res, AF_MSG_HELLO, hello, hello_len);
        free(hello);
        return;
    }
    if (type == AF_MSG_TARGET) {
        if (n != 0) {
            snprintf(res->why, sizeof(res->why), "TARGET with a payload");
            return;
        }
        size_t t = pf->get_target(pf->ctx, out + AF_HEADER_LEN);
        respond(res, AF_MSG_TARGET, out, t);
        return;
    }
    if (type != AF_MSG_AIRFROG_CMD) {
        snprintf(res->why, sizeof(res->why), "unsupported message type 0x%02x",
                 (unsigned)type);
        return;
    }
    if (n < AF_AIRFROG_CMD_HEAD) {
        snprintf(res->why, sizeof(res->why), "AIRFROG_CMD without a command");
        return;
    }
    uint16_t command = af_get16(p + AF_AIRFROG_CMD_COMMAND_OFFSET);
    if (command >= AF_CMD_OTA_BEGIN && command <= AF_CMD_OTA_CONFIRM) {
        res->result.close = true;
    } else {
        const af_caller_t caller = {.conn = serial,
                                    .interface = AF_INTERFACE_SERIAL};
        af_command(core, &caller, pf, p, n, out + AF_HEADER_LEN, &res->result);
    }
    if (res->result.close) {
        snprintf(res->why, sizeof(res->why),
                 "AIRFROG_CMD 0x%02x: unknown command, wrong length or no "
                 "install",
                 (unsigned)command);
        return;
    }
    res->command = command;
    uint8_t *reply = res->result.msg ? res->result.msg : out;
    if (res->result.error) {
        size_t e = af_error_payload(out + AF_HEADER_LEN, res->result.error,
                                    NULL);
        respond(res, AF_MSG_ERROR, out, e);
    } else {
        respond(res, AF_MSG_AIRFROG_CMD, reply, res->result.len);
    }
    free(res->result.msg);
    res->result.msg = NULL;
}
