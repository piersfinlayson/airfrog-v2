// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

#include "request.h"

#include <stdio.h>
#include <string.h>

#include "airfrog_image.h"
#include "proto.h"

#define PICOBOOT_MAGIC 0x431fd10bu
#define PB_READ 0x84u
#define PB_WRITE 0x05u
#define PB_ARGS_LEN 8u

#define STATUS_NONE 0xFFFFFFFFu

#define OTA_SEQ 0u
#define OTA_LABEL 4u
#define OTA_LABEL_LEN 20u
#define OTA_STATE 24u
#define OTA_CRC 28u
#define OTA_VALID 2u
#define OTA_INVALID 3u
#define OTA_ABORTED 4u

typedef struct run {
    // The bus the device was found on, and the same bus cancelled at the
    // deadline.
    const af_bus_t *found;
    af_bus_t timed;
    const af_bus_t *bus;
    int64_t deadline;
    bool timed_out;
    const request_flash_t *flash;
    uint32_t token;
    // The last failed READ's or WRITE's status code, or STATUS_NONE when the
    // transfer failed.
    uint32_t status;
    uint8_t packet[AF_PICOBOOT_PACKET_LEN + AF_RECOVERY_RESULT_LEN];
    uint8_t reply[AF_PICOBOOT_STATUS_LEN + REQUEST_CHUNK];
} run_t;

static run_t r;

// The found bus is cancelled, or the deadline has passed.
static bool timed_out(void *ctx) {
    return r.found->cancelled(ctx) || r.found->now_ms(ctx) >= r.deadline;
}

static void log_line(const char *fmt, unsigned long a) {
    char line[80];
    snprintf(line, sizeof(line), fmt, a);
    r.flash->log(r.flash->ctx, line);
}

// PICOBOOT's status codes, with the names in RP2350 datasheet section 5.6.4.
static const char *const STATUS_NAMES[] = {
    "OK",
    "UNKNOWN_CMD",
    "INVALID_CMD_LENGTH",
    "INVALID_TRANSFER_LENGTH",
    "INVALID_ADDRESS",
    "BAD_ALIGNMENT",
    "INTERLEAVED_WRITE",
    "REBOOTING",
    "UNKNOWN_ERROR",
    "INVALID_STATE",
    "NOT_PERMITTED",
    "INVALID_ARG",
    "BUFFER_TOO_SMALL",
    "PRECONDITION_NOT_MET",
    "MODIFIED_DATA",
    "INVALID_DATA",
    "NOT_FOUND",
    "UNSUPPORTED_MODIFICATION",
};

static void log_status(void) {
    if (r.timed_out) {
        log_line("Request took longer than %lu s", REQUEST_DEADLINE_MS / 1000);
    } else if (r.status == STATUS_NONE) {
        r.flash->log(r.flash->ctx, "I2C device not responding");
    } else if (r.status < sizeof(STATUS_NAMES) / sizeof(STATUS_NAMES[0])) {
        char line[80];
        snprintf(line, sizeof(line), "PICOBOOT command failed: %s", STATUS_NAMES[r.status]);
        r.flash->log(r.flash->ctx, line);
    } else {
        log_line("PICOBOOT command failed: unknown status code %lu", r.status);
    }
}

// Runs a READ or WRITE, repeated after a failed transaction or a status that
// isn't OK. A READ's data is at r.reply + AF_PICOBOOT_STATUS_LEN.
static bool picoboot(uint8_t cmd, uint32_t addr, uint32_t len,
                     const uint8_t *out) {
    for (int attempt = 0; attempt <= REQUEST_RETRIES; attempt++) {
        memset(r.packet, 0, AF_PICOBOOT_PACKET_LEN);
        af_put32(r.packet, PICOBOOT_MAGIC);
        af_put32(r.packet + 4, ++r.token);
        r.packet[8] = cmd;
        r.packet[9] = PB_ARGS_LEN;
        af_put32(r.packet + 12, len);
        af_put32(r.packet + 16, addr);
        af_put32(r.packet + 20, len);
        size_t packet_len = AF_PICOBOOT_PACKET_LEN;
        if (out) {
            memcpy(r.packet + AF_PICOBOOT_PACKET_LEN, out, len);
            packet_len += len;
        }
        size_t reply_len;
        r.status = STATUS_NONE;
        af_relay_t relay = af_relay_picoboot(r.bus, r.packet, packet_len, r.reply, &reply_len);
        if (relay == AF_RELAY_CANCELLED) {
            r.timed_out = true;
            return false;
        }
        if (relay == AF_RELAY_OK) {
            r.status = af_get32(r.reply + 4);
            if (r.status == 0) {
                return true;
            }
        }
        af_relay_picoboot_reset(r.bus);
    }
    return false;
}

static bool zero(const uint8_t *p, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (p[i] != 0) {
            return false;
        }
    }
    return true;
}

