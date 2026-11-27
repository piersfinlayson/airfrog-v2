// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// PICOBOOT commands and RBCP frames over One ROM's I2C device, ORICP
// (plugins/system/usb/I2C-PROTOCOL.md in One ROM's repository).

#ifndef AF_RELAY_H
#define AF_RELAY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AF_I2C_ADDRESS 0x4Fu

#define AF_PTR_RBCP 0x00u
#define AF_PTR_PB_COMMAND 0xE0u
#define AF_PTR_PB_DATA 0xE1u
#define AF_PTR_PB_STATUS 0xE2u
#define AF_PTR_PB_RESET 0xE3u
#define AF_PTR_IDENTITY 0xF0u

#define AF_IDENTITY_LEN 16u

// The longest data transaction at 0xE1.
#define AF_DATA_CHUNK 256u

// A request fails when the firmware holds SCL or doesn't answer for AF_SILENT_MS.
// Reads of the command status and the RBCP response are repeated until then.
// Other transactions aren't, because a failed one may have transferred some
// of its bytes. A command may stay in progress for any time while the firmware
// answers.
#define AF_SILENT_MS 3000

// One I2C transaction each. write sends the register pointer then len bytes,
// with len 0 sending only the pointer. read sends the pointer, a repeated
// start and reads len bytes. Each returns false when the transaction fails.
// recover resets the I2C controller and clocks SCL until the firmware releases
// SDA. It is called after every failed transaction.
typedef struct af_bus {
    void *ctx;
    bool (*write)(void *ctx, uint8_t ptr, const uint8_t *data, size_t len);
    bool (*read)(void *ctx, uint8_t ptr, uint8_t *buf, size_t len);
    void (*recover)(void *ctx);
    int64_t (*now_ms)(void *ctx);
    void (*sleep_ms)(void *ctx, uint32_t ms);
    // True when the request is to be stopped: the client has gone or the
    // request's timeout has passed.
    bool (*cancelled)(void *ctx);
} af_bus_t;

typedef enum af_relay {
    AF_RELAY_OK,
    // The firmware held SCL or stopped answering.
    AF_RELAY_FAILED,
    AF_RELAY_CANCELLED,
} af_relay_t;

typedef enum af_identity {
    // The magic and ORICP 0.1.
    AF_IDENTITY_MATCH,
    AF_IDENTITY_NONE,
    // A device answered with another identity.
    AF_IDENTITY_OTHER,
} af_identity_t;

af_identity_t af_identity(const af_bus_t *bus);

// Whether af_identity() is AF_IDENTITY_MATCH.
bool af_identify(const af_bus_t *bus);

// Returns which of n buses the firmware answers on, trying first first, or -1.
int af_find(const af_bus_t *const *buses, int n, int first);

// Runs a PICOBOOT command: the command packet then any OUT data.
// Writes the reply payload, command status then any IN data, to reply, which
// holds AF_PICOBOOT_STATUS_LEN + AF_MAX_TRANSFER bytes. Resets the PICOBOOT
// interface unless the result is AF_RELAY_OK.
af_relay_t af_relay_picoboot(const af_bus_t *bus, const uint8_t *req,
                             size_t len, uint8_t *reply, size_t *reply_len);

af_relay_t af_relay_picoboot_reset(const af_bus_t *bus);

// Runs an RBCP frame and reads data_len bytes of response data. Writes the
// reply payload, header then response data, to reply, which holds
// AF_RBCP_HEADER_LEN + data_len bytes.
af_relay_t af_relay_rbcp(const af_bus_t *bus, const uint8_t *frame,
                         size_t frame_len, size_t data_len, uint8_t *reply,
                         size_t *reply_len);

#endif
