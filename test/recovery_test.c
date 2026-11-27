// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Host tests of components/recovery's bootloader hook, against a model of a
// target sending the pattern (docs/recovery-protocol.md) on a fake clock.

#include <stdlib.h>
#include <string.h>

#include "check.h"
#include "recovery.h"

int failures;
int checks;
const char *current;

enum { A, B, C, I };

static const int SEQUENCE[8] = {A, B, C, B, A, C, A, B};

// The target, from start_us, sends phases from sequence[] beginning at pos,
// each lasting phase_us. It reads J1-10 0.5 ms into each B phase and stops
// on an acknowledgement.
typedef struct target {
    bool running;
    int64_t start_us;
    int64_t phase_us;
    int pos;
    const int *sequence;
    int len;
    bool reads_ack;
    // A line rising is seen this much later than one falling.
    int64_t rise_lag_us;
    bool acked;
    int64_t acked_at;
    int64_t checked_to;
} target_t;

typedef struct fake {
    target_t t;
    int64_t now;
    bool sector_present;
    uint8_t sector[RECOVERY_SECTOR_LEN];
    // A line held low throughout, or -1.
    int held_line;
    // When Airfrog pulled J1-10 low and released it, or -1.
    int64_t hold_at;
    int64_t release_at;
    int holds;
    // The button is pressed until this time, in µs. 0 for never pressed.
    int64_t button_until;
    int64_t last_feed;
    int64_t longest_unfed;
    int feeds;
    int erases;
    int records;
    recovery_reason_t reason;
    int line_reads;
    int samples;
} fake_t;

static fake_t f;

static int phase_at(const target_t *t, int64_t at, int64_t *phase_start) {
    int64_t n = (at - t->start_us) / t->phase_us;
    if (phase_start) {
        *phase_start = t->start_us + n * t->phase_us;
    }
    return t->sequence[(t->pos + n) % t->len];
}

static bool held_by_airfrog(int64_t at) {
    return f.hold_at >= 0 && at >= f.hold_at &&
           (f.release_at < 0 || at < f.release_at);
}

// Runs the target's acknowledgement reads up to now.
static void target_run(void) {
    target_t *t = &f.t;
    if (!t->running || !t->reads_ack || t->acked) {
        return;
    }
    for (int64_t at = t->checked_to; at <= f.now; at++) {
        if (at < t->start_us) {
            continue;
        }
        int64_t start;
        if (phase_at(t, at, &start) == B && at == start + t->phase_us / 2 &&
            held_by_airfrog(at)) {
            t->acked = true;
            t->acked_at = at;
            break;
        }
    }
    t->checked_to = f.now + 1;
}

static bool pulls(int phase, recovery_line_t line) {
    return phase == C || phase == (line == RECOVERY_J1_10 ? A : B);
}

static bool target_low(recovery_line_t line, int64_t at) {
    const target_t *t = &f.t;
    if (!t->running || at < t->start_us || (t->acked && at >= t->acked_at)) {
        return false;
    }
    int64_t start;
    bool low = pulls(phase_at(t, at, &start), line);
    if (!low && at - start < t->rise_lag_us && at >= t->start_us + t->phase_us) {
        return pulls(phase_at(t, start - 1, NULL), line);
    }
    return low;
}

static bool read_sector(void *ctx, uint8_t *buf) {
    (void)ctx;
    memcpy(buf, f.sector, sizeof(f.sector));
    return f.sector_present;
}

static bool line(void *ctx, recovery_line_t l) {
    (void)ctx;
    target_run();
    f.line_reads++;
    if (f.held_line == (int)l) {
        return false;
    }
    if (l == RECOVERY_J1_10 && held_by_airfrog(f.now)) {
        return false;
    }
    return !target_low(l, f.now);
}

static void hold_j1_10(void *ctx, bool hold) {
    (void)ctx;
    if (hold) {
        f.hold_at = f.now;
        f.release_at = -1;
        f.holds++;
    } else {
        f.release_at = f.now;
    }
}

static bool button(void *ctx) {
    (void)ctx;
    return f.now < f.button_until;
}

static void start_samples(void *ctx) {
    (void)ctx;
}

static void wait_sample(void *ctx) {
    (void)ctx;
    f.now += RECOVERY_SAMPLE_US;
    f.samples++;
}

static void sleep_ms(void *ctx, uint32_t ms) {
    (void)ctx;
    f.now += (int64_t)ms * 1000;
}

static void feed_watchdog(void *ctx) {
    (void)ctx;
    f.feeds++;
    if (f.now - f.last_feed > f.longest_unfed) {
        f.longest_unfed = f.now - f.last_feed;
    }
    f.last_feed = f.now;
}

