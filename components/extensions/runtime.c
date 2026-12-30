// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The extension task is a pthread because WAMR's ESP-IDF port finds the
// current thread with pthread_self(). It owns modules[] and every WAMR
// object. Other tasks share with it, each under its own short lock:
// - wanted[], the installed extensions and the modules the store's task
//   sets to run (ext_rt_sync())
// - status[], each module's GET_EXTENSIONS state
// - busy[], the image extents modules run from
// Events from other tasks arrive on its queue through ext_post().
//
// ESP-IDF maps a flash page once. A second mapping inside the first returns
// the first's address, and unmapping the first unmaps both. So the task
// counts the modules using each of its mappings, maps[].

#include "runtime.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_pthread.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
// After FreeRTOS.h, which it requires.
#include "esp_freertos_hooks.h"
#include "native.h"
#include "sdkconfig.h"
#include "soc/ext_mem_defs.h"
#include "storage.h"

// The callback limit counts the
// extension task's running time, from FreeRTOS's run time counters, so time
// other tasks run and time a native waits don't count.
#define CALL_LIMIT_MS 100
#define CALL_LIMIT_US (CALL_LIMIT_MS * 1000u)
// The shortest wait before the limit is checked again. A callback can run
// this much past the limit.
#define CHECK_MIN_US 1000u
#define FREE_MIN (48u * 1024u)

#if !CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS || !CONFIG_FREERTOS_RUN_TIME_COUNTER_TYPE_U64 || \
    !CONFIG_ESP_TIMER_TASK_AFFINITY_CPU0
#error "The callback limit requires 64-bit run time counters and esp_timer's task on core 0"
#endif

#define TASK_STACK 12288
// Stack kept below the module's code for the natives it calls and for
// WAMR's handling of a trap. A module's code past it traps.
#define STACK_GUARD 4096
#define TASK_PRIORITY 4
#define QUEUE_LEN 48
// After this long without waiting, the task waits a tick, so tasks below it,
// the network task among them, run while a module's callbacks run back to
// back.
#define YIELD_MS 10
// ESP-IDF's task watchdog reports when an idle task hasn't run for
// CONFIG_ESP_TASK_WDT_TIMEOUT_S. When one hasn't run for IDLE_STARVED_MS,
// the extension and network tasks wait a tick at a time until it has, for at
// most IDLE_WAIT_MS. That is about a tick each in a second while the CPU is
// fully used. The rest of the watchdog's timeout is for work that can't
// wait: a callback (at most twice the limit) and a step of a TLS handshake.
#define IDLE_STARVED_MS 1000u
// Longer than a callback, so the extension and network tasks wait at once.
#define IDLE_WAIT_MS 500

// The app heap holds the data passed to one callback, at most
// AFX_TRANSFER_MAX bytes after a PICOBOOT status, and WAMR's own use.
#define APP_HEAP (AFX_TRANSFER_MAX + 512u)
// The exec env's stack. AOT code runs on the extension task's stack.
#define EXEC_STACK 512u

#define EXPORT_PARAMS_MAX 7

static const char *TAG = "extensions";

// Each export's name and its number of i32 parameters. None has a result.
static const struct {
    const char *name;
    uint32_t params;
} exports[EXT_EXPORTS] = {
    [EXT_START] = {"afx_start", 0},
    [EXT_CALL_TIMER] = {"afx_call_timer", 3},
    [EXT_CALL_TARGET] = {"afx_call_target", 3},
    [EXT_CALL_DONE] = {"afx_call_done", 5},
    [EXT_CALL_COMMAND] = {"afx_call_command", 5},
    [EXT_CALL_DISCONNECT] = {"afx_call_disconnect", 3},
    [EXT_CALL_SOCKET] = {"afx_call_socket", EXPORT_PARAMS_MAX},
};

static const ext_api_t *const apis[] = {
    &ext_api_module,
    &ext_api_clients,
    &ext_api_values,
    &ext_api_airfrog,
    &ext_api_target,
    &ext_api_net,
    &ext_api_leds,
};

// An installed extension. Its module is to run when module is set.
typedef struct wanted {
    char name[AF_EXT_NAME_MAX + 1];
    char ns[AF_EXT_NS_MAX];
    bool module;
    // The image's extent in the partition, and the module's.
    uint32_t image_offset;
    uint32_t image_size;
    uint32_t module_offset;
    uint32_t module_len;
} wanted_t;

typedef struct status {
    char name[AF_EXT_NAME_MAX + 1];
    uint32_t image_offset;
    af_wasm_state_t state;
    af_wasm_reason_t reason;
} status_t;

typedef struct extent {
    uint32_t offset;
    uint32_t len;
} extent_t;

// The extension task's record of a module, running or stopped.
typedef struct slot {
    bool used;
    wanted_t w;
    bool running;
    ext_module_t m;
    // The mapping the module runs from, while it is loaded.
    struct mapping *map;
} slot_t;

// Partition pages mapped for instructions.
typedef struct mapping {
    unsigned modules;
    uint32_t offset;
    uint32_t len;
    const uint8_t *ptr;
    esp_partition_mmap_handle_t handle;
} mapping_t;

typedef struct work {
    void (*fn)(void *arg);
    void *arg;
} work_t;

typedef struct deferred {
    struct deferred *next;
    uint32_t id;
    void (*fn)(ext_module_t *m, void *arg);
    void *arg;
} deferred_t;

