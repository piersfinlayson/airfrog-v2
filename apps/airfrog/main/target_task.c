// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// PIN_J1_4_DRV and PIN_J1_6_DRV each drive an N-MOSFET's gate, and a high
// gate pulls the J1 pin low. board_init() leaves both gates low.

#include "target_task.h"

#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "i2c_bus.h"
#include "pins.h"
#include "probe.h"
#include "relay.h"
#if CONFIG_AIRFROG_QEMU_TARGET
#include "esp_flash.h"
#include "sim.h"
#endif

// The longest the task sleeps without polling the target.
#define POLL_MAX_MS 1000u
// Each session has at most one request in progress, extension modules at
// most AF_EXTENSIONS_MAX between them, and claim and settings changes take a
// few more places.
#define QUEUE_LEN (AF_MAX_SESSIONS + AF_EXTENSIONS_MAX + 4)

static const char *TAG = "target";

typedef enum msg_kind {
    MSG_JOB,
    MSG_CLAIM_ENDED,
    MSG_SETTINGS,
} msg_kind_t;

typedef struct msg {
    msg_kind_t kind;
    target_job_t *job;
    af_settings_t settings;
    uint32_t claim;
} msg_t;

static QueueHandle_t queue;
static target_done_t on_done;
static target_changed_t on_changed;
static af_target_t target;
static af_settings_t start_settings;
// The claim whose holder may have used lines, or 0. Requests and the ends of
// claims arrive from the HTTP server's task and the extension task, so the
// end of a claim can arrive after a request under the next.
static uint32_t lines_claim;

static portMUX_TYPE report_lock = portMUX_INITIALIZER_UNLOCKED;
static uint8_t report[AF_TARGET_LEN_MAX];
static size_t report_len;

static int64_t io_now_ms(void *ctx) {
    (void)ctx;
    return esp_timer_get_time() / 1000;
}

static void io_sleep_ms(void *ctx, uint32_t ms) {
    (void)ctx;
    TickType_t ticks = pdMS_TO_TICKS(ms);
    vTaskDelay(ticks ? ticks : 1);
}

static void float_pin(int pin) {
    const gpio_config_t cfg = {
        .pin_bit_mask = 1ull << pin,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&cfg);
}

// ---------------------------------------------------------------------------
// I2C
// ---------------------------------------------------------------------------

static const af_bus_t *io_i2c(void *ctx, af_line_t sda) {
    (void)ctx;
    return i2c_bus(sda == AF_LINE_J1_10);
}

static void io_i2c_stop(void *ctx) {
    (void)ctx;
    i2c_bus_stop();
}

// ---------------------------------------------------------------------------
// SWD
// ---------------------------------------------------------------------------

#if CONFIG_AIRFROG_QEMU_TARGET
// swdhost's simulated RP2350 stands in for the target, starting in its
// bootloader with erased flash. Its flash is above Airfrog's 4 MB, in the 8 MB
// flash sdkconfig.qemu sets, because it is larger than RAM allows. RESET with
// J1-4 boots it, into its bootloader when J1-6 is low.
#define SIM_FLASH_OFFSET 0x400000u
// Programming reads, clears bits and writes back this much at a time.
#define SIM_PROGRAM_CHUNK 256u
static bool sim_run_low;
static bool sim_boot_low;

void sim_flash_read(uint32_t off, uint8_t *buf, uint32_t len) {
    ESP_ERROR_CHECK(esp_flash_read(NULL, buf, SIM_FLASH_OFFSET + off, len));
}

void sim_flash_program(uint32_t off, const uint8_t *buf, uint32_t len) {
    uint8_t old[SIM_PROGRAM_CHUNK];
    for (uint32_t done = 0; done < len;) {
        uint32_t n = len - done < sizeof(old) ? len - done : sizeof(old);
        sim_flash_read(off + done, old, n);
        for (uint32_t i = 0; i < n; i++) {
            old[i] &= buf[done + i];
        }
        ESP_ERROR_CHECK(
            esp_flash_write(NULL, old, SIM_FLASH_OFFSET + off + done, n));
        done += n;
    }
}

