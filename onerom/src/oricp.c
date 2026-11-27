// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

#include "oricp.h"

#include <string.h>

#include "request.h"

#define PTR_PB_COMMAND 0xE0u
#define PTR_PB_DATA 0xE1u
#define PTR_PB_STATUS 0xE2u
#define PTR_PB_RESET 0xE3u
#define PTR_PB_LAST 0xEFu
#define PTR_IDENTITY 0xF0u

#define PICOBOOT_MAGIC 0x431fd10bu
#define HEADER_END (AF_RECOVERY_REQUEST_ADDR + AF_RECOVERY_REQUEST_LEN)
#define IMAGE_END (AF_RECOVERY_IMAGE_ADDR + AF_RECOVERY_IMAGE_MAX)
#define PB_READ 0x84u
#define PB_WRITE 0x05u
#define PB_OK 0u
#define PB_UNKNOWN_CMD 1u
#define PB_INVALID_TRANSFER_LENGTH 3u
#define PB_INVALID_ADDRESS 4u
#define PB_UNKNOWN_ERROR 8u

#define STATUS_CODE 4u
#define STATUS_CMD 8u
#define STATUS_IN_PROGRESS 9u

#define RBCP_TOKEN 2u
#define RBCP_PROGRESS 4u
#define RBCP_RESPONSE 5u
#define RBCP_COMPLETE 0x01u
#define RBCP_OK 0x01u
#define RBCP_FAILED 0xFEu
#define RBCP_RESET 0xAAu

// ORICP 0.1.0, Normal mode, with the picoboot(x) device.
static const uint8_t IDENTITY[16] = {'O', 'R', 'I', 'C', 0, 1, 0, 0x02, ORICP_REGION, 0};

ORICP_RAM static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

ORICP_RAM static void put32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

void oricp_init(oricp_t *d, const oricp_ops_t *ops) {
    memset(d, 0, sizeof(*d));
    d->ops = ops;
    memcpy(d->identity, IDENTITY, sizeof(IDENTITY));
    d->rbcp[RBCP_PROGRESS] = RBCP_COMPLETE;
    d->rbcp[RBCP_RESPONSE] = RBCP_OK;
    d->last_ms = ops->now_ms(ops->ctx);
}

ORICP_RAM static bool in_progress(const oricp_t *d) {
    return d->status[STATUS_IN_PROGRESS] != 0;
}

void oricp_result_page(const uint8_t *page_was, uint32_t result, uint8_t *page) {
    memcpy(page, page_was, ORICP_PAGE);
    memset(page, 0, 4);
    page[AF_RECOVERY_REQUEST_RESULT_OFFSET] = (uint8_t)result;
    put32(page + (AF_RECOVERY_RESULT_ADDR - AF_RECOVERY_REQUEST_ADDR), result);
}

// The code is written before bInProgress clears, as oricp_poll() runs with the
// I2C events.
ORICP_RAM static void complete(oricp_t *d, uint32_t code) {
    d->left = 0;
    put32(d->status + STATUS_CODE, code);
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    d->status[STATUS_IN_PROGRESS] = 0;
}

// READ reads only the request header and the image.
ORICP_RAM static bool readable(uint32_t addr, uint32_t size) {
    if (addr >= AF_RECOVERY_REQUEST_ADDR && addr <= HEADER_END) {
        return size <= HEADER_END - addr;
    }
    return addr >= AF_RECOVERY_IMAGE_ADDR && addr <= IMAGE_END &&
           size <= IMAGE_END - addr;
}

ORICP_RAM static void command(oricp_t *d) {
    const uint8_t *p = d->buf;
    if (get32(p) != PICOBOOT_MAGIC || in_progress(d)) {
        return;
    }
    // Loops, not memset() and memcpy(), which are in flash.
    for (unsigned i = 0; i < sizeof(d->status); i++) {
        d->status[i] = i < 4 ? p[4 + i] : 0;
    }
    d->status[STATUS_CMD] = p[8];
    d->status[STATUS_IN_PROGRESS] = 1;
    d->started = true;
    uint32_t transfer = get32(p + 12);
    uint32_t addr = get32(p + 16);
    uint32_t size = get32(p + 20);
    d->addr = addr;
    d->out_len = 0;
    switch (p[8]) {
    case PB_READ:
        if (transfer != size) {
            complete(d, PB_INVALID_TRANSFER_LENGTH);
        } else if (!readable(addr, size)) {
            complete(d, PB_INVALID_ADDRESS);
        } else if (size == 0) {
            complete(d, PB_OK);
        } else {
            d->in = true;
            d->left = size;
        }
        break;
    case PB_WRITE:
        if (transfer != size) {
            complete(d, PB_INVALID_TRANSFER_LENGTH);
        } else if (addr != AF_RECOVERY_RESULT_ADDR || size != AF_RECOVERY_RESULT_LEN) {
            complete(d, PB_INVALID_ADDRESS);
        } else {
            d->in = false;
            d->left = size;
        }
        break;
    default:
        complete(d, PB_UNKNOWN_CMD);
        break;
    }
}

