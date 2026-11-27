// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Host tests of components/extensions/module.c: a module's timers, event
// handlers and clients, and the saved values quota.

#include <string.h>

#include "airfrog_ext.h"
#include "check.h"
#include "extensions.h"
#include "module.h"

int failures;
int checks;
const char *current;

static af_mod_t m;

static void test_timer_once(void) {
    af_mod_clear(&m);
    int32_t h;
    CHECK(af_mod_timer_start(&m, 1000, 100, false, (af_mod_fn_t){7, 8}, &h));
    CHECK(h == 1);
    int64_t due;
    CHECK(af_mod_timer_next(&m, &due) && due == 1100);
    af_mod_timer_t t;
    CHECK(!af_mod_timer_due(&m, 1099, &t));
    CHECK(af_mod_timer_due(&m, 1100, &t));
    CHECK(t.handle == 1 && t.fn.fn == 7 && t.fn.ctx == 8);
    CHECK(!af_mod_timer_next(&m, &due));
    CHECK(af_mod_timer_stop(&m, h) == AF_MOD_TIMER_STOPPED);
    CHECK(af_mod_timer_stop(&m, 2) == AF_MOD_TIMER_INVALID);
    CHECK(af_mod_timer_stop(&m, 0) == AF_MOD_TIMER_INVALID);
    CHECK(af_mod_timer_stop(&m, -1) == AF_MOD_TIMER_INVALID);
}

static void test_timer_minimum(void) {
    af_mod_clear(&m);
    int32_t h;
    CHECK(af_mod_timer_start(&m, 0, 10, true, (af_mod_fn_t){0, 0}, &h));
    int64_t due;
    CHECK(af_mod_timer_next(&m, &due) && due == AF_MOD_TIMER_MIN_MS);
}

static void test_timer_repeat(void) {
    af_mod_clear(&m);
    int32_t h;
    CHECK(af_mod_timer_start(&m, 0, 100, true, (af_mod_fn_t){1, 2}, &h));
    af_mod_timer_t t;
    int64_t due;
    // On time: due a period after the last due time.
    CHECK(af_mod_timer_due(&m, 130, &t));
    CHECK(af_mod_timer_next(&m, &due) && due == 200);
    // A period behind: due a period from now.
    CHECK(af_mod_timer_due(&m, 450, &t));
    CHECK(af_mod_timer_next(&m, &due) && due == 550);
    CHECK(af_mod_timer_stop(&m, h) == AF_MOD_TIMER_OK);
    CHECK(af_mod_timer_stop(&m, h) == AF_MOD_TIMER_STOPPED);
    CHECK(!af_mod_timer_due(&m, 10000, &t));
}

static void test_timer_order(void) {
    af_mod_clear(&m);
    int32_t h[10];
    for (int i = 0; i < 10; i++) {
        CHECK(af_mod_timer_start(&m, 0, 1000 - 50 * (uint32_t)(i % 3), false,
                                 (af_mod_fn_t){(uint32_t)i, 0}, &h[i]));
        CHECK(h[i] == i + 1);
    }
    CHECK(af_mod_timer_stop(&m, h[2]) == AF_MOD_TIMER_OK);
    // Earliest first, and those due at once in the order they started.
    static const uint32_t order[] = {5, 8, 1, 4, 7, 0, 3, 6, 9};
    af_mod_timer_t t;
    for (size_t i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
        CHECK(af_mod_timer_due(&m, 2000, &t) && t.fn.fn == order[i]);
    }
    CHECK(!af_mod_timer_due(&m, 2000, &t));
}

// af_mod_timer_cost() returns the bytes af_mod_timer_start() allocates.
static void test_timer_cost(void) {
    af_mod_clear(&m);
    int32_t h;
    for (size_t i = 0; i < 9; i++) {
        size_t room = m.timer_room;
        size_t cost = af_mod_timer_cost(&m);
        CHECK(af_mod_timer_start(&m, 0, 100, false, (af_mod_fn_t){0, 0}, &h));
        CHECK(cost == (m.timer_room == room ? 0
                                            : m.timer_room *
                                                  sizeof(af_mod_timer_t)));
        CHECK((i == 0 || i == 4 || i == 8) == (cost != 0));
    }
}

static void test_idle(void) {
    af_mod_clear(&m);
    CHECK(af_mod_idle(&m));
    int32_t h;
    CHECK(af_mod_timer_start(&m, 0, 100, false, (af_mod_fn_t){0, 0}, &h));
    CHECK(!af_mod_idle(&m));
    CHECK(af_mod_timer_stop(&m, h) == AF_MOD_TIMER_OK);
    CHECK(af_mod_idle(&m));
    for (int i = 0; i < AF_MOD_HANDLERS; i++) {
        m.handler_set[i] = true;
        CHECK(!af_mod_idle(&m));
        m.handler_set[i] = false;
    }
    m.ops = 1;
    CHECK(!af_mod_idle(&m));
    m.ops = 0;
    m.sockets = 1;
    CHECK(!af_mod_idle(&m));
    m.sockets = 0;
    CHECK(af_mod_idle(&m));
}

static void test_clients(void) {
    af_mod_clear(&m);
    for (int32_t c = 1; c <= (int32_t)AF_MAX_SESSIONS; c++) {
        af_mod_client_add(&m, c);
        af_mod_client_add(&m, c);
    }
    CHECK(m.client_count == AF_MAX_SESSIONS);
    CHECK(af_mod_client_remove(&m, 3));
    CHECK(!af_mod_client_remove(&m, 3));
    CHECK(!af_mod_client_remove(&m, 100));
    CHECK(m.client_count == AF_MAX_SESSIONS - 1);
    // A client sending a command doesn't make the module callable.
    CHECK(af_mod_idle(&m));
}

static void test_keys(void) {
    CHECK(af_value_key_valid("a"));
    CHECK(af_value_key_valid("Az09-_"));
    CHECK(af_value_key_valid("123456789012345"));
    CHECK(!af_value_key_valid("1234567890123456"));
    CHECK(!af_value_key_valid(""));
    CHECK(!af_value_key_valid("a b"));
    CHECK(!af_value_key_valid("a.b"));
    CHECK(!af_value_key_valid("\xc3\xa9"));
}

// airfrog_ext.h's saved values accounting.
static void test_cost(void) {
    CHECK(af_value_cost(0) == 96);
    CHECK(af_value_cost(1) == 128);
    CHECK(af_value_cost(32) == 128);
    CHECK(af_value_cost(33) == 160);
    // The largest value that fits the quota alone.
    CHECK(af_value_cost(4000) == AF_EXT_VALUES_QUOTA);
    CHECK(af_value_cost(4001) > AF_EXT_VALUES_QUOTA);
}

int main(void) {
    RUN(test_timer_once);
    RUN(test_timer_minimum);
    RUN(test_timer_repeat);
    RUN(test_timer_order);
    RUN(test_timer_cost);
    RUN(test_idle);
    RUN(test_clients);
    RUN(test_keys);
    RUN(test_cost);
    af_mod_clear(&m);
    printf("extensions module: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