void sim_flash_erase(uint32_t off, uint32_t len) {
    ESP_ERROR_CHECK(esp_flash_erase_region(NULL, SIM_FLASH_OFFSET + off, len));
}

static void sim_start(void) {
    uint32_t size = 0;
    esp_flash_get_size(NULL, &size);
    assert(size >= SIM_FLASH_OFFSET + SIM_FLASH_SIZE);
    sim_reset();
    sim_boot(SIM_BOOT_BOOTSEL);
    sim_flash_erase(0, SIM_FLASH_SIZE);
}

static void sim_line(af_line_t line, af_pin_level_t level) {
    bool low = level == AF_PIN_LEVEL_LOW;
    if (line == AF_LINE_J1_6) {
        sim_boot_low = low;
    } else if (line == AF_LINE_J1_4) {
        if (sim_run_low && !low) {
            bool bootsel = sim_boot_low || !sim_flash_bootable();
            sim_boot(bootsel ? SIM_BOOT_BOOTSEL : SIM_BOOT_FLASH);
        }
        sim_run_low = low;
    }
}

static const swd_port_t *io_swd_start(void *ctx) {
    (void)ctx;
    return &sim.port;
}

static void io_swd_stop(void *ctx) {
    (void)ctx;
}
#else
static void sim_start(void) {
}

static void sim_line(af_line_t line, af_pin_level_t level) {
    (void)line;
    (void)level;
}

static const swd_port_t *io_swd_start(void *ctx) {
    (void)ctx;
    return probe_port(PROBE_KHZ_DEFAULT);
}

static void io_swd_stop(void *ctx) {
    (void)ctx;
    probe_release();
}
#endif

// ---------------------------------------------------------------------------
// Lines
// ---------------------------------------------------------------------------

static int line_gpio(af_line_t line) {
    switch (line) {
    case AF_LINE_J1_3:
        return PIN_J1_3;
    case AF_LINE_J1_4:
        return PIN_J1_4_DRV;
    case AF_LINE_J1_5:
        return PIN_J1_5;
    case AF_LINE_J1_6:
        return PIN_J1_6_DRV;
    case AF_LINE_J1_8:
        return PIN_J1_8;
    case AF_LINE_J1_10:
        return PIN_J1_10;
    case AF_LINE_J2_6:
        return PIN_J2_6;
    case AF_LINE_J2_7:
        return PIN_J2_7;
    case AF_LINE_J2_8:
        return PIN_J2_8;
    default:
        return -1;
    }
}

static void io_line_set(void *ctx, af_line_t line, af_pin_level_t level) {
    (void)ctx;
    int pin = line_gpio(line);
    if (pin < 0) {
        return;
    }
    sim_line(line, level);
    if (line == AF_LINE_J1_4 || line == AF_LINE_J1_6) {
        gpio_set_level(pin, level == AF_PIN_LEVEL_LOW ? 1 : 0);
        return;
    }
    if (level == AF_PIN_LEVEL_RELEASED) {
        float_pin(pin);
        return;
    }
    // The level is set before the output is enabled, so the pin doesn't
    // glitch to the other level.
    gpio_set_level(pin, level == AF_PIN_LEVEL_HIGH ? 1 : 0);
    gpio_set_direction(pin, GPIO_MODE_INPUT_OUTPUT);
}

static af_pin_level_t io_line_get(void *ctx, af_line_t line) {
    (void)ctx;
    int pin = line_gpio(line);
    return pin >= 0 && gpio_get_level(pin) ? AF_PIN_LEVEL_HIGH
                                           : AF_PIN_LEVEL_LOW;
}