static void erase_settings(void *ctx) {
    (void)ctx;
    f.erases++;
}

static void record(void *ctx, recovery_reason_t reason) {
    (void)ctx;
    f.records++;
    f.reason = reason;
}

static const recovery_io_t io = {
    .read_sector = read_sector,
    .line = line,
    .hold_j1_10 = hold_j1_10,
    .button = button,
    .start_samples = start_samples,
    .wait_sample = wait_sample,
    .sleep_ms = sleep_ms,
    .feed_watchdog = feed_watchdog,
    .erase_settings = erase_settings,
    .record = record,
};

static void put32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

static void fake_init(void) {
    memset(&f, 0, sizeof(f));
    f.sector_present = true;
    put32(f.sector, RECOVERY_SECTOR_MAGIC);
    put32(f.sector + 4, 1);
    f.held_line = -1;
    f.hold_at = -1;
    f.release_at = -1;
    f.reason = (recovery_reason_t)-1;
    // The hook reads the lines at 50 ms, from a fixed point in its sampling.
    f.now = 50000;
}

// A target that started the pattern before the hook's first read, offset_us
// into the phase at pos.
static void pattern(int pos, int64_t offset_us, int64_t phase_us) {
    f.t = (target_t){
        .running = true,
        .start_us = f.now - offset_us,
        .phase_us = phase_us,
        .pos = pos,
        .sequence = SEQUENCE,
        .len = 8,
        .reads_ack = true,
    };
    f.t.checked_to = f.t.start_us;
}

static void check_acknowledged(void) {
    CHECK(f.holds == 1);
    CHECK(f.t.acked);
    // J1-10 is pulled low within 100 µs of a B phase starting, from when
    // J1-10 rises.
    int64_t start;
    CHECK(phase_at(&f.t, f.hold_at, &start) == B);
    CHECK(f.hold_at - start <= 100 + f.t.rise_lag_us);
    // It is released once J1-8 is high, within a sample.
    CHECK(f.release_at - f.hold_at <= 2000);
    CHECK(f.release_at - f.t.acked_at <= 100);
    CHECK(f.records == 1 && f.reason == RECOVERY_REASON_PATTERN);
}

static void test_reason_word(void) {
    CHECK(recovery_reason(recovery_reason_word(RECOVERY_REASON_PATTERN)) ==
          RECOVERY_REASON_PATTERN);
    CHECK(recovery_reason(recovery_reason_word(RECOVERY_REASON_BUTTON)) ==
          RECOVERY_REASON_BUTTON);
    CHECK(recovery_reason_word(RECOVERY_REASON_NONE) == 0);
    CHECK(recovery_reason(0) == RECOVERY_REASON_NONE);
    CHECK(recovery_reason(0x41465202u) == RECOVERY_REASON_BUTTON);
    CHECK(recovery_reason(0x41465302u) == RECOVERY_REASON_NONE);
    CHECK(recovery_reason(0xC1465202u) == RECOVERY_REASON_NONE);
    CHECK(recovery_reason(0x41465203u) == RECOVERY_REASON_NONE);
    CHECK(recovery_reason(0x41465200u) == RECOVERY_REASON_NONE);
    CHECK(recovery_reason(0xFFFFFFFFu) == RECOVERY_REASON_NONE);
}

static void test_sector(void) {
    uint8_t s[RECOVERY_SECTOR_LEN];
    memset(s, 0xFF, sizeof(s));
    CHECK(!recovery_enabled(s));
    put32(s, RECOVERY_SECTOR_MAGIC);
    put32(s + 4, 0);
    CHECK(!recovery_enabled(s));
    put32(s + 4, 1);
    CHECK(recovery_enabled(s));
    put32(s + 4, 2);
    CHECK(recovery_enabled(s));
    put32(s, RECOVERY_SECTOR_MAGIC ^ 1);
    put32(s + 4, 1);
    CHECK(!recovery_enabled(s));
    memset(s, 0, sizeof(s));
    CHECK(!recovery_enabled(s));
}

static void test_lines_high(void) {
    fake_init();
    CHECK(recovery_hook(&io) == RECOVERY_BOOT_NORMAL);
    CHECK(f.line_reads == 2 && f.samples == 0 && f.holds == 0);
    CHECK(f.records == 1 && f.reason == RECOVERY_REASON_NONE);
    CHECK(f.erases == 0);
}

