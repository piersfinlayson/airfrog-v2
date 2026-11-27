// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// afx_stop(), the timers, afx_uptime_ms(), afx_random_fill() and afx_log().

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "native.h"

#define LOG_LINE_MAX 128
// Lines waiting for the log task. afx_log() fails with NO_MEMORY when this
// many wait, so a module can't hold more than this much RAM in log lines.
#define LOG_QUEUE_MAX 16
#define LOG_TASK_STACK 3072
// Below the extension task and the network task.
#define LOG_TASK_PRIORITY 2

static const char *TAG = "ext";

// Airfrog writes its log to the console UART by polling, about 14 ms a line
// at 115,200 baud. That would count against the module's callback, so a
// module's lines are queued and a task below the extension task writes them.
// The task runs while lines wait.
typedef struct log_line {
    struct log_line *next;
    int32_t level;
    char text[];
} log_line_t;

static portMUX_TYPE log_lock = portMUX_INITIALIZER_UNLOCKED;
static log_line_t *log_head;
static log_line_t *log_tail;
static unsigned log_count;
static unsigned log_dropped;
static bool log_running;

static int32_t native_stop(wasm_exec_env_t env) {
    ext_module(env)->stopping = true;
    return AFX_OK;
}

static int32_t native_timer_start(wasm_exec_env_t env, uint32_t ms,
                                  int32_t repeat, uint32_t fn, uint32_t ctx,
                                  uint32_t timer) {
    ext_module_t *m = ext_module(env);
    int32_t *handle = ext_ptr(m, timer, sizeof(*handle));
    if (!handle) {
        return AFX_ERR_OUT_OF_RANGE;
    }
    int32_t h;
    if (!ext_room(af_mod_timer_cost(&m->mod)) ||
        !af_mod_timer_start(&m->mod, ext_now_ms(), ms, repeat != 0,
                            (af_mod_fn_t){fn, ctx}, &h)) {
        return AFX_ERR_NO_MEMORY;
    }
    memcpy(handle, &h, sizeof(h));
    return AFX_OK;
}

static int32_t native_timer_stop(wasm_exec_env_t env, int32_t timer) {
    switch (af_mod_timer_stop(&ext_module(env)->mod, timer)) {
    case AF_MOD_TIMER_OK:
        return AFX_OK;
    case AF_MOD_TIMER_STOPPED:
        return AFX_ERR_STOPPED;
    default:
        return AFX_ERR_INVALID_HANDLE;
    }
}

static uint64_t native_uptime_ms(wasm_exec_env_t env) {
    (void)env;
    return (uint64_t)ext_now_ms();
}

static int32_t native_random_fill(wasm_exec_env_t env, uint32_t buf,
                                  uint32_t len) {
    void *p = ext_ptr(ext_module(env), buf, len);
    if (!p) {
        return AFX_ERR_OUT_OF_RANGE;
    }
    esp_fill_random(p, len);
    return AFX_OK;
}

static void log_write(const log_line_t *l) {
    switch (l->level) {
    case AFX_LOG_ERROR:
        ESP_LOGE(TAG, "%s", l->text);
        break;
    case AFX_LOG_WARN:
        ESP_LOGW(TAG, "%s", l->text);
        break;
    default:
        ESP_LOGI(TAG, "%s", l->text);
        break;
    }
}

static void log_task(void *arg) {
    (void)arg;
    for (;;) {
        unsigned dropped = 0;
        taskENTER_CRITICAL(&log_lock);
        log_line_t *l = log_head;
        if (l) {
            log_head = l->next;
            log_tail = log_head ? log_tail : NULL;
            log_count--;
        } else {
            dropped = log_dropped;
            log_dropped = 0;
            log_running = dropped != 0;
        }
        taskEXIT_CRITICAL(&log_lock);
        if (l) {
            log_write(l);
            free(l);
        } else if (dropped) {
            ESP_LOGW(TAG, "%u extension log lines dropped", dropped);
        } else {
            vTaskDelete(NULL);
        }
        // The idle task runs between lines while a module logs without a
        // break.
        vTaskDelay(1);
    }
}

static int32_t native_log(wasm_exec_env_t env, int32_t level,
                          const char *line) {
    if (level < AFX_LOG_ERROR || level > AFX_LOG_DEBUG) {
        return AFX_ERR_OUT_OF_RANGE;
    }
    // Debug lines aren't built into the log (CONFIG_LOG_MAXIMUM_LEVEL).
    if (level == AFX_LOG_DEBUG && LOG_LOCAL_LEVEL < ESP_LOG_DEBUG) {
        return AFX_OK;
    }
    const char *name = ext_module(env)->name;
    size_t len = strlen(name) + 2 + strnlen(line, LOG_LINE_MAX) + 1;
    log_line_t *l = NULL;
    taskENTER_CRITICAL(&log_lock);
    bool room = log_count < LOG_QUEUE_MAX;
    log_count += room;
    log_dropped += !room;
    // The log task's stack, if the task has to start.
    size_t task = log_running ? 0 : LOG_TASK_STACK;
    taskEXIT_CRITICAL(&log_lock);
    if (room && ext_room(sizeof(*l) + len + task)) {
        l = malloc(sizeof(*l) + len);
    }
    if (!l) {
        taskENTER_CRITICAL(&log_lock);
        log_count -= room;
        log_dropped += room;
        taskEXIT_CRITICAL(&log_lock);
        return AFX_ERR_NO_MEMORY;
    }
    l->next = NULL;
    l->level = level;
    snprintf(l->text, len, "%s: %.*s", name, LOG_LINE_MAX, line);
    taskENTER_CRITICAL(&log_lock);
    if (log_tail) {
        log_tail->next = l;
    } else {
        log_head = l;
    }
    log_tail = l;
    bool start = !log_running;
    log_running = true;
    taskEXIT_CRITICAL(&log_lock);
    if (start && xTaskCreate(log_task, "ext_log", LOG_TASK_STACK, NULL,
                             LOG_TASK_PRIORITY, NULL) != pdPASS) {
        // The next line tries again.
        taskENTER_CRITICAL(&log_lock);
        log_running = false;
        taskEXIT_CRITICAL(&log_lock);
    }
    return AFX_OK;
}

static NativeSymbol natives[] = {
    {"afx_stop", native_stop, "()i", NULL},
    {"afx_timer_start", native_timer_start, "(iiiii)i", NULL},
    {"afx_timer_stop", native_timer_stop, "(i)i", NULL},
    {"afx_uptime_ms", native_uptime_ms, "()I", NULL},
    {"afx_random_fill", native_random_fill, "(ii)i", NULL},
    {"afx_log", native_log, "(i$)i", NULL},
};

const ext_api_t ext_api_module = {
    .natives = natives,
    .count = sizeof(natives) / sizeof(natives[0]),
};