static const ext_host_t *host;
static QueueHandle_t queue;
static bool recovery_boot;

static portMUX_TYPE wanted_lock = portMUX_INITIALIZER_UNLOCKED;
static wanted_t wanted[AF_EXTENSIONS_MAX];
static size_t wanted_count;
static atomic_bool wanted_changed;

static portMUX_TYPE status_lock = portMUX_INITIALIZER_UNLOCKED;
static status_t status[AF_EXTENSIONS_MAX];

static portMUX_TYPE busy_lock = portMUX_INITIALIZER_UNLOCKED;
static extent_t busy[AF_EXTENSIONS_MAX];

// The extension task's own.
static slot_t slots[AF_EXTENSIONS_MAX];
static mapping_t maps[AF_EXTENSIONS_MAX];
static uint32_t next_id = 1;
static deferred_t *deferred_head;
static deferred_t *deferred_tail;
static bool draining;
static TaskHandle_t task_handle;
static esp_timer_handle_t limit_timer;
static SemaphoreHandle_t limit_fired;
// The extension task's running time when the callback started.
static configRUN_TIME_COUNTER_TYPE limit_start;
// Memory set aside with ext_reserve().
static portMUX_TYPE reserved_lock = portMUX_INITIALIZER_UNLOCKED;
static size_t reserved;
static wasm_module_inst_t calling;
static atomic_bool timed_out;
// ESP-IDF's task watchdog interrupted the extension task since the callback's
// time last started.
static atomic_bool watchdog_hit;
static uint8_t *stack_limit;
// A client has disconnected since the task last checked modules' clients.
static atomic_bool clients_changed;

int64_t ext_now_ms(void) {
    return esp_timer_get_time() / 1000;
}

// When each core's idle task last ran, in ms.
static atomic_uint idle_ms[CONFIG_FREERTOS_NUMBER_OF_CORES];

static bool idle_ran(void) {
    atomic_store(&idle_ms[xPortGetCoreID()], (unsigned)ext_now_ms());
    return true;
}

static bool idle_starved(void) {
    unsigned now = (unsigned)ext_now_ms();
    bool starved = false;
    for (int i = 0; i < CONFIG_FREERTOS_NUMBER_OF_CORES; i++) {
        starved = starved || now - atomic_load(&idle_ms[i]) >= IDLE_STARVED_MS;
    }
    return starved;
}

void ext_idle_time(int64_t *retry_ms) {
    int64_t start = ext_now_ms();
    if (start < *retry_ms || !idle_starved()) {
        return;
    }
    while (idle_starved() && ext_now_ms() - start < IDLE_WAIT_MS) {
        vTaskDelay(1);
    }
    // Tasks above keep an idle task from running.
    if (idle_starved()) {
        *retry_ms = ext_now_ms() + IDLE_STARVED_MS;
    }
}

bool ext_room(size_t len) {
    taskENTER_CRITICAL(&reserved_lock);
    bool ok = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) >= FREE_MIN + reserved + len;
    taskEXIT_CRITICAL(&reserved_lock);
    return ok;
}

bool ext_reserve(size_t len) {
    taskENTER_CRITICAL(&reserved_lock);
    bool ok = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) >= FREE_MIN + reserved + len;
    if (ok) {
        reserved += len;
    }
    taskEXIT_CRITICAL(&reserved_lock);
    return ok;
}

void ext_rereserve(size_t len) {
    taskENTER_CRITICAL(&reserved_lock);
    reserved += len;
    taskEXIT_CRITICAL(&reserved_lock);
}

void ext_unreserve(size_t len) {
    taskENTER_CRITICAL(&reserved_lock);
    reserved -= len;
    taskEXIT_CRITICAL(&reserved_lock);
}

const ext_host_t *ext_host(void) {
    return host;
}

void ext_rt_wamr(uint8_t version[3]) {
    static const uint8_t v[3] = {AF_WAMR_VERSION};
    memcpy(version, v, 3);
}

// ---------------------------------------------------------------------------
// Shared state
// ---------------------------------------------------------------------------

static void set_status(const slot_t *s, af_wasm_state_t state,
                       af_wasm_reason_t reason) {
    size_t i = (size_t)(s - slots);
    taskENTER_CRITICAL(&status_lock);
    strcpy(status[i].name, s->w.name);
    status[i].image_offset = s->w.image_offset;
    status[i].state = state;
    status[i].reason = reason;
    taskEXIT_CRITICAL(&status_lock);
}

static void clear_status(const slot_t *s) {
    taskENTER_CRITICAL(&status_lock);
    memset(&status[s - slots], 0, sizeof(status[0]));
    taskEXIT_CRITICAL(&status_lock);
}

void ext_rt_state(const char *name, size_t len, uint32_t image_offset,
                  af_wasm_state_t *state, af_wasm_reason_t *reason) {
    // Not started by the extension task.
    *state = AF_WASM_STATE_NOT_STARTED;
    *reason = recovery_boot ? AF_WASM_REASON_RECOVERY_BOOT : AF_WASM_REASON_NONE;
    taskENTER_CRITICAL(&status_lock);
    for (size_t i = 0; i < AF_EXTENSIONS_MAX; i++) {
        const status_t *s = &status[i];
        if (s->state != AF_WASM_STATE_NO_MODULE &&
            s->image_offset == image_offset && strlen(s->name) == len &&
            memcmp(s->name, name, len) == 0) {
            *state = s->state;
            *reason = s->reason;
        }
    }
    taskEXIT_CRITICAL(&status_lock);
}