// Whether a header with the magic is valid.
static bool header_valid(const uint8_t *h) {
    uint8_t action = h[AF_RECOVERY_REQUEST_ACTION_OFFSET];
    if (h[AF_RECOVERY_REQUEST_VERSION_OFFSET] != AF_RECOVERY_REQUEST_VERSION ||
        h[AF_RECOVERY_REQUEST_ZERO_OFFSET] != 0 ||
        (action != REQUEST_REINSTALL && action != REQUEST_ERASE_SETTINGS) ||
        !zero(h + AF_RECOVERY_REQUEST_RESERVED_OFFSET,
              AF_RECOVERY_REQUEST_LEN - AF_RECOVERY_REQUEST_RESERVED_OFFSET)) {
        return false;
    }
    return action == REQUEST_REINSTALL ||
           zero(h + AF_RECOVERY_REQUEST_IMAGE_SIZE_OFFSET,
                AF_RECOVERY_REQUEST_RESULT_ADDR_OFFSET - AF_RECOVERY_REQUEST_IMAGE_SIZE_OFFSET);
}

static request_result_t reinstall(const uint8_t *header, uint16_t model) {
    af_sha256_t hash;
    af_sha256_init(&hash);
    uint32_t size = af_get32(header + AF_RECOVERY_REQUEST_IMAGE_SIZE_OFFSET);
    if (size == 0 || size > AF_RECOVERY_IMAGE_MAX) {
        char line[80];
        snprintf(line, sizeof(line), "Image size not in 1-%lu: %lu",
                 (unsigned long)AF_RECOVERY_IMAGE_MAX, (unsigned long)size);
        r.flash->log(r.flash->ctx, line);
        return size == 0 ? REQUEST_INVALID_FIRMWARE : REQUEST_TOO_LARGE;
    }
    if (size < AF_IMAGE_MODEL_OFFSET + 2) {
        r.flash->log(r.flash->ctx, "Image too short to contain an Airfrog model");
        return REQUEST_INVALID_FIRMWARE;
    }
    uint32_t slot_size;
    int slot = r.flash->choose(r.flash->ctx, &slot_size);
    if (size > slot_size) {
        log_line("Image larger than the firmware partition: %lu bytes", size);
        return REQUEST_TOO_LARGE;
    }
    // The model is checked in the first READ, before the slot is erased and
    // before ESP-IDF's verification, which fails another model's image on its
    // chip.
    _Static_assert(AF_IMAGE_MODEL_OFFSET + 2 <= REQUEST_CHUNK, "the first READ contains the model");
    for (uint32_t done = 0; done < size;) {
        uint32_t n = size - done < REQUEST_CHUNK ? size - done : REQUEST_CHUNK;
        if (!picoboot(PB_READ, AF_RECOVERY_IMAGE_ADDR + done, n, NULL)) {
            log_line("Image read failed at offset %lu", done);
            log_status();
            return REQUEST_ONEROM_UNREADABLE;
        }
        const uint8_t *data = r.reply + AF_PICOBOOT_STATUS_LEN;
        if (done == 0) {
            uint16_t image_model = af_get16(data + AF_IMAGE_MODEL_OFFSET);
            if (image_model != model) {
                log_line("Airfrog model mismatch: image model %lu", image_model);
                return REQUEST_WRONG_MODEL;
            }
            log_line("Erasing firmware partition ota_%lu", (unsigned long)slot);
            if (!r.flash->erase_slot(r.flash->ctx)) {
                log_line("Firmware partition erase failed: ota_%lu", (unsigned long)slot);
                return REQUEST_ERASE_FAILED;
            }
        }
        if (!r.flash->write(r.flash->ctx, done, data, n)) {
            log_line("Flash write failed at offset %lu", done);
            return REQUEST_WRITE_FAILED;
        }
        af_sha256_update(&hash, data, n);
        done += n;
    }
    uint8_t sha256[AF_SHA256_LEN];
    af_sha256_final(&hash, sha256);
    if (memcmp(sha256, header + AF_RECOVERY_REQUEST_IMAGE_SHA256_OFFSET, AF_SHA256_LEN) != 0) {
        r.flash->log(r.flash->ctx, "Image SHA-256 mismatch");
        return REQUEST_SHA256_MISMATCH;
    }
    if (!r.flash->verify(r.flash->ctx)) {
        r.flash->log(r.flash->ctx, "Image verification failed");
        return REQUEST_INVALID_FIRMWARE;
    }
    if (!r.flash->select(r.flash->ctx)) {
        r.flash->log(r.flash->ctx, "otadata write failed");
        return REQUEST_WRITE_FAILED;
    }
    return REQUEST_DONE;
}

