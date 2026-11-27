// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

#include "model.h"

#include <string.h>

#include "proto.h"

static const uint8_t identity[16] = {'O', 'R', 'I', 'C', 0, 1, 0, 2, 64, 0};

void model_init(model_t *m) {
    memset(m, 0, sizeof(*m));
    m->present = true;
    m->fail_from = -1;
    m->fail_count = -1;
    m->hold_from = -1;
    m->hold_ms = 3400;
    memcpy(m->identity, identity, sizeof(m->identity));
    m->hdr[4] = 0x01;
    m->hdr[5] = 0x01;
    for (size_t i = 0; i < MODEL_MEM; i++) {
        m->mem[i] = (uint8_t)i;
    }
}

static bool transaction(model_t *m) {
    int n = (int)m->transactions++;
    if (m->hold_from >= 0 && n >= m->hold_from) {
        m->held = true;
        m->hold_from = -1;
    }
    if (m->held) {
        m->now += m->hold_ms;
        return false;
    }
    bool failing = m->fail_from >= 0 && n >= m->fail_from &&
                   (m->fail_count < 0 || n < m->fail_from + m->fail_count);
    return m->present && !failing;
}

static void pb_complete(model_t *m, uint32_t code) {
    af_put32(m->status + 4, code);
    m->status[9] = 0;
    m->xfer_left = 0;
}

static void pb_command(model_t *m, const uint8_t *p) {
    memcpy(m->cmd, p, 32);
    memset(m->status, 0, sizeof(m->status));
    memcpy(m->status, p + 4, 4);
    m->status[8] = p[8];
    m->status[9] = 1;
    m->addr = af_get32(p + 16);
    uint32_t len = af_get32(p + 12);
    m->xfer_in = p[8] & 0x80;
    m->xfer_left = 0;
    m->polls_left = m->busy_polls;
    switch (p[8]) {
    case PB_READ:
    case PB_WRITE:
        if (m->addr + len > MODEL_MEM) {
            pb_complete(m, PB_INVALID_ADDRESS);
        } else {
            m->xfer_left = len;
            if (len == 0) {
                pb_complete(m, PB_OK);
            }
        }
        break;
    case PB_REBOOT2:
        pb_complete(m, PB_OK);
        break;
    case PB_FLASH_ERASE:
        if (m->addr + af_get32(p + 20) > MODEL_MEM) {
            pb_complete(m, PB_INVALID_ADDRESS);
        } else {
            memset(m->mem + m->addr, 0xFF, af_get32(p + 20));
        }
        break;
    default:
        pb_complete(m, PB_UNKNOWN_CMD);
        break;
    }
}

static bool model_write(void *ctx, uint8_t ptr, const uint8_t *data,
                        size_t len) {
    model_t *m = ctx;
    if (!transaction(m)) {
        return false;
    }
    m->ptr = ptr;
    if (ptr == AF_PTR_RBCP && len >= 2) {
        m->rbcp_frames++;
        if (m->hdr[4] != 0x01 || m->discard_frames > 0) {
            if (m->discard_frames > 0) {
                m->discard_frames--;
            }
            return true;
        }
        m->hdr[4] = 0xFE;
        af_put16(m->hdr + 2, (uint16_t)(af_get16(m->hdr + 2) + 1 + m->token_skip));
        m->hdr[0] = data[0];
        m->hdr[1] = data[1];
        m->rbcp_ok = data[0] == 0 && data[1] == 0 && len == 2;
        m->rbcp_polls_left = m->busy_polls;
    } else if (ptr == AF_PTR_PB_COMMAND && len == 32 && m->status[9] == 0) {
        pb_command(m, data);
    } else if (ptr == AF_PTR_PB_DATA) {
        if (len > m->longest_data) {
            m->longest_data = len;
        }
        for (size_t i = 0; i < len && !m->xfer_in && m->xfer_left; i++) {
            m->mem[m->addr++] = data[i];
            if (--m->xfer_left == 0) {
                pb_complete(m, PB_OK);
            }
        }
    } else if (ptr == AF_PTR_PB_RESET) {
        m->resets++;
        m->xfer_left = 0;
        m->status[9] = 0;
    }
    return true;
}