static void test_held_line(void) {
    for (int l = RECOVERY_J1_10; l <= RECOVERY_J1_8; l++) {
        fake_init();
        f.held_line = l;
        int64_t start = f.now;
        CHECK(recovery_hook(&io) == RECOVERY_BOOT_NORMAL);
        CHECK(f.holds == 0);
        CHECK(f.records == 1 && f.reason == RECOVERY_REASON_NONE);
        // It watches for 10 ms.
        CHECK(f.now - start == (RECOVERY_WATCH_SAMPLES - 1) * RECOVERY_SAMPLE_US);
    }
}

// Every starting point and every offset into the first phase.
static void test_pattern_each_start(void) {
    for (int pos = 0; pos < 8; pos++) {
        for (int64_t offset = 0; offset < 1000; offset += 50) {
            fake_init();
            pattern(pos, offset, 1000);
            int64_t start = f.now;
            CHECK(recovery_hook(&io) == RECOVERY_BOOT_FACTORY);
            check_acknowledged();
            CHECK(f.t.acked_at - start <= 16000);
        }
    }
}

// Phases of 0.85 to 1.05 ms match from 30 µs into any phase. 8 phases of
// 1.15 ms and the part of one before them are longer than the watch.
static void test_phase_limits(void) {
    static const int64_t ok[] = {850, 950, 1050};
    for (size_t i = 0; i < sizeof(ok) / sizeof(ok[0]); i++) {
        for (int pos = 0; pos < 8; pos++) {
            fake_init();
            pattern(pos, 30, ok[i]);
            CHECK(recovery_hook(&io) == RECOVERY_BOOT_FACTORY);
            check_acknowledged();
        }
    }
    static const int64_t bad[] = {650, 750, 1250, 1350};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        for (int pos = 0; pos < 8; pos++) {
            fake_init();
            pattern(pos, 30, bad[i]);
            CHECK(recovery_hook(&io) == RECOVERY_BOOT_NORMAL);
            CHECK(f.holds == 0);
            CHECK(f.reason == RECOVERY_REASON_NONE);
        }
    }
}

// Feeds a partial run, then lens[i] samples of each phase of the sequence from
// A, then idle samples. Returns the step that ends the samples.
static recovery_step_t runs(const uint8_t *lens, int n) {
    recovery_pattern_t p;
    recovery_pattern_init(&p);
    recovery_step_t step = RECOVERY_STEP_SAMPLE;
    for (int k = 0; k < 3; k++) {
        step = recovery_pattern_sample(&p, true, false);
    }
    for (int i = 0; i < n && step == RECOVERY_STEP_SAMPLE; i++) {
        int phase = SEQUENCE[i % 8];
        for (int k = 0; k < lens[i] && step == RECOVERY_STEP_SAMPLE; k++) {
            step = recovery_pattern_sample(&p, !pulls(phase, RECOVERY_J1_10),
                                           !pulls(phase, RECOVERY_J1_8));
        }
    }
    while (step == RECOVERY_STEP_SAMPLE) {
        step = recovery_pattern_sample(&p, true, true);
    }
    return step;
}

// A phase is 8 to 12 samples. The ninth run ends the eighth phase, and after
// a match the hook holds J1-10 at the start of the next B phase, the tenth.
static void test_run_lengths(void) {
    static const uint8_t ok[][10] = {
        {8, 8, 8, 8, 8, 8, 8, 8, 2, 2},
        {12, 8, 12, 8, 8, 8, 8, 8, 2, 2},
        {8, 8, 8, 8, 8, 8, 8, 12, 2, 2},
    };
    for (size_t i = 0; i < sizeof(ok) / sizeof(ok[0]); i++) {
        CHECK(runs(ok[i], 10) == RECOVERY_STEP_HOLD);
    }
    static const uint8_t bad[][10] = {
        {7, 8, 8, 8, 8, 8, 8, 8, 2, 2},
        {8, 8, 8, 13, 8, 8, 8, 8, 2, 2},
        {8, 8, 8, 8, 8, 8, 8, 7, 2, 2},
        {8, 8, 8, 8, 8, 8, 8, 13, 2, 2},
        {8, 8, 8, 8, 8, 8, 8, 0, 0, 0},
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK(runs(bad[i], 10) == RECOVERY_STEP_NONE);
    }
}

static void test_square_wave(void) {
    // Both lines together, C then idle.
    static const int both[] = {C, I};
    // J1-10 and J1-8 in turn, A then B.
    static const int alternate[] = {A, B};
    static const int *waves[] = {both, alternate};
    for (int w = 0; w < 2; w++) {
        for (int64_t offset = 0; offset < 1000; offset += 250) {
            fake_init();
            pattern(0, offset, 1000);
            f.t.sequence = waves[w];
            f.t.len = 2;
            CHECK(recovery_hook(&io) == RECOVERY_BOOT_NORMAL);
            CHECK(f.holds == 0);
        }
    }
}

