// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

#include "module.h"

#include <stdlib.h>
#include <string.h>

#include "airfrog_ext.h"

void af_mod_clear(af_mod_t *m) {
    free(m->timers);
    memset(m, 0, sizeof(*m));
}

bool af_mod_idle(const af_mod_t *m) {
    for (int i = 0; i < AF_MOD_HANDLERS; i++) {
        if (m->handler_set[i]) {
            return false;
        }
    }
    return m->timer_count == 0 && m->ops == 0 && m->sockets == 0;
}

// The timers' room after growing it for another.
static size_t timer_room(const af_mod_t *m) {
    if (m->timer_count < m->timer_room) {
        return m->timer_room;
    }
    return m->timer_room ? 2 * m->timer_room : 4;
}

size_t af_mod_timer_cost(const af_mod_t *m) {
    size_t room = timer_room(m);
    return room == m->timer_room ? 0 : room * sizeof(af_mod_timer_t);
}

bool af_mod_timer_start(af_mod_t *m, int64_t now_ms, uint32_t ms, bool repeat,
                        af_mod_fn_t fn, int32_t *handle) {
    if (m->timer_count == m->timer_room) {
        size_t room = timer_room(m);
        af_mod_timer_t *t = realloc(m->timers, room * sizeof(*t));
        if (!t) {
            return false;
        }
        m->timers = t;
        m->timer_room = room;
    }
    if (ms < AF_MOD_TIMER_MIN_MS) {
        ms = AF_MOD_TIMER_MIN_MS;
    }
    af_mod_timer_t *t = &m->timers[m->timer_count++];
    t->handle = ++m->timers_issued;
    t->period_ms = ms;
    t->repeat = repeat;
    t->fn = fn;
    t->due_ms = now_ms + ms;
    *handle = t->handle;
    return true;
}

static void timer_remove(af_mod_t *m, size_t i) {
    m->timers[i] = m->timers[--m->timer_count];
}

af_mod_timer_stop_t af_mod_timer_stop(af_mod_t *m, int32_t handle) {
    if (handle <= 0 || handle > m->timers_issued) {
        return AF_MOD_TIMER_INVALID;
    }
    for (size_t i = 0; i < m->timer_count; i++) {
        if (m->timers[i].handle == handle) {
            timer_remove(m, i);
            return AF_MOD_TIMER_OK;
        }
    }
    return AF_MOD_TIMER_STOPPED;
}

// The index of the earliest timer, the first started of those due at once.
static bool earliest(const af_mod_t *m, size_t *index) {
    for (size_t i = 0; i < m->timer_count; i++) {
        const af_mod_timer_t *t = &m->timers[i];
        if (i == 0 || t->due_ms < m->timers[*index].due_ms ||
            (t->due_ms == m->timers[*index].due_ms &&
             t->handle < m->timers[*index].handle)) {
            *index = i;
        }
    }
    return m->timer_count > 0;
}

bool af_mod_timer_next(const af_mod_t *m, int64_t *due_ms) {
    size_t i = 0;
    if (!earliest(m, &i)) {
        return false;
    }
    *due_ms = m->timers[i].due_ms;
    return true;
}

bool af_mod_timer_due(af_mod_t *m, int64_t now_ms, af_mod_timer_t *timer) {
    size_t i = 0;
    if (!earliest(m, &i) || m->timers[i].due_ms > now_ms) {
        return false;
    }
    af_mod_timer_t *t = &m->timers[i];
    *timer = *t;
    if (!t->repeat) {
        timer_remove(m, i);
    } else if (now_ms - t->due_ms >= t->period_ms) {
        t->due_ms = now_ms + t->period_ms;
    } else {
        t->due_ms += t->period_ms;
    }
    return true;
}

void af_mod_client_add(af_mod_t *m, int32_t client) {
    for (size_t i = 0; i < m->client_count; i++) {
        if (m->clients[i] == client) {
            return;
        }
    }
    // A client is removed when it disconnects, so there is room for every
    // session.
    if (m->client_count < AF_MAX_SESSIONS) {
        m->clients[m->client_count++] = client;
    }
}

bool af_mod_client_remove(af_mod_t *m, int32_t client) {
    for (size_t i = 0; i < m->client_count; i++) {
        if (m->clients[i] == client) {
            m->clients[i] = m->clients[--m->client_count];
            return true;
        }
    }
    return false;
}

bool af_value_key_valid(const char *key) {
    size_t n = 0;
    for (; key[n]; n++) {
        char c = key[n];
        if (n == AFX_VALUE_KEY_MAX ||
            !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_')) {
            return false;
        }
    }
    return n > 0;
}

uint32_t af_value_cost(uint32_t len) {
    return (len + AF_VALUE_ROUND - 1) / AF_VALUE_ROUND * AF_VALUE_ROUND +
           AF_VALUE_OVERHEAD;
}