static bool model_read(void *ctx, uint8_t ptr, uint8_t *buf, size_t len) {
    model_t *m = ctx;
    if (!transaction(m)) {
        return false;
    }
    m->ptr = ptr;
    memset(buf, 0, len);
    if (ptr < AF_PTR_PB_COMMAND) {
        if (m->hdr[4] == 0xFE) {
            if (m->rbcp_polls_left > 0) {
                m->rbcp_polls_left--;
            } else {
                m->hdr[5] = m->rbcp_ok ? 0x01 : 0xFE;
                m->hdr[4] = 0x01;
            }
        }
        for (size_t i = 0; i < len && ptr + i < 64; i++) {
            if (ptr + i < 8) {
                buf[i] = m->hdr[ptr + i];
            } else {
                buf[i] = (uint8_t)(0xA0 + ptr + i);
            }
        }
    } else if (ptr == AF_PTR_PB_DATA) {
        if (len > m->longest_data) {
            m->longest_data = len;
        }
        for (size_t i = 0; i < len && m->xfer_in && m->xfer_left; i++) {
            buf[i] = m->mem[m->addr++];
            if (--m->xfer_left == 0) {
                pb_complete(m, PB_OK);
            }
        }
    } else if (ptr == AF_PTR_PB_STATUS) {
        if (m->status[9] && m->xfer_left == 0) {
            if (m->polls_left > 0) {
                m->polls_left--;
            } else {
                pb_complete(m, PB_OK);
            }
        }
        if (m->cancel_at_poll) {
            m->cancelled = true;
        }
        memcpy(buf, m->status, len < 16 ? len : 16);
    } else if (ptr >= AF_PTR_IDENTITY) {
        for (size_t i = 0; i < len && ptr - AF_PTR_IDENTITY + i < 16; i++) {
            buf[i] = m->identity[ptr - AF_PTR_IDENTITY + i];
        }
    }
    return true;
}

static void model_recover(void *ctx) {
    model_t *m = ctx;
    m->held = false;
    m->recoveries++;
}

static bool absent_write(void *ctx, uint8_t ptr, const uint8_t *data,
                         size_t len) {
    (void)ptr;
    (void)data;
    (void)len;
    ((model_t *)ctx)->transactions++;
    return false;
}

static bool absent_read(void *ctx, uint8_t ptr, uint8_t *buf, size_t len) {
    (void)ptr;
    (void)buf;
    (void)len;
    ((model_t *)ctx)->transactions++;
    return false;
}

static int64_t model_now(void *ctx) {
    return ((model_t *)ctx)->now;
}

static void model_sleep(void *ctx, uint32_t ms) {
    ((model_t *)ctx)->now += ms;
}

static bool model_cancelled(void *ctx) {
    return ((model_t *)ctx)->cancelled;
}

void model_bus(model_t *m, af_bus_t *bus, bool swapped) {
    bus->ctx = m;
    bus->write = swapped ? absent_write : model_write;
    bus->read = swapped ? absent_read : model_read;
    bus->recover = model_recover;
    bus->now_ms = model_now;
    bus->sleep_ms = model_sleep;
    bus->cancelled = model_cancelled;
}

void model_packet(uint8_t *p, uint32_t token, uint8_t cmd, uint32_t addr,
                  uint32_t transfer_len, uint32_t arg2) {
    memset(p, 0, 32);
    af_put32(p, 0x431fd10b);
    af_put32(p + 4, token);
    p[8] = cmd;
    p[9] = 8;
    af_put32(p + 12, transfer_len);
    af_put32(p + 16, addr);
    af_put32(p + 20, arg2);
}