static void test_wrong_order(void) {
    static const int orders[][8] = {
        {A, B, C, A, B, C, A, B},
        {A, B, C, B, A, C, B, A},
        {B, A, C, B, A, C, A, B},
        {A, C, B, C, A, B, A, C},
    };
    for (size_t o = 0; o < sizeof(orders) / sizeof(orders[0]); o++) {
        for (int pos = 0; pos < 8; pos++) {
            fake_init();
            pattern(pos, 100, 1000);
            f.t.sequence = orders[o];
            CHECK(recovery_hook(&io) == RECOVERY_BOOT_NORMAL);
            CHECK(f.holds == 0);
        }
    }
}

// A lone sample of another class as both lines change.
static void test_transitions(void) {
    for (int pos = 0; pos < 8; pos++) {
        for (int64_t offset = 0; offset < 1000; offset += 20) {
            fake_init();
            pattern(pos, offset, 1000);
            f.t.rise_lag_us = 60;
            CHECK(recovery_hook(&io) == RECOVERY_BOOT_FACTORY);
            check_acknowledged();
        }
    }
}

// The target doesn't read the acknowledgement. The hook releases J1-10 after
// 2 ms and boots the factory partition.
static void test_missed_acknowledgement(void) {
    for (int pos = 0; pos < 8; pos++) {
        fake_init();
        pattern(pos, 400, 1000);
        f.t.reads_ack = false;
        CHECK(recovery_hook(&io) == RECOVERY_BOOT_FACTORY);
        CHECK(f.holds == 1);
        CHECK(f.release_at - f.hold_at <= 2000);
        CHECK(f.reason == RECOVERY_REASON_PATTERN);
    }
}

// The pattern starts after the hook's read.
static void test_late_pattern(void) {
    fake_init();
    pattern(0, 0, 1000);
    f.t.start_us = f.now + 1;
    CHECK(recovery_hook(&io) == RECOVERY_BOOT_NORMAL);
    CHECK(f.samples == 0);
}

// The pattern stops after a match, before a B phase.
static void test_stops_after_match(void) {
    static const int stop[] = {A, B, C, B, A, C, A, B, A, I, I, I, I, I, I, I};
    fake_init();
    pattern(0, 10, 1000);
    f.t.sequence = stop;
    f.t.len = 16;
    CHECK(recovery_hook(&io) == RECOVERY_BOOT_NORMAL);
    CHECK(f.holds == 0);
}

static void test_disabled(void) {
    fake_init();
    put32(f.sector, RECOVERY_SECTOR_MAGIC);
    put32(f.sector + 4, 0);
    pattern(0, 100, 1000);
    CHECK(recovery_hook(&io) == RECOVERY_BOOT_NORMAL);
    CHECK(f.line_reads == 0 && f.holds == 0);
    CHECK(f.reason == RECOVERY_REASON_NONE);

    // Without the setting, recovery is disabled.
    fake_init();
    memset(f.sector, 0xFF, sizeof(f.sector));
    pattern(0, 100, 1000);
    CHECK(recovery_hook(&io) == RECOVERY_BOOT_NORMAL && f.line_reads == 0);
    fake_init();
    f.sector_present = false;
    pattern(0, 100, 1000);
    CHECK(recovery_hook(&io) == RECOVERY_BOOT_NORMAL && f.line_reads == 0);
}

static void test_button(void) {
    static const int64_t released[] = {1000, 3000000, 9989999};
    for (size_t i = 0; i < sizeof(released) / sizeof(released[0]); i++) {
        fake_init();
        f.button_until = f.now + released[i];
        f.last_feed = f.now;
        CHECK(recovery_hook(&io) == RECOVERY_BOOT_NORMAL);
        CHECK(f.erases == 0);
        CHECK(f.records == 1 && f.reason == RECOVERY_REASON_BUTTON);
        CHECK(f.longest_unfed <= RECOVERY_BUTTON_POLL_MS * 1000);
    }
    static const int64_t held[] = {10000500, 60000000};
    for (size_t i = 0; i < sizeof(held) / sizeof(held[0]); i++) {
        fake_init();
        int64_t start = f.now;
        f.button_until = f.now + held[i];
        f.last_feed = f.now;
        CHECK(recovery_hook(&io) == RECOVERY_BOOT_NORMAL);
        CHECK(f.erases == 1);
        CHECK(f.records == 1 && f.reason == RECOVERY_REASON_NONE);
        CHECK(f.now - start == RECOVERY_HOLD_MS * 1000);
        CHECK(f.longest_unfed <= RECOVERY_BUTTON_POLL_MS * 1000);
        CHECK(f.feeds > (int)(RECOVERY_HOLD_MS / RECOVERY_BUTTON_POLL_MS));
    }
    // With the setting disabled the button still works.
    fake_init();
    put32(f.sector, RECOVERY_SECTOR_MAGIC);
    put32(f.sector + 4, 0);
    f.button_until = f.now + 2000000;
    CHECK(recovery_hook(&io) == RECOVERY_BOOT_NORMAL);
    CHECK(f.reason == RECOVERY_REASON_BUTTON);
}

