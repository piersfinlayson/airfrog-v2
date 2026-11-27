// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

#include "relay.h"

#include <string.h>

#include "proto.h"

#define PB_TOKEN 4u
#define PB_CMD_ID 8u
#define PB_TRANSFER_LEN 12u
#define PB_DIR_IN 0x80u

#define STATUS_TOKEN 0u
#define STATUS_CODE 4u
#define STATUS_IN_PROGRESS 9u

#define RBCP_TOKEN 2u
#define RBCP_PROGRESS 4u
#define RBCP_COMPLETE 0x01u

#define ORICP_MAJOR 0u
#define ORICP_MINOR 1u

#define POLL_MS 1u

static bool rd(const af_bus_t *bus, uint8_t ptr, uint8_t *buf, size_t len) {
    if (bus->read(bus->ctx, ptr, buf, len)) {
        return true;
    }
    bus->recover(bus->ctx);
    return false;
}

static bool wr(const af_bus_t *bus, uint8_t ptr, const uint8_t *data,
               size_t len) {
    if (bus->write(bus->ctx, ptr, data, len)) {
        return true;
    }
    bus->recover(bus->ctx);
    return false;
}

af_identity_t af_identity(const af_bus_t *bus) {
    uint8_t id[AF_IDENTITY_LEN];
    if (!rd(bus, AF_PTR_IDENTITY, id, sizeof(id))) {
        return AF_IDENTITY_NONE;
    }
    return memcmp(id, "ORIC", 4) == 0 && id[4] == ORICP_MAJOR &&
                   id[5] == ORICP_MINOR
               ? AF_IDENTITY_MATCH
               : AF_IDENTITY_OTHER;
}

bool af_identify(const af_bus_t *bus) {
    return af_identity(bus) == AF_IDENTITY_MATCH;
}

int af_find(const af_bus_t *const *buses, int n, int first) {
    for (int i = 0; i < n; i++) {
        int b = (first + i) % n;
        if (af_identify(buses[b])) {
            return b;
        }
    }
    return -1;
}

af_relay_t af_relay_picoboot_reset(const af_bus_t *bus) {
    return wr(bus, AF_PTR_PB_RESET, NULL, 0) ? AF_RELAY_OK
                                                          : AF_RELAY_FAILED;
}

static af_relay_t transfer(const af_bus_t *bus, bool in, uint8_t *data,
                           size_t len) {
    for (size_t done = 0; done < len;) {
        if (bus->cancelled(bus->ctx)) {
            return AF_RELAY_CANCELLED;
        }
        size_t n = len - done;
        if (n > AF_DATA_CHUNK) {
            n = AF_DATA_CHUNK;
        }
        bool ok = in ? rd(bus, AF_PTR_PB_DATA, data + done, n)
                     : wr(bus, AF_PTR_PB_DATA, data + done, n);
        if (!ok) {
            return AF_RELAY_FAILED;
        }
        done += n;
    }
    return AF_RELAY_OK;
}

// Reads at ptr until a read succeeds. answered is when the firmware last
// answered.
static af_relay_t read_again(const af_bus_t *bus, uint8_t ptr, uint8_t *buf,
                             size_t len, int64_t *answered) {
    for (;;) {
        if (bus->cancelled(bus->ctx)) {
            return AF_RELAY_CANCELLED;
        }
        if (rd(bus, ptr, buf, len)) {
            *answered = bus->now_ms(bus->ctx);
            return AF_RELAY_OK;
        }
        if (bus->now_ms(bus->ctx) - *answered >= AF_SILENT_MS) {
            return AF_RELAY_FAILED;
        }
        bus->sleep_ms(bus->ctx, POLL_MS);
    }
}