request_outcome_t request_run(const af_bus_t *const *buses, int n,
                              const request_flash_t *flash, uint16_t model,
                              request_result_t *result) {
    memset(&r, 0, sizeof(r));
    r.flash = flash;
    int64_t start = buses[0]->now_ms(buses[0]->ctx);
    int found;
    while ((found = af_find(buses, n, 0)) < 0) {
        if (buses[0]->now_ms(buses[0]->ctx) - start >= REQUEST_FIND_MS) {
            flash->log(flash->ctx, "Target I2C device not found");
            return REQUEST_NOT_FOUND;
        }
        buses[0]->sleep_ms(buses[0]->ctx, REQUEST_FIND_POLL_MS);
    }
    r.found = buses[found];
    r.timed = *r.found;
    r.timed.cancelled = timed_out;
    r.bus = &r.timed;
    r.deadline = r.found->now_ms(r.found->ctx) + REQUEST_DEADLINE_MS;

    request_result_t res = REQUEST_ONEROM_UNREADABLE;
    // Without a valid header, the result goes to One ROM's result address.
    uint8_t header[AF_RECOVERY_REQUEST_LEN] = {0};
    af_put32(header + AF_RECOVERY_REQUEST_RESULT_ADDR_OFFSET, AF_RECOVERY_RESULT_ADDR);
    if (!picoboot(PB_READ, AF_RECOVERY_REQUEST_ADDR, AF_RECOVERY_REQUEST_LEN, NULL)) {
        flash->log(flash->ctx, "Request read failed");
        log_status();
    } else {
        memcpy(header, r.reply + AF_PICOBOOT_STATUS_LEN, sizeof(header));
        if (memcmp(header, AF_RECOVERY_REQUEST_MAGIC, 4) != 0) {
            flash->log(flash->ctx, "Request not found");
            return REQUEST_NONE;
        }
        if (!header_valid(header)) {
            flash->log(flash->ctx, "Request header not valid");
            res = REQUEST_HEADER_INVALID;
            af_put32(header + AF_RECOVERY_REQUEST_RESULT_ADDR_OFFSET, AF_RECOVERY_RESULT_ADDR);
        } else if (header[AF_RECOVERY_REQUEST_ACTION_OFFSET] == REQUEST_ERASE_SETTINGS) {
            flash->log(flash->ctx, "Erasing settings");
            flash->action_started(flash->ctx);
            if (flash->erase_settings(flash->ctx)) {
                res = REQUEST_DONE;
            } else {
                flash->log(flash->ctx, "Settings erase failed");
                res = REQUEST_ERASE_FAILED;
            }
        } else {
            flash->log(flash->ctx, "Reinstalling firmware");
            flash->action_started(flash->ctx);
            res = reinstall(header, model);
        }
    }
    *result = res;
    if (res == REQUEST_DONE) {
        flash->log(flash->ctx, "Recovery complete");
    } else {
        log_line("Recovery failed: error code %lu", res);
    }
    uint8_t word[AF_RECOVERY_RESULT_LEN];
    af_put32(word, res);
    r.timed_out = false;
    r.deadline = r.found->now_ms(r.found->ctx) + REQUEST_RESULT_MS;
    if (!picoboot(PB_WRITE, af_get32(header + AF_RECOVERY_REQUEST_RESULT_ADDR_OFFSET),
                  sizeof(word), word)) {
        flash->log(flash->ctx, "Result write failed");
        log_status();
        return REQUEST_RESULT_UNWRITTEN;
    }
    return REQUEST_RAN;
}

static uint32_t crc32_le(const uint8_t *p, size_t len) {
    uint32_t crc = 0;
    while (len--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

// As ESP-IDF's bootloader_common_ota_select_valid(): a slot rolled back from
// is INVALID or ABORTED.
static bool entry_valid(const uint8_t *e) {
    uint32_t seq = af_get32(e + OTA_SEQ);
    uint32_t state = af_get32(e + OTA_STATE);
    return seq != 0xFFFFFFFFu && state != OTA_INVALID && state != OTA_ABORTED &&
           af_get32(e + OTA_CRC) == crc32_le(e + OTA_SEQ, 4);
}

// The entry with the highest valid sequence number, or -1.
static int active_entry(const uint8_t *entries[2]) {
    bool v0 = entry_valid(entries[0]);
    bool v1 = entry_valid(entries[1]);
    if (v0 && v1) {
        return af_get32(entries[0]) > af_get32(entries[1]) ? 0 : 1;
    }
    return v0 ? 0 : v1 ? 1 : -1;
}

int request_selected_slot(const uint8_t *entries[2]) {
    int active = active_entry(entries);
    if (active < 0) {
        return -1;
    }
    return (int)((af_get32(entries[active]) - 1) % REQUEST_OTA_SLOTS);
}

int request_install_slot(int selected, const bool valid[REQUEST_OTA_SLOTS]) {
    if (selected < 0) {
        return valid[0] && !valid[1] ? 1 : 0;
    }
    return valid[selected] ? selected ^ 1 : selected;
}

int request_otadata_entry(const uint8_t *entries[2], int slot,
                          uint8_t entry[REQUEST_OTADATA_ENTRY]) {
    int active = active_entry(entries);
    uint32_t seq = (uint32_t)slot + 1;
    int sector = 0;
    if (active >= 0) {
        uint32_t old = af_get32(entries[active]);
        while (seq <= old) {
            seq += REQUEST_OTA_SLOTS;
        }
        sector = active ^ 1;
    }
    memset(entry, 0xFF, REQUEST_OTADATA_ENTRY);
    af_put32(entry + OTA_SEQ, seq);
    af_put32(entry + OTA_STATE, OTA_VALID);
    af_put32(entry + OTA_CRC, crc32_le(entry + OTA_SEQ, 4));
    return sector;
}