static void set_busy(const slot_t *s, bool on) {
    size_t i = (size_t)(s - slots);
    taskENTER_CRITICAL(&busy_lock);
    busy[i].offset = s->w.image_offset;
    busy[i].len = on ? s->w.image_size : 0;
    taskEXIT_CRITICAL(&busy_lock);
}

static bool same(const wanted_t *a, const wanted_t *b) {
    return strcmp(a->name, b->name) == 0 && a->image_offset == b->image_offset;
}

// Marks the slot's image busy, unless the store's task no longer has its
// module set to run. Once the store's task has removed or replaced the
// extension, its image may be free space that an install rewrites.
static bool set_busy_if_wanted(const slot_t *s) {
    bool wanted_now = false;
    taskENTER_CRITICAL(&wanted_lock);
    for (size_t i = 0; i < wanted_count; i++) {
        wanted_now =
            wanted_now || (wanted[i].module && same(&wanted[i], &s->w));
    }
    if (wanted_now) {
        set_busy(s, true);
    }
    taskEXIT_CRITICAL(&wanted_lock);
    return wanted_now;
}

uint32_t ext_rt_busy_end(uint32_t offset, uint32_t len) {
    uint32_t end = 0;
    taskENTER_CRITICAL(&busy_lock);
    for (size_t i = 0; i < AF_EXTENSIONS_MAX; i++) {
        const extent_t *b = &busy[i];
        if (b->len && b->offset < offset + len && b->offset + b->len > offset &&
            b->offset + b->len > end) {
            end = b->offset + b->len;
        }
    }
    taskEXIT_CRITICAL(&busy_lock);
    return end;
}

// ---------------------------------------------------------------------------
// Modules
// ---------------------------------------------------------------------------

static slot_t *slot_of(const ext_module_t *m) {
    return (slot_t *)((uint8_t *)m - offsetof(slot_t, m));
}

ext_module_t *ext_module(wasm_exec_env_t env) {
    return wasm_runtime_get_custom_data(wasm_runtime_get_module_inst(env));
}

ext_module_t *ext_module_by_id(uint32_t id) {
    for (size_t i = 0; i < AF_EXTENSIONS_MAX; i++) {
        if (slots[i].running && slots[i].m.id == id) {
            return &slots[i].m;
        }
    }
    return NULL;
}

ext_module_t *ext_module_by_name(const char *name, size_t len) {
    for (size_t i = 0; i < AF_EXTENSIONS_MAX; i++) {
        if (slots[i].running && strlen(slots[i].m.name) == len &&
            memcmp(slots[i].m.name, name, len) == 0) {
            return &slots[i].m;
        }
    }
    return NULL;
}

void ext_each(void (*fn)(ext_module_t *m, void *arg), void *arg) {
    for (size_t i = 0; i < AF_EXTENSIONS_MAX; i++) {
        if (slots[i].running) {
            fn(&slots[i].m, arg);
        }
    }
}

void *ext_ptr(ext_module_t *m, uint32_t app, uint32_t len) {
    if (!wasm_runtime_validate_app_addr(m->inst, app, len)) {
        return NULL;
    }
    return wasm_runtime_addr_app_to_native(m->inst, app);
}

static void unmap(slot_t *s) {
    if (--s->map->modules == 0) {
        esp_partition_munmap(s->map->handle);
    }
    s->map = NULL;
    set_busy(s, false);
}

// The module's data bus address, in a mapping of the pages it is in. The
// mapping is on the instruction bus, which allows only aligned 32-bit reads of
// data. The same flash is at the same offset on the data bus.
static const uint8_t *map(slot_t *s) {
    uint32_t offset = s->w.module_offset & ~(uint32_t)(CONFIG_MMU_PAGE_SIZE - 1);
    uint32_t end = (s->w.module_offset + s->w.module_len + CONFIG_MMU_PAGE_SIZE - 1) &
                   ~(uint32_t)(CONFIG_MMU_PAGE_SIZE - 1);
    mapping_t *free_map = NULL;
    for (size_t i = 0; i < AF_EXTENSIONS_MAX; i++) {
        mapping_t *mp = &maps[i];
        if (mp->modules && mp->offset <= offset && mp->offset + mp->len >= end) {
            s->map = mp;
        } else if (!mp->modules) {
            free_map = mp;
        }
    }
    if (!s->map) {
        const void *ptr;
        esp_partition_mmap_handle_t h;
        if (!free_map || esp_partition_mmap(af_ext_images(), offset,
                                            end - offset,
                                            ESP_PARTITION_MMAP_INST, &ptr,
                                            &h) != ESP_OK) {
            return NULL;
        }
        *free_map = (mapping_t){.offset = offset, .len = end - offset,
                                .ptr = ptr, .handle = h};
        s->map = free_map;
    }
    s->map->modules++;
    // A mapping that overlaps another without being inside it maps their
    // shared pages a second time. A flash write invalidates the cache at
    // one address of each page, so this one can still have the code or data
    // of a module that ran from there before.
    const uint8_t *code = s->map->ptr + (offset - s->map->offset);
    const uint8_t *data =
        code - SOC_IRAM_FLASH_ADDRESS_LOW + SOC_DRAM_FLASH_ADDRESS_LOW;
    if (esp_cache_msync((void *)code, end - offset,
                        ESP_CACHE_MSYNC_FLAG_DIR_M2C |
                            ESP_CACHE_MSYNC_FLAG_TYPE_INST) != ESP_OK ||
        esp_cache_msync((void *)data, end - offset,
                        ESP_CACHE_MSYNC_FLAG_DIR_M2C |
                            ESP_CACHE_MSYNC_FLAG_TYPE_DATA) != ESP_OK) {
        unmap(s);
        return NULL;
    }
    return data + (s->w.module_offset - offset);
}