static af_relay_t picoboot(const af_bus_t *bus, const uint8_t *req,
                           size_t len, uint8_t *reply, size_t *reply_len) {
    if (!wr(bus, AF_PTR_PB_COMMAND, req, AF_PICOBOOT_PACKET_LEN)) {
        return AF_RELAY_FAILED;
    }
    bool in = req[PB_CMD_ID] & PB_DIR_IN;
    size_t transfer_len = af_get32(req + PB_TRANSFER_LEN);
    uint8_t *status = reply;
    uint8_t *data = reply + AF_PICOBOOT_STATUS_LEN;
    if (!in) {
        // Writes from a copy so that the request stays unchanged.
        memcpy(data, req + AF_PICOBOOT_PACKET_LEN, len - AF_PICOBOOT_PACKET_LEN);
    }
    af_relay_t r = transfer(bus, in, data, transfer_len);
    if (r != AF_RELAY_OK) {
        return r;
    }
    int64_t answered = bus->now_ms(bus->ctx);
    for (;;) {
        r = read_again(bus, AF_PTR_PB_STATUS, status, AF_PICOBOOT_STATUS_LEN,
                       &answered);
        if (r != AF_RELAY_OK) {
            return r;
        }
        // The firmware's status contains the command's token from the first read
        // after the packet, so another token means the firmware discarded it.
        if (memcmp(status + STATUS_TOKEN, req + PB_TOKEN, 4) != 0) {
            return AF_RELAY_FAILED;
        }
        if (status[STATUS_IN_PROGRESS] == 0) {
            break;
        }
        bus->sleep_ms(bus->ctx, POLL_MS);
    }
    bool ok = af_get32(status + STATUS_CODE) == 0;
    *reply_len = AF_PICOBOOT_STATUS_LEN + (in && ok ? transfer_len : 0);
    return AF_RELAY_OK;
}

af_relay_t af_relay_picoboot(const af_bus_t *bus, const uint8_t *req,
                             size_t len, uint8_t *reply, size_t *reply_len) {
    *reply_len = 0;
    af_relay_t r = picoboot(bus, req, len, reply, reply_len);
    if (r != AF_RELAY_OK) {
        af_relay_picoboot_reset(bus);
    }
    return r;
}

// Polls the header until progress reads complete. With token 0 or more, the
// header's token must be token: the firmware increments it when the frame arrives,
// so any other token means the firmware discarded the frame.
static af_relay_t rbcp_wait(const af_bus_t *bus, int32_t token,
                            uint8_t *hdr) {
    int64_t answered = bus->now_ms(bus->ctx);
    for (;;) {
        af_relay_t r = read_again(bus, AF_PTR_RBCP, hdr, AF_RBCP_HEADER_LEN,
                                  &answered);
        if (r != AF_RELAY_OK) {
            return r;
        }
        if (token >= 0 && af_get16(hdr + RBCP_TOKEN) != token) {
            return AF_RELAY_FAILED;
        }
        if (hdr[RBCP_PROGRESS] == RBCP_COMPLETE) {
            return AF_RELAY_OK;
        }
        bus->sleep_ms(bus->ctx, POLL_MS);
    }
}

af_relay_t af_relay_rbcp(const af_bus_t *bus, const uint8_t *frame,
                         size_t frame_len, size_t data_len, uint8_t *reply,
                         size_t *reply_len) {
    *reply_len = 0;
    // The firmware discards a frame that arrives while it processes the last.
    af_relay_t r = rbcp_wait(bus, -1, reply);
    if (r != AF_RELAY_OK) {
        return r;
    }
    int32_t token = (uint16_t)(af_get16(reply + RBCP_TOKEN) + 1u);
    if (!wr(bus, AF_PTR_RBCP, frame, frame_len)) {
        return AF_RELAY_FAILED;
    }
    r = rbcp_wait(bus, token, reply);
    if (r != AF_RELAY_OK) {
        return r;
    }
    // The header and data don't change until the next frame.
    int64_t answered = bus->now_ms(bus->ctx);
    r = read_again(bus, AF_PTR_RBCP, reply, AF_RBCP_HEADER_LEN + data_len,
                   &answered);
    if (r == AF_RELAY_OK) {
        *reply_len = AF_RBCP_HEADER_LEN + data_len;
    }
    return r;
}