// The pattern takes priority over the button.
static void test_pattern_and_button(void) {
    fake_init();
    pattern(3, 200, 1000);
    f.button_until = f.now + 20000000;
    CHECK(recovery_hook(&io) == RECOVERY_BOOT_FACTORY);
    CHECK(f.erases == 0);
    CHECK(f.reason == RECOVERY_REASON_PATTERN);
}

static void test_button_values(void) {
    CHECK(recovery_button(false, 0) == RECOVERY_BUTTON_RELEASED);
    CHECK(recovery_button(false, RECOVERY_HOLD_MS) == RECOVERY_BUTTON_RELEASED);
    CHECK(recovery_button(true, 0) == RECOVERY_BUTTON_WAIT);
    CHECK(recovery_button(true, RECOVERY_HOLD_MS - 1) == RECOVERY_BUTTON_WAIT);
    CHECK(recovery_button(true, RECOVERY_HOLD_MS) == RECOVERY_BUTTON_HELD);
}

// A lone sample of another class counts with the run before it, so 7 samples
// of A and a lone C are a phase of 8.
static void test_lone_sample(void) {
    recovery_pattern_t p;
    recovery_pattern_init(&p);
    recovery_step_t step = RECOVERY_STEP_SAMPLE;
    // The partial run, B.
    for (int k = 0; k < 3; k++) {
        step = recovery_pattern_sample(&p, true, false);
    }
    for (int i = 0; i < 10 && step == RECOVERY_STEP_SAMPLE; i++) {
        int phase = SEQUENCE[i % 8];
        int n = i == 0 ? 7 : 8;
        for (int k = 0; k < n && step == RECOVERY_STEP_SAMPLE; k++) {
            step = recovery_pattern_sample(&p, !pulls(phase, RECOVERY_J1_10),
                                           !pulls(phase, RECOVERY_J1_8));
        }
        if (i == 0 && step == RECOVERY_STEP_SAMPLE) {
            step = recovery_pattern_sample(&p, false, false);
        }
    }
    CHECK(step == RECOVERY_STEP_HOLD);
}

// The button while the main app runs.
static void test_press(void) {
    recovery_press_t p = {0};
    // Held from power-up: no press, however long.
    for (int i = 0; i < 1000; i++) {
        CHECK(!recovery_press(&p, true, 50));
    }
    CHECK(!recovery_press(&p, false, 50));
    // 3 s held, then once only.
    int presses = 0;
    for (int i = 0; i < 59; i++) {
        presses += recovery_press(&p, true, 50);
    }
    CHECK(presses == 0);
    CHECK(recovery_press(&p, true, 50));
    for (int i = 0; i < 200; i++) {
        presses += recovery_press(&p, true, 50);
    }
    CHECK(presses == 0);
    // A release before 3 s starts again.
    CHECK(!recovery_press(&p, false, 50));
    CHECK(!recovery_press(&p, true, 2950));
    CHECK(!recovery_press(&p, false, 50));
    CHECK(!recovery_press(&p, true, 2999));
    CHECK(recovery_press(&p, true, 1));
    // Another hold is another press.
    CHECK(!recovery_press(&p, false, 50));
    CHECK(recovery_press(&p, true, 3000));
}

int main(void) {
    RUN(test_reason_word);
    RUN(test_sector);
    RUN(test_lines_high);
    RUN(test_held_line);
    RUN(test_pattern_each_start);
    RUN(test_phase_limits);
    RUN(test_run_lengths);
    RUN(test_lone_sample);
    RUN(test_square_wave);
    RUN(test_wrong_order);
    RUN(test_transitions);
    RUN(test_missed_acknowledgement);
    RUN(test_late_pattern);
    RUN(test_stops_after_match);
    RUN(test_disabled);
    RUN(test_button);
    RUN(test_pattern_and_button);
    RUN(test_button_values);
    RUN(test_press);
    printf("%d checks, %d failed\n", checks, failures);
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