static void io_console(void *ctx, bool on) {
    (void)ctx;
    if (on) {
        uart_set_pin(CONFIG_ESP_CONSOLE_UART_NUM, PIN_J2_8, PIN_J2_7,
                     UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
        ESP_LOGI(TAG, "Console on J2-7 and J2-8");
    } else {
        ESP_LOGI(TAG, "Console off. J2-7 or J2-8 in use by a client");
        float_pin(PIN_J2_7);
        float_pin(PIN_J2_8);
    }
}

// ---------------------------------------------------------------------------
// The task
// ---------------------------------------------------------------------------

static void io_changed(void *ctx) {
    (void)ctx;
    taskENTER_CRITICAL(&report_lock);
    report_len = af_target_report(&target, report);
    taskEXIT_CRITICAL(&report_lock);
    on_changed();
}

static const af_io_t io = {
    .swd_start = io_swd_start,
    .swd_stop = io_swd_stop,
    .i2c = io_i2c,
    .i2c_stop = io_i2c_stop,
    .line_set = io_line_set,
    .line_get = io_line_get,
    .console = io_console,
    .now_ms = io_now_ms,
    .sleep_ms = io_sleep_ms,
    .changed = io_changed,
};

static bool job_gone(void *ctx) {
    return atomic_load(&((target_job_t *)ctx)->gone);
}

static void target_task(void *arg) {
    (void)arg;
    sim_start();
    af_target_init(&target, &io, &start_settings);
    for (;;) {
        uint32_t wait = af_target_poll(&target, POLL_MAX_MS);
        msg_t m;
        if (!xQueueReceive(queue, &m, pdMS_TO_TICKS(wait))) {
            continue;
        }
        switch (m.kind) {
        case MSG_JOB:
            if (m.job->claim && m.job->claim != lines_claim) {
                if (lines_claim) {
                    af_target_claim_ended(&target);
                }
                lines_claim = m.job->claim;
            }
            af_target_run(&target, &m.job->job);
            on_done(m.job);
            af_target_after(&target);
            break;
        case MSG_CLAIM_ENDED:
            if (m.claim && m.claim == lines_claim) {
                af_target_claim_ended(&target);
                lines_claim = 0;
            }
            break;
        case MSG_SETTINGS:
            af_target_set_settings(&target, &m.settings);
            break;
        }
    }
}

size_t target_report(uint8_t *out) {
    taskENTER_CRITICAL(&report_lock);
    size_t n = report_len;
    memcpy(out, report, n);
    taskEXIT_CRITICAL(&report_lock);
    return n;
}

uint32_t target_active_board(void) {
    return af_target_active_board(&target);
}

static void send(const msg_t *m) {
    if (xQueueSend(queue, m, portMAX_DELAY) != pdTRUE) {
        ESP_LOGE(TAG, "Queue full");
    }
}

void target_claim_ended(uint32_t claim) {
    const msg_t m = {.kind = MSG_CLAIM_ENDED, .claim = claim};
    send(&m);
}

void target_settings(const af_settings_t *settings) {
    const msg_t m = {.kind = MSG_SETTINGS, .settings = *settings};
    send(&m);
}

target_job_t *target_job_new(uint16_t type, const uint8_t *req, size_t len) {
    size_t reply = AF_MAX_REPLY;
    target_job_t *job = calloc(1, sizeof(*job) + reply + len);
    if (!job) {
        return NULL;
    }
    atomic_init(&job->gone, false);
    job->msg = (uint8_t *)(job + 1);
    uint8_t *copy = job->msg + reply;
    memcpy(copy, req, len);
    job->job.type = type;
    job->job.req = copy;
    job->job.len = len;
    job->job.reply = job->msg + AF_HEADER_LEN;
    job->job.gone = job_gone;
    job->job.gone_ctx = job;
    return job;
}

void target_job_free(target_job_t *job) {
    free(job);
}

bool target_submit(target_job_t *job) {
    const msg_t m = {.kind = MSG_JOB, .job = job};
    return xQueueSend(queue, &m, 0) == pdTRUE;
}

esp_err_t target_start(const af_settings_t *settings, target_done_t done,
                       target_changed_t changed) {
    on_done = done;
    on_changed = changed;
    start_settings = *settings;
    queue = xQueueCreate(QUEUE_LEN, sizeof(msg_t));
    if (!queue) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(target_task, "target", 6144, NULL, 6, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