// An RBCP frame: every command fails, and RBCP_RESET changes nothing.
ORICP_RAM static void rbcp_frame(oricp_t *d) {
    if (d->buf[0] == RBCP_RESET && d->buf[1] == RBCP_RESET) {
        return;
    }
    d->rbcp[0] = d->buf[0];
    d->rbcp[1] = d->buf[1];
    uint16_t token = (uint16_t)(d->rbcp[RBCP_TOKEN] | d->rbcp[RBCP_TOKEN + 1] << 8) + 1u;
    d->rbcp[RBCP_TOKEN] = (uint8_t)token;
    d->rbcp[RBCP_TOKEN + 1] = (uint8_t)(token >> 8);
    d->rbcp[RBCP_RESPONSE] = RBCP_FAILED;
    d->rbcp[RBCP_PROGRESS] = RBCP_COMPLETE;
}

ORICP_RAM void oricp_receive(oricp_t *d, uint8_t byte) {
    d->last_ms = d->ops->now_ms(d->ops->ctx);
    if (!d->have_ptr) {
        d->have_ptr = true;
        d->ptr = byte;
        d->pos = 0;
        d->len = 0;
        d->overflow = false;
        return;
    }
    if (d->ptr == PTR_PB_DATA) {
        if (in_progress(d) && !d->in && d->left && !d->done) {
            d->out[d->out_len++] = byte;
            if (--d->left == 0) {
                d->result_ready = true;
            }
        }
    } else if (d->ptr == PTR_PB_COMMAND || d->ptr < PTR_PB_COMMAND) {
        if (d->len < sizeof(d->buf)) {
            d->buf[d->len++] = byte;
        } else {
            d->overflow = true;
        }
    }
}

ORICP_RAM uint8_t oricp_request(oricp_t *d) {
    d->last_ms = d->ops->now_ms(d->ops->ctx);
    uint8_t ptr = d->ptr;
    unsigned pos = d->pos++;
    if (ptr < PTR_PB_COMMAND) {
        return ptr + pos < ORICP_REGION ? d->rbcp[ptr + pos] : 0;
    }
    if (ptr == PTR_PB_DATA) {
        if (!in_progress(d) || !d->in || !d->left) {
            return 0;
        }
        uint8_t b = d->ops->read(d->ops->ctx, d->addr++);
        if (--d->left == 0) {
            complete(d, PB_OK);
        }
        return b;
    }
    if (ptr == PTR_PB_STATUS) {
        // A read returns the status as it was at its first byte.
        if (pos == 0) {
            for (unsigned i = 0; i < ORICP_STATUS_LEN; i++) {
                d->read_status[i] = d->status[i];
            }
            if (d->result_written && !d->read_status[STATUS_IN_PROGRESS]) {
                d->done = true;
            }
        }
        return pos < ORICP_STATUS_LEN ? d->read_status[pos] : 0;
    }
    if (ptr >= PTR_IDENTITY) {
        unsigned i = ptr - PTR_IDENTITY + pos;
        return i < sizeof(d->identity) ? d->identity[i] : 0;
    }
    return 0;
}

ORICP_RAM void oricp_finish(oricp_t *d) {
    d->last_ms = d->ops->now_ms(d->ops->ctx);
    if (d->have_ptr) {
        if (d->ptr == PTR_PB_COMMAND && d->len == ORICP_PACKET_LEN && !d->overflow) {
            command(d);
        } else if (d->ptr == PTR_PB_RESET) {
            if (!d->result_ready) {
                d->status[STATUS_IN_PROGRESS] = 0;
                d->left = 0;
            }
        } else if (d->ptr == 0 && d->len >= 2) {
            rbcp_frame(d);
        }
    }
    d->have_ptr = false;
    d->pos = 0;
    d->len = 0;
}

bool oricp_poll(oricp_t *d) {
    if (d->result_ready) {
        d->result_ready = false;
        d->result_written = d->ops->result(d->ops->ctx, get32(d->out));
        complete(d, d->result_written ? PB_OK : PB_UNKNOWN_ERROR);
    } else {
        // The I2C events update last_ms, so it is read before the time.
        uint32_t last = d->last_ms;
        uint32_t quiet = d->ops->now_ms(d->ops->ctx) - last;
        if (in_progress(d) && d->left && quiet >= ORICP_ABANDON_MS) {
            complete(d, PB_UNKNOWN_ERROR);
        }
        if (d->result_written && quiet >= ORICP_SILENT_MS) {
            d->done = true;
        }
    }
    return d->done;
}

uint32_t oricp_quiet(oricp_t *d, uint32_t device_ms) {
    if (d->result_ready || d->result_written) {
        return 0;
    }
    uint32_t last = d->last_ms;
    uint32_t now = d->ops->now_ms(d->ops->ctx);
    if (!d->started) {
        return now - device_ms >= ORICP_START_WAIT_MS ? AF_RECOVERY_ONEROM_NOT_READ : 0;
    }
    return now - last >= ORICP_SILENT_MS ? AF_RECOVERY_ONEROM_STOPPED : 0;
}
