// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

#include "recovery.h"

#include <string.h>

// A sample's class: the phase it belongs to, or IDLE with both lines high.
enum { IDLE, PHASE_A, PHASE_B, PHASE_C };

enum { WATCH, WAIT_B, HOLD, DONE };

_Static_assert(sizeof(RECOVERY_SEQUENCE) == RECOVERY_PHASES + 1,
               "RECOVERY_SEQUENCE has RECOVERY_PHASES phases");

recovery_reason_t recovery_reason(uint32_t word) {
    if ((word & RECOVERY_REASON_MASK) != RECOVERY_REASON_MAGIC) {
        return RECOVERY_REASON_NONE;
    }
    switch (word & ~RECOVERY_REASON_MASK) {
    case RECOVERY_REASON_PATTERN:
        return RECOVERY_REASON_PATTERN;
    case RECOVERY_REASON_BUTTON:
        return RECOVERY_REASON_BUTTON;
    default:
        return RECOVERY_REASON_NONE;
    }
}

uint32_t recovery_reason_word(recovery_reason_t reason) {
    return reason == RECOVERY_REASON_NONE ? 0 : RECOVERY_REASON_MAGIC | reason;
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

bool recovery_enabled(const uint8_t *sector) {
    return get32(sector) == RECOVERY_SECTOR_MAGIC && get32(sector + 4) != 0;
}

void recovery_pattern_init(recovery_pattern_t *p) {
    memset(p, 0, sizeof(*p));
    p->state = WATCH;
    p->first = true;
}

static uint8_t classify(bool j1_10, bool j1_8) {
    if (j1_10) {
        return j1_8 ? IDLE : PHASE_B;
    }
    return j1_8 ? PHASE_A : PHASE_C;
}

static bool matches(const recovery_pattern_t *p) {
    for (unsigned start = 0; start < RECOVERY_PHASES; start++) {
        unsigned i = 0;
        while (i < RECOVERY_PHASES &&
               p->phases[i] ==
                   PHASE_A + RECOVERY_SEQUENCE[(start + i) % RECOVERY_PHASES] - 'A') {
            i++;
        }
        if (i == RECOVERY_PHASES) {
            return true;
        }
    }
    return false;
}

// A run of samples has ended. It is a phase when it has a phase's class and
// length. Any other run ends the phases seen so far.
static void end_run(recovery_pattern_t *p) {
    if (p->first) {
        p->first = false;
        return;
    }
    if (p->cur == IDLE || p->run < RECOVERY_PHASE_MIN ||
        p->run > RECOVERY_PHASE_MAX) {
        p->count = 0;
        return;
    }
    if (p->count == RECOVERY_PHASES) {
        memmove(p->phases, p->phases + 1, RECOVERY_PHASES - 1);
        p->count--;
    }
    p->phases[p->count++] = p->cur;
    if (p->count == RECOVERY_PHASES && matches(p)) {
        p->state = WAIT_B;
        p->samples = 0;
    }
}

// Adds a sample to the runs. A class seen on one sample between two others is
// a line changing as it was sampled, and counts as part of the run before it.
static void add(recovery_pattern_t *p, uint8_t c) {
    if (c == p->cur) {
        p->run += p->pend_n;
        p->pend_n = 0;
    } else if (p->pend_n && c == p->pend) {
        end_run(p);
        p->cur = c;
        p->run = p->pend_n;
        p->pend_n = 0;
    } else {
        p->run += p->pend_n;
        p->pend = c;
        p->pend_n = 1;
        return;
    }
    // A run longer than any phase is counted only to RECOVERY_PHASE_MAX + 1,
    // so it can't wrap.
    if (p->run <= RECOVERY_PHASE_MAX) {
        p->run++;
    }
    if (p->run > RECOVERY_PHASE_MAX) {
        p->first = false;
        p->count = 0;
    }
}

recovery_step_t recovery_pattern_sample(recovery_pattern_t *p, bool j1_10,
                                        bool j1_8) {
    uint8_t c = classify(j1_10, j1_8);
    uint8_t prev = p->prev;
    p->prev = c;
    p->samples++;
    switch (p->state) {
    case WATCH:
        if (p->samples == 1) {
            p->cur = c;
            p->run = 1;
        } else {
            add(p, c);
        }
        if (p->state == WATCH && p->samples >= RECOVERY_WATCH_SAMPLES) {
            p->state = DONE;
            return RECOVERY_STEP_NONE;
        }
        return RECOVERY_STEP_SAMPLE;
    case WAIT_B:
        // A line changing as it was sampled never reads as B, so the first B
        // sample after another class starts a B phase.
        if (c == PHASE_B && prev != PHASE_B) {
            p->state = HOLD;
            p->samples = 0;
            return RECOVERY_STEP_HOLD;
        }
        if (p->samples >= RECOVERY_WAIT_B_SAMPLES) {
            p->state = DONE;
            return RECOVERY_STEP_NONE;
        }
        return RECOVERY_STEP_SAMPLE;
    case HOLD:
        if (j1_8 || p->samples >= RECOVERY_ACK_SAMPLES) {
            p->released = j1_8;
            p->state = DONE;
            return RECOVERY_STEP_ACKNOWLEDGED;
        }
        return RECOVERY_STEP_SAMPLE;
    default:
        return RECOVERY_STEP_NONE;
    }
}

recovery_button_t recovery_button(bool pressed, uint32_t held_ms) {
    if (!pressed) {
        return RECOVERY_BUTTON_RELEASED;
    }
    return held_ms >= RECOVERY_HOLD_MS ? RECOVERY_BUTTON_HELD
                                       : RECOVERY_BUTTON_WAIT;
}

bool recovery_press(recovery_press_t *p, bool pressed, uint32_t ms) {
    if (!pressed) {
        p->released = true;
        p->counted = false;
        p->held_ms = 0;
        return false;
    }
    if (!p->released || p->counted) {
        return false;
    }
    p->held_ms += ms;
    p->counted = p->held_ms >= RECOVERY_AP_HOLD_MS;
    return p->counted;
}

static bool blink(uint32_t ms, uint32_t half_ms) {
    return (ms / half_ms) % 2 == 1;
}

static void erase_settings(const recovery_io_t *io) {
    uint32_t start = io->now_ms(io->ctx);
    bool erasing = true;
    for (;;) {
        uint32_t ms = io->now_ms(io->ctx) - start;
        if (!erasing && ms >= RECOVERY_ERASE_BLINK_MS) {
            break;
        }
        io->status_led(io->ctx, blink(ms, RECOVERY_FAST_BLINK_MS));
        io->feed_watchdog(io->ctx);
        if (erasing) {
            erasing = io->erase_block(io->ctx);
        } else {
            io->sleep_ms(io->ctx, RECOVERY_BUTTON_POLL_MS);
        }
    }
    io->status_led(io->ctx, true);
}

recovery_boot_t recovery_hook(const recovery_io_t *io) {
    io->status_led(io->ctx, true);
    uint8_t sector[RECOVERY_SECTOR_LEN];
    bool enabled = io->read_sector(io->ctx, sector) && recovery_enabled(sector);
    if (enabled && (!io->line(io->ctx, RECOVERY_J1_10) ||
                    !io->line(io->ctx, RECOVERY_J1_8))) {
        recovery_pattern_t p;
        recovery_pattern_init(&p);
        io->start_samples(io->ctx);
        for (;;) {
            bool j1_10 = io->line(io->ctx, RECOVERY_J1_10);
            bool j1_8 = io->line(io->ctx, RECOVERY_J1_8);
            recovery_step_t step = recovery_pattern_sample(&p, j1_10, j1_8);
            if (step == RECOVERY_STEP_HOLD) {
                io->hold_j1_10(io->ctx, true);
            } else if (step == RECOVERY_STEP_ACKNOWLEDGED) {
                io->hold_j1_10(io->ctx, false);
                io->record(io->ctx, RECOVERY_REASON_PATTERN);
                return RECOVERY_BOOT_FACTORY;
            } else if (step == RECOVERY_STEP_NONE) {
                break;
            }
            io->wait_sample(io->ctx);
        }
    }
    if (io->button(io->ctx)) {
        for (uint32_t ms = 0;; ms += RECOVERY_BUTTON_POLL_MS) {
            io->feed_watchdog(io->ctx);
            recovery_button_t b = recovery_button(io->button(io->ctx), ms);
            if (b == RECOVERY_BUTTON_RELEASED) {
                io->status_led(io->ctx, true);
                io->record(io->ctx, RECOVERY_REASON_BUTTON);
                return RECOVERY_BOOT_NORMAL;
            }
            if (b == RECOVERY_BUTTON_HELD) {
                erase_settings(io);
                break;
            }
            io->status_led(io->ctx, blink(ms, RECOVERY_SLOW_BLINK_MS));
            io->sleep_ms(io->ctx, RECOVERY_BUTTON_POLL_MS);
        }
    }
    io->record(io->ctx, RECOVERY_REASON_NONE);
    return RECOVERY_BOOT_NORMAL;
}