// Releases everything the module holds and frees it. Its deferred work runs
// with m NULL.
static void slot_free(slot_t *s) {
    ext_module_t *m = &s->m;
    for (size_t i = 0; i < sizeof(apis) / sizeof(apis[0]); i++) {
        if (apis[i]->stop) {
            apis[i]->stop(m);
        }
    }
    af_mod_clear(&m->mod);
    // run_command() sends a reply set before the handler returned.
    if (!m->in_command) {
        free(m->reply);
        m->reply = NULL;
    }
    if (m->env) {
        wasm_runtime_destroy_exec_env(m->env);
    }
    if (m->inst) {
        wasm_module_t module = wasm_runtime_get_module(m->inst);
        wasm_runtime_deinstantiate(m->inst);
        wasm_runtime_unload(module);
    }
    m->env = NULL;
    m->inst = NULL;
    s->running = false;
    unmap(s);
}

// The reason the last module stopped.
static af_wasm_reason_t stop_reason;

static void slot_stop(slot_t *s, af_wasm_reason_t reason) {
    stop_reason = reason;
    slot_free(s);
    set_status(s, AF_WASM_STATE_STOPPED, reason);
}

// Whether each import is an afx function this firmware has.
static bool imports_linked(const char *name, wasm_module_t module) {
    int32_t n = wasm_runtime_get_import_count(module);
    for (int32_t i = 0; i < n; i++) {
        wasm_import_t im;
        wasm_runtime_get_import_type(module, i, &im);
        if (im.kind != WASM_IMPORT_EXPORT_KIND_FUNC || !im.linked ||
            strcmp(im.module_name, "afx") != 0) {
            ESP_LOGW(TAG, "Extension %s imports %s.%s, which this firmware "
                     "doesn't have", name, im.module_name, im.name);
            return false;
        }
    }
    return true;
}

// Whether each export Airfrog calls has the type Airfrog calls it with.
static bool exports_typed(const char *name, ext_module_t *m) {
    for (int i = 0; i < EXT_EXPORTS; i++) {
        wasm_function_inst_t f = m->exports[i];
        wasm_valkind_t kinds[EXPORT_PARAMS_MAX];
        bool ok = !f || (wasm_func_get_result_count(f, m->inst) == 0 &&
                         wasm_func_get_param_count(f, m->inst) ==
                             exports[i].params);
        if (f && ok) {
            wasm_func_get_param_types(f, m->inst, kinds);
            for (uint32_t k = 0; k < exports[i].params; k++) {
                ok = ok && kinds[k] == WASM_I32;
            }
        }
        if (!ok) {
            ESP_LOGW(TAG, "Extension %s exports %s with another type", name,
                     exports[i].name);
            return false;
        }
    }
    return true;
}

// WAMR's load and instantiate failures are its text after a prefix that ends
// with ": ".
static af_wasm_reason_t load_reason(const char *error) {
    const char *why = strstr(error, ": ");
    why = why ? why + 2 : error;
    if (strncmp(why, "allocate ", 9) == 0) {
        return AF_WASM_REASON_NOT_ENOUGH_MEMORY;
    }
    if (strcmp(why, "unknown binary version") == 0) {
        return AF_WASM_REASON_OTHER_WAMR_VERSION;
    }
    return AF_WASM_REASON_INCOMPATIBLE_FIRMWARE;
}

// Loads and instantiates the module, whose image set_busy_if_wanted() has
// marked busy. Returns the reason it isn't started, or AF_WASM_REASON_NONE.
static af_wasm_reason_t slot_load(slot_t *s) {
    ext_module_t *m = &s->m;
    char error[128];
    const uint8_t *ptr = map(s);
    if (!ptr) {
        set_busy(s, false);
        ESP_LOGE(TAG, "Extension %s: module map failed", s->w.name);
        return AF_WASM_REASON_NOT_ENOUGH_MEMORY;
    }
    wasm_module_t module = wasm_runtime_load((uint8_t *)ptr, s->w.module_len,
                                             error, sizeof(error));
    if (!module) {
        unmap(s);
        ESP_LOGE(TAG, "Extension %s: %s", s->w.name, error);
        return load_reason(error);
    }
    if (!imports_linked(s->w.name, module)) {
        wasm_runtime_unload(module);
        unmap(s);
        return AF_WASM_REASON_INCOMPATIBLE_FIRMWARE;
    }
    m->inst = wasm_runtime_instantiate(module, EXEC_STACK, APP_HEAP, error,
                                       sizeof(error));
    if (!m->inst) {
        wasm_runtime_unload(module);
        unmap(s);
        ESP_LOGE(TAG, "Extension %s: %s", s->w.name, error);
        return load_reason(error);
    }
    s->running = true;
    m->env = wasm_runtime_create_exec_env(m->inst, EXEC_STACK);
    if (!m->env) {
        slot_free(s);
        return AF_WASM_REASON_NOT_ENOUGH_MEMORY;
    }
    wasm_runtime_set_native_stack_boundary(m->env, stack_limit);
    wasm_runtime_set_custom_data(m->inst, m);
    for (int i = 0; i < EXT_EXPORTS; i++) {
        m->exports[i] = wasm_runtime_lookup_function(m->inst, exports[i].name);
    }
    if (!m->exports[EXT_START]) {
        slot_free(s);
        ESP_LOGE(TAG, "Extension %s doesn't export afx_start", s->w.name);
        return AF_WASM_REASON_INCOMPATIBLE_FIRMWARE;
    }
    if (!exports_typed(s->w.name, m)) {
        slot_free(s);
        return AF_WASM_REASON_INCOMPATIBLE_FIRMWARE;
    }
    if (!ext_room(0)) {
        slot_free(s);
        return AF_WASM_REASON_NOT_ENOUGH_MEMORY;
    }
    return AF_WASM_REASON_NONE;
}

static void slot_start(slot_t *s) {
    if (recovery_boot) {
        set_busy(s, false);
        set_status(s, AF_WASM_STATE_NOT_STARTED, AF_WASM_REASON_RECOVERY_BOOT);
        return;
    }
    ext_module_t *m = &s->m;
    memset(m, 0, sizeof(*m));
    m->id = next_id++;
    strcpy(m->name, s->w.name);
    memcpy(m->ns, s->w.ns, AF_EXT_NS_MAX);
    size_t before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    af_wasm_reason_t reason = slot_load(s);
    if (reason != AF_WASM_REASON_NONE) {
        ESP_LOGW(TAG, "Extension %s not started (reason %d)", s->w.name,
                 (int)reason);
        set_status(s, AF_WASM_STATE_NOT_STARTED, reason);
        return;
    }
    ESP_LOGI(TAG, "Extension %s started, %d bytes, %u free", s->w.name,
             (int)(before - heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    set_status(s, AF_WASM_STATE_RUNNING, AF_WASM_REASON_NONE);
    uint32_t argv[1];
    ext_call(m, EXT_START, argv, NULL, 0, 0);
}

// ---------------------------------------------------------------------------
// Calls
// ---------------------------------------------------------------------------

// The scheduler adds to a task's counter when the task stops running. So the
// counter is up to date in the extension task after a yield, and in
// limit_expired(), which runs above the extension task on its core.
static configRUN_TIME_COUNTER_TYPE run_time(void) {
    TaskStatus_t st;
    vTaskGetInfo(task_handle, &st, pdFALSE, eInvalid);
    return st.ulRunTimeCounter;
}

// The callback can't have run longer than the wall time since the timer was
// started, so the timer is started again for the time the callback has left.
// When the idle task hasn't run for the watchdog's timeout, the watchdog's
// interrupt prints a register dump to the UART by polling, about 100 ms. That
// time is charged to the task it interrupted.
void esp_task_wdt_isr_user_handler(void) {
    if (xTaskGetCurrentTaskHandle() == task_handle) {
        atomic_store(&watchdog_hit, true);
    }
}

static void limit_expired(void *arg) {
    (void)arg;
    // The callback's time starts again after the watchdog's interrupt. The
    // watchdog fires at most once in its timeout, so a callback can't run
    // longer than twice the limit.
    if (atomic_exchange(&watchdog_hit, false)) {
        limit_start = run_time();
        esp_timer_start_once(limit_timer, CALL_LIMIT_US);
        return;
    }
    configRUN_TIME_COUNTER_TYPE used = run_time() - limit_start;
    if (used < CALL_LIMIT_US) {
        uint64_t left = CALL_LIMIT_US - used;
        esp_timer_start_once(limit_timer, left > CHECK_MIN_US ? left : CHECK_MIN_US);
        return;
    }
    atomic_store(&timed_out, true);
    wasm_runtime_terminate(calling);
    xSemaphoreGive(limit_fired);
}

static void drain_deferred(void);

bool ext_call(ext_module_t *m, ext_export_t e, uint32_t *argv,
              const void *data, uint32_t len, uint32_t data_arg) {
    slot_t *s = slot_of(m);
    wasm_function_inst_t f = m->exports[e];
    if (!f) {
        ESP_LOGE(TAG, "Extension %s doesn't export %s", m->name,
                 exports[e].name);
        slot_stop(s, AF_WASM_REASON_CRASHED);
        return false;
    }
    uint64_t app = 0;
    if (data) {
        void *p;
        app = wasm_runtime_module_malloc(m->inst, len ? len : 1, &p);
        if (!app) {
            ESP_LOGE(TAG, "Extension %s: %u bytes don't fit its heap",
                     m->name, (unsigned)len);
            slot_stop(s, AF_WASM_REASON_NOT_ENOUGH_MEMORY);
            return false;
        }
        memcpy(p, data, len);
        argv[data_arg] = (uint32_t)app;
    }
    calling = m->inst;
    atomic_store(&timed_out, false);
    atomic_store(&watchdog_hit, false);
    taskYIELD();
    // A context switch while the 64-bit counter is read can split it.
    do {
        limit_start = run_time();
    } while (limit_start != run_time());
    esp_timer_start_once(limit_timer, CALL_LIMIT_US);
    bool ok = wasm_runtime_call_wasm(m->env, f, exports[e].params, argv);
    if (esp_timer_stop(limit_timer) != ESP_OK) {
        // It has fired and terminated the call. Its callback runs on this
        // task's core above it, so it has finished.
        xSemaphoreTake(limit_fired, portMAX_DELAY);
    }
    if (app) {
        wasm_runtime_module_free(m->inst, app);
    }
    if (atomic_load(&timed_out)) {
        ESP_LOGW(TAG, "Extension %s stopped: %s ran over %d ms", m->name,
                 exports[e].name, CALL_LIMIT_MS);
        slot_stop(s, AF_WASM_REASON_TIMED_OUT);
    } else if (!ok) {
        ESP_LOGE(TAG, "Extension %s crashed in %s: %s", m->name,
                 exports[e].name, wasm_runtime_get_exception(m->inst));
        slot_stop(s, AF_WASM_REASON_CRASHED);
    } else if (m->stopping) {
        ESP_LOGI(TAG, "Extension %s stopped itself", m->name);
        slot_stop(s, AF_WASM_REASON_STOPPED_BY_EXTENSION);
    } else if (af_mod_idle(&m->mod)) {
        ESP_LOGI(TAG, "Extension %s stopped: nothing can call it", m->name);
        slot_stop(s, AF_WASM_REASON_STOPPED_BY_EXTENSION);
    }
    // run_command() sends the reply first.
    if (!m->in_command) {
        drain_deferred();
    }
    return s->running;
}

bool ext_call_done(ext_module_t *m, af_mod_fn_t fn, afx_err_t status,
                   const void *data, uint32_t len) {
    uint32_t argv[5] = {fn.fn, fn.ctx, (uint32_t)status, 0, len};
    return ext_call(m, EXT_CALL_DONE, argv, data, len, 3);
}

// ---------------------------------------------------------------------------
// Work
// ---------------------------------------------------------------------------

bool ext_post(void (*fn)(void *arg), void *arg) {
    work_t w = {fn, arg};
    return queue && xQueueSend(queue, &w, 0) == pdTRUE;
}

bool ext_defer(ext_module_t *m, void (*fn)(ext_module_t *m, void *arg),
               void *arg) {
    deferred_t *d = ext_room(sizeof(*d)) ? malloc(sizeof(*d)) : NULL;
    if (!d) {
        return false;
    }
    *d = (deferred_t){.id = m->id, .fn = fn, .arg = arg};
    if (deferred_tail) {
        deferred_tail->next = d;
    } else {
        deferred_head = d;
    }
    deferred_tail = d;
    return true;
}

static bool run_deferred(void) {
    deferred_t *d = deferred_head;
    if (!d) {
        return false;
    }
    deferred_head = d->next;
    if (!deferred_head) {
        deferred_tail = NULL;
    }
    d->fn(ext_module_by_id(d->id), d->arg);
    free(d);
    return true;
}

// Runs the deferred jobs, and those they defer, unless they are already
// running further up the stack.
static void drain_deferred(void) {
    if (draining) {
        return;
    }
    draining = true;
    while (run_deferred()) {
    }
    draining = false;
}

static bool run_timer(void) {
    int64_t now = ext_now_ms();
    for (size_t i = 0; i < AF_EXTENSIONS_MAX; i++) {
        af_mod_timer_t t;
        if (slots[i].running && af_mod_timer_due(&slots[i].m.mod, now, &t)) {
            uint32_t argv[3] = {t.fn.fn, t.fn.ctx, (uint32_t)t.handle};
            ext_call(&slots[i].m, EXT_CALL_TIMER, argv, NULL, 0, 0);
            return true;
        }
    }
    return false;
}

static bool run_polls(void) {
    bool busy_now = false;
    for (size_t i = 0; i < sizeof(apis) / sizeof(apis[0]); i++) {
        if (apis[i]->poll && apis[i]->poll()) {
            busy_now = true;
        }
    }
    return busy_now;
}

// Ticks until the next timer is due.
static TickType_t timer_wait(void) {
    int64_t next = INT64_MAX;
    for (size_t i = 0; i < AF_EXTENSIONS_MAX; i++) {
        int64_t due;
        if (slots[i].running && af_mod_timer_next(&slots[i].m.mod, &due) &&
            due < next) {
            next = due;
        }
    }
    if (next == INT64_MAX) {
        return portMAX_DELAY;
    }
    int64_t ms = next - ext_now_ms();
    return ms <= 0 ? 0 : pdMS_TO_TICKS(ms) + 1;
}

// ---------------------------------------------------------------------------
// Starting and stopping
// ---------------------------------------------------------------------------

// Stops every module that isn't wanted, then starts every wanted module that
// hasn't been started.
static void apply_wanted(void) {
    wanted_t *w = malloc(sizeof(wanted));
    if (!w) {
        atomic_store(&wanted_changed, true);
        return;
    }
    taskENTER_CRITICAL(&wanted_lock);
    size_t count = wanted_count;
    memcpy(w, wanted, sizeof(wanted));
    taskEXIT_CRITICAL(&wanted_lock);

    for (size_t i = 0; i < AF_EXTENSIONS_MAX; i++) {
        slot_t *s = &slots[i];
        if (!s->used) {
            continue;
        }
        bool keep = false;
        bool removed = true;
        for (size_t j = 0; j < count; j++) {
            keep = keep || (w[j].module && same(&s->w, &w[j]));
            removed = removed && (strcmp(s->w.name, w[j].name) != 0 ||
                                  strcmp(s->w.ns, w[j].ns) != 0);
        }
        if (keep) {
            continue;
        }
        if (s->running) {
            ESP_LOGI(TAG, "Extension %s stopped for its %s", s->w.name,
                     removed ? "removal" : "update");
            slot_free(s);
        }
        // A save the module made before its removal may have reached
        // flash after the store's task erased its values.
        if (removed) {
            af_ext_values_erase(s->w.ns);
        }
        clear_status(s);
        s->used = false;
    }
    for (size_t j = 0; j < count; j++) {
        bool started = !w[j].module;
        for (size_t i = 0; i < AF_EXTENSIONS_MAX; i++) {
            started = started || (slots[i].used && same(&slots[i].w, &w[j]));
        }
        for (size_t i = 0; i < AF_EXTENSIONS_MAX && !started; i++) {
            if (!slots[i].used) {
                slots[i].w = w[j];
                started = true;
                if (set_busy_if_wanted(&slots[i])) {
                    slots[i].used = true;
                    slot_start(&slots[i]);
                }
            }
        }
    }
    free(w);
}

void ext_rt_sync(const af_ext_store_t *store) {
    // Off the caller's stack. Calls don't overlap.
    static wanted_t w[AF_EXTENSIONS_MAX];
    size_t count = af_ext_count(store);
    for (size_t i = 0; i < count; i++) {
        wanted_t *e = &w[i];
        memset(e, 0, sizeof(*e));
        af_ext_entry_t entry;
        af_ext_entry(store, i, &entry);
        memcpy(e->name, entry.header + AF_EXT_IMAGE_HEAD + 2,
               af_get16(entry.header + AF_EXT_IMAGE_HEAD));
        memcpy(e->ns, store->exts[i].ns, AF_EXT_NS_MAX);
        af_ext_module_t mod;
        if (af_ext_module(store, i, &mod)) {
            e->module = true;
            e->image_offset = mod.image_offset;
            e->image_size = mod.image_size;
            e->module_offset = mod.module_offset;
            e->module_len = mod.module_len;
        }
    }
    taskENTER_CRITICAL(&wanted_lock);
    memcpy(wanted, w, sizeof(w[0]) * count);
    wanted_count = count;
    taskEXIT_CRITICAL(&wanted_lock);
    atomic_store(&wanted_changed, true);
    // Wakes the task. A full queue means the task is awake already.
    ext_post(NULL, NULL);
}

// Removes the module's clients that have disconnected, and calls its
// disconnect handler for each.
static void check_clients(ext_module_t *m, void *arg) {
    (void)arg;
    for (size_t i = m->mod.client_count; i-- > 0 && slot_of(m)->running;) {
        int32_t client = m->mod.clients[i];
        if (host->client(client) == EXT_CLIENT_OPEN) {
            continue;
        }
        af_mod_client_remove(&m->mod, client);
        if (m->mod.handler_set[AF_MOD_ON_DISCONNECT]) {
            af_mod_fn_t fn = m->mod.handler[AF_MOD_ON_DISCONNECT];
            uint32_t argv[3] = {fn.fn, fn.ctx, (uint32_t)client};
            ext_call(m, EXT_CALL_DISCONNECT, argv, NULL, 0, 0);
        }
    }
}

// ---------------------------------------------------------------------------
// The task
// ---------------------------------------------------------------------------

static void *task(void *arg) {
    (void)arg;
    wasm_runtime_init_thread_env();
    task_handle = xTaskGetCurrentTaskHandle();
    stack_limit = (uint8_t *)xTaskGetStackStart(NULL) + STACK_GUARD;
    int64_t waited_ms = ext_now_ms();
    int64_t idle_retry_ms = 0;
    for (;;) {
        ext_idle_time(&idle_retry_ms);
        drain_deferred();
        if (atomic_exchange(&wanted_changed, false)) {
            apply_wanted();
        }
        if (atomic_exchange(&clients_changed, false)) {
            ext_each(check_clients, NULL);
        }
        bool busy_now = run_timer();
        busy_now = run_polls() || busy_now;
        TickType_t wait = busy_now ? 0 : timer_wait();
        int64_t now = ext_now_ms();
        if (wait && !uxQueueMessagesWaiting(queue)) {
            waited_ms = now;
        } else if (now - waited_ms >= YIELD_MS) {
            vTaskDelay(1);
            waited_ms = ext_now_ms();
        }
        work_t w;
        if (xQueueReceive(queue, &w, wait) == pdTRUE && w.fn) {
            w.fn(w.arg);
        }
    }
    return NULL;
}

void ext_rt_recovery_boot(void) {
    recovery_boot = true;
}

esp_err_t ext_rt_start(const ext_host_t *h) {
    host = h;
    if (!af_ext_images()) {
        return ESP_ERR_NOT_FOUND;
    }
    RuntimeInitArgs args = {.mem_alloc_type = Alloc_With_System_Allocator};
    if (!wasm_runtime_full_init(&args)) {
        return ESP_ERR_NO_MEM;
    }
    for (size_t i = 0; i < sizeof(apis) / sizeof(apis[0]); i++) {
        if (!wasm_runtime_register_natives(
                "afx", apis[i]->natives, apis[i]->count)) {
            return ESP_ERR_NO_MEM;
        }
    }
    const esp_timer_create_args_t timer = {
        .callback = limit_expired,
        .name = "ext_limit",
    };
    for (int i = 0; i < CONFIG_FREERTOS_NUMBER_OF_CORES; i++) {
        atomic_store(&idle_ms[i], (unsigned)ext_now_ms());
        esp_err_t err = esp_register_freertos_idle_hook_for_cpu(idle_ran, i);
        if (err != ESP_OK) {
            return err;
        }
    }
    esp_err_t err = esp_timer_create(&timer, &limit_timer);
    if (err != ESP_OK) {
        return err;
    }
    limit_fired = xSemaphoreCreateBinary();
    queue = xQueueCreate(QUEUE_LEN, sizeof(work_t));
    if (!limit_fired || !queue) {
        return ESP_ERR_NO_MEM;
    }
    esp_pthread_cfg_t cfg = esp_pthread_get_default_config();
    cfg.stack_size = TASK_STACK;
    cfg.prio = TASK_PRIORITY;
    // limit_expired() reads the task's counter, which isn't up to date while
    // the task runs on another core.
    cfg.pin_to_core = 0;
    cfg.thread_name = "extensions";
    err = esp_pthread_set_cfg(&cfg);
    if (err != ESP_OK) {
        return err;
    }
    pthread_t t;
    int r = pthread_create(&t, NULL, task, NULL);
    cfg = esp_pthread_get_default_config();
    esp_pthread_set_cfg(&cfg);
    if (r != 0) {
        return ESP_ERR_NO_MEM;
    }
    pthread_detach(t);
    return ESP_OK;
}

// ---------------------------------------------------------------------------
// EXT_CMD and disconnections
// ---------------------------------------------------------------------------

typedef struct command {
    uint32_t session;
    char name[AF_EXT_NAME_MAX + 1];
    uint32_t len;
    uint8_t data[];
} command_t;

static void run_command(void *arg) {
    command_t *c = arg;
    // Clients that have disconnected leave room for this one.
    if (atomic_exchange(&clients_changed, false)) {
        ext_each(check_clients, NULL);
    }
    ext_module_t *m = ext_module_by_name(c->name, strlen(c->name));
    if (!m) {
        host->reply(c->session, AF_ERR_NOT_RUNNING, NULL, 0);
    } else if (!m->mod.handler_set[AF_MOD_ON_COMMAND]) {
        host->reply(c->session, AF_ERR_NOT_OFFERED, NULL, 0);
    } else {
        af_mod_fn_t fn = m->mod.handler[AF_MOD_ON_COMMAND];
        af_mod_client_add(&m->mod, (int32_t)c->session);
        // A client that disconnected before its command ran.
        if (host->client((int32_t)c->session) != EXT_CLIENT_OPEN) {
            atomic_store(&clients_changed, true);
        }
        uint32_t argv[5] = {fn.fn, fn.ctx, c->session, 0, c->len};
        m->in_command = true;
        bool running = ext_call(m, EXT_CALL_COMMAND, argv, c->data, c->len, 3);
        m->in_command = false;
        uint8_t *reply = m->reply;
        size_t len = m->reply_len;
        m->reply = NULL;
        m->reply_len = 0;
        // A module stopped by afx_stop() or because nothing can call it
        // has returned from the handler.
        if (!running && stop_reason != AF_WASM_REASON_STOPPED_BY_EXTENSION) {
            free(reply);
            host->reply(c->session, AF_ERR_NOT_RUNNING, NULL, 0);
        } else {
            if (!reply) {
                reply = malloc(AF_HEADER_LEN);
            }
            if (reply) {
                host->reply(c->session, 0, reply, len);
            } else {
                host->reply(c->session, AF_ERR_INTERNAL_ERROR, NULL, 0);
            }
        }
    }
    free(c);
}

// Whether the extension's module is running, or is to be started.
static bool running(const char *name, size_t len) {
    uint32_t offset = 0;
    bool wanted_now = false;
    taskENTER_CRITICAL(&wanted_lock);
    for (size_t i = 0; i < wanted_count; i++) {
        if (wanted[i].module && strlen(wanted[i].name) == len &&
            memcmp(wanted[i].name, name, len) == 0) {
            wanted_now = true;
            offset = wanted[i].image_offset;
        }
    }
    taskEXIT_CRITICAL(&wanted_lock);
    if (!wanted_now) {
        return false;
    }
    af_wasm_state_t state;
    af_wasm_reason_t reason;
    ext_rt_state(name, len, offset, &state, &reason);
    return state == AF_WASM_STATE_RUNNING ||
           (state == AF_WASM_STATE_NOT_STARTED && reason == AF_WASM_REASON_NONE);
}

af_err_t ext_rt_command(uint32_t session, const uint8_t *p, size_t len) {
    size_t name_len = af_get16(p);
    const char *name = (const char *)p + 2;
    if (!running(name, name_len)) {
        return AF_ERR_NOT_RUNNING;
    }
    size_t data_len = len - 2 - name_len;
    command_t *c = malloc(sizeof(*c) + data_len);
    if (!c) {
        return AF_ERR_INTERNAL_ERROR;
    }
    c->session = session;
    memcpy(c->name, name, name_len);
    c->name[name_len] = '\0';
    c->len = (uint32_t)data_len;
    memcpy(c->data, p + 2 + name_len, data_len);
    if (!ext_post(run_command, c)) {
        free(c);
        return AF_ERR_INTERNAL_ERROR;
    }
    return 0;
}

void ext_rt_disconnected(void) {
    atomic_store(&clients_changed, true);
    // Wakes the task. A full queue means the task is awake already.
    ext_post(NULL, NULL);
}
