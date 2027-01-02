// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Identification runs in numbered stages: 1 debug port, 2 MCU, 3 memory access,
// 4 MCU checks, 5 firmware over SWD, 6 release, 7 firmware's own protocol.
// Every SWD connection is made afresh, so the PICOBOOT services' own connections are forgotten
// whenever another one has used the wire.

#include "target.h"

#include <string.h>

// Armv6-M, Armv7-M and Armv8-M ARM B3.2.
#define CM_VTOR 0xE000ED08u
#define CM_DHCSR 0xE000EDF0u
#define CM_ID_PFR1 0xE000ED44u
#define ID_PFR1_SECURITY 0xF0u

// RP2350 datasheet 13.10, OTP ARCHSEL_STATUS. Bit 0 set means core 0 is
// RISC-V.
#define RP2350_ARCHSEL_STATUS 0x4012015Cu

#define DPIDR_VERSION(v) (((v) >> 12) & 0xFu)

#define TIME_MAX_MS 10000u

// PICOBOOT command packets, RP2040 datasheet 2.8.5 and RP2350 datasheet
// 5.6.4.
#define PB_CMD_ID 8u
#define PB_TRANSFER 12u
#define PB_ARGS 16u
#define PB_REBOOT 0x02u
#define PB_REBOOT2 0x0Au
#define PB_DIR_IN 0x80u
#define PB_STATUS_CODE 4u

// RBCP_RESET's GROUP byte.
#define RBCP_GROUP_RESET 0xAAu

// How long after a PICOBOOT command over SWD Airfrog stops driving SWD.
#define SWD_IDLE_MS 1000u

// How long the target task sleeps between the blocks of a flash erase.
#define ERASE_YIELD_MS 10u

#define CHUNK_WORDS 64u
#define DISCOVER_MAX 8u

typedef struct dp {
    swd_t swd;
    swd_ap_t ap;
} dp_t;

static int64_t now(const af_target_t *t) {
    return t->io->now_ms(t->io->ctx);
}

static bool timed_out(const af_target_t *t) {
    return t->deadline_ms >= 0 && now(t) >= t->deadline_ms;
}

static bool cancelled(void *ctx) {
    af_target_t *t = ctx;
    if (t->job && t->job->gone && t->job->gone(t->job->gone_ctx)) {
        return true;
    }
    return timed_out(t);
}

// Polled between the blocks of a flash erase. A boot ROM call polls SWD
// without sleeping, so the sleep lets the idle task and the web server run.
static bool cancelled_swd(void *ctx) {
    af_target_t *t = ctx;
    t->io->sleep_ms(t->io->ctx, ERASE_YIELD_MS);
    return cancelled(ctx);
}

// ---------------------------------------------------------------------------
// The I2C bus, with the request's cancellation
// ---------------------------------------------------------------------------

static bool bus_write(void *ctx, uint8_t ptr, const uint8_t *data,
                      size_t len) {
    const af_bus_t *in = ((af_target_t *)ctx)->inner;
    return in->write(in->ctx, ptr, data, len);
}

static bool bus_read(void *ctx, uint8_t ptr, uint8_t *buf, size_t len) {
    const af_bus_t *in = ((af_target_t *)ctx)->inner;
    return in->read(in->ctx, ptr, buf, len);
}

static void bus_recover(void *ctx) {
    const af_bus_t *in = ((af_target_t *)ctx)->inner;
    in->recover(in->ctx);
}

static int64_t bus_now(void *ctx) {
    return now(ctx);
}

static void bus_sleep(void *ctx, uint32_t ms) {
    const af_target_t *t = ctx;
    t->io->sleep_ms(t->io->ctx, ms);
}

static const af_bus_t *bus_on(af_target_t *t, af_line_t sda) {
    t->inner = t->io->i2c(t->io->ctx, sda);
    if (!t->inner) {
        return NULL;
    }
    t->bus = (af_bus_t){t,         bus_write, bus_read, bus_recover,
                        bus_now,   bus_sleep, cancelled};
    return &t->bus;
}

// ---------------------------------------------------------------------------
// TARGET
// ---------------------------------------------------------------------------

static uint32_t active_board(const af_target_t *t) {
    if (t->settings.board) {
        return t->settings.board;
    }
    return t->identifying ? 0 : t->found.board;
}

static uint16_t window_len(const af_target_t *t) {
    return t->settings.boot_window_ms == AF_BOOT_WINDOW_AUTO
               ? af_boot_window_auto()
               : t->settings.boot_window_ms;
}

typedef struct entry {
    uint16_t service;
    uint16_t op;
} entry_t;

static void add(entry_t *list, size_t *n, uint16_t service, uint16_t op) {
    size_t i = *n;
    while (i > 0 && (list[i - 1].service > service ||
                     (list[i - 1].service == service && list[i - 1].op > op))) {
        list[i] = list[i - 1];
        i--;
    }
    list[i] = (entry_t){service, op};
    (*n)++;
}

static size_t services(const af_target_t *t, entry_t *list) {
    size_t n = 0;
    uint32_t board = active_board(t);
    bool reset = af_board_role(board, AF_PIN_ROLE_RESET) != NULL;
    bool boot = reset && af_board_role(board, AF_PIN_ROLE_BOOT) != NULL;
    if (boot) {
        add(list, &n, AF_SVC_RESET, AF_OP_ALL);
    } else {
        if (reset) {
            add(list, &n, AF_SVC_RESET, AF_OP_RESET_RESET);
        }
        add(list, &n, AF_SVC_RESET, AF_OP_RESET_RESET_PINS);
    }
    add(list, &n, AF_SVC_GPIO, AF_OP_ALL);
    if (t->identifying) {
        return n;
    }
    const af_found_t *f = &t->found;
    if (f->swd & AF_TARGET_SWD_MEMORY) {
        add(list, &n, AF_SVC_SWD_MEMORY, AF_OP_ALL);
    }
    if (f->mcu && f->boot_rom && f->mcu->picoboot) {
        add(list, &n, f->mcu->picoboot, AF_OP_ALL);
    }
    const af_firmware_rule_t *fw = af_firmware_find(f->firmware);
    for (size_t i = 0; fw && f->protocol && i < fw->service_count; i++) {
        add(list, &n, fw->services[i], AF_OP_ALL);
    }
    return n;
}

static size_t build_report(const af_target_t *t, uint8_t *out) {
    entry_t list[AF_SERVICES_MAX];
    size_t n = services(t, list);
    const af_found_t *f = &t->found;
    bool idle = !t->identifying;
    af_put16(out + AF_TARGET_STATE_OFFSET,
             idle ? AF_TARGET_STATE_IDENTIFIED : AF_TARGET_STATE_IDENTIFYING);
    af_put16(out + AF_TARGET_SWD_OFFSET, idle ? f->swd : 0);
    af_put32(out + AF_TARGET_TARGETID_OFFSET, idle ? f->targetid : 0);
    af_put32(out + AF_TARGET_FIRMWARE_OFFSET, idle ? f->firmware : 0);
    af_put16(out + AF_TARGET_FW_FLAGS_OFFSET,
             idle && f->running ? AF_TARGET_FW_FLAG_RUNNING : 0);
    af_put16(out + AF_TARGET_HEAD, (uint16_t)(AF_SERVICE_ENTRY_LEN * n));
    uint8_t *entries = out + AF_TARGET_HEAD + 2;
    for (size_t i = 0; i < n; i++) {
        uint8_t *e = entries + AF_SERVICE_ENTRY_LEN * i;
        af_put16(e + AF_SERVICE_ENTRY_SERVICE_OFFSET, list[i].service);
        af_put16(e + AF_SERVICE_ENTRY_OPERATION_OFFSET, list[i].op);
    }
    return AF_TARGET_HEAD + 2 + AF_SERVICE_ENTRY_LEN * n;
}

static void publish(af_target_t *t) {
    uint8_t report[AF_TARGET_LEN_MAX];
    size_t n = build_report(t, report);
    atomic_store(&t->active_board, active_board(t));
    if (n != t->report_len || memcmp(report, t->report, n) != 0) {
        memcpy(t->report, report, n);
        t->report_len = n;
        t->io->changed(t->io->ctx);
    }
}

size_t af_target_report(const af_target_t *t, uint8_t *out) {
    memcpy(out, t->report, t->report_len);
    return t->report_len;
}

uint32_t af_target_active_board(af_target_t *t) {
    return atomic_load(&t->active_board);
}

// ---------------------------------------------------------------------------
// Airfrog's use of SWD and I2C
// ---------------------------------------------------------------------------

static void forget_connections(af_target_t *t) {
    af_bootrom_release(&t->rp2350);
    af_rp2040_release(&t->rp2040);
}

static void swd_stop(af_target_t *t) {
    forget_connections(t);
    t->io->swd_stop(t->io->ctx);
    t->swd_idle_ms = -1;
}

static void stop_all(af_target_t *t) {
    swd_stop(t);
    t->io->i2c_stop(t->io->ctx);
}

static void schedule_check(af_target_t *t) {
    t->next_check_ms = now(t) + t->settings.change_check_ms;
}

// The target has reset, or may have, delay_ms from now.
static void reset_detected(af_target_t *t, uint32_t delay_ms) {
    stop_all(t);
    t->identifying = true;
    publish(t);
    t->window_ms = now(t) + delay_ms + window_len(t);
}

// ---------------------------------------------------------------------------
// Identification
// ---------------------------------------------------------------------------

// Stage 1, the debug port.
static bool stage_dp(af_target_t *t, dp_t *d, af_found_t *f) {
    f->swd = AF_TARGET_SWD_CHECKED;
    forget_connections(t);
    const swd_port_t *port = t->io->swd_start(t->io->ctx);
    if (!port) {
        return false;
    }
    if (swd_connect(&d->swd, port, &f->dpidr) != SWD_OK) {
        size_t i = 0;
        for (; i < af_mcu_count; i++) {
            uint32_t sel = af_mcus[i].targetsel;
            if (sel && swd_connect_multidrop(&d->swd, port, sel, &f->dpidr) ==
                           SWD_OK) {
                f->targetsel = sel;
                break;
            }
        }
        if (i == af_mcu_count) {
            return false;
        }
    }
    f->swd |= AF_TARGET_SWD_RESPONDED;
    return true;
}

// Stage 2, the MCU, where the debug port has TARGETID.
static void stage_mcu(dp_t *d, af_found_t *f) {
    if (DPIDR_VERSION(f->dpidr) >= 2 &&
        swd_dp_read(&d->swd, SWD_DP_TARGETID, &f->targetid) != SWD_OK) {
        f->targetid = 0;
    }
    f->mcu = af_mcu_find(f->targetid);
}

// The first MEM-AP on an ADIv6 debug port of an MCU without rules.
static uint64_t discover_ap(dp_t *d) {
    swd_component_t list[DISCOVER_MAX];
    size_t n = 0;
    swd_discover(&d->swd, list, DISCOVER_MAX, &n);
    for (size_t i = 0; i < n; i++) {
        if (list[i].idr && swd_ap_init(&d->ap, &d->swd, list[i].addr) ==
                               SWD_OK) {
            return list[i].addr;
        }
    }
    return SWD_NO_AP;
}

// Stage 3, memory access.
static bool stage_memory(dp_t *d, af_found_t *f) {
    if (swd_power_up(&d->swd) != SWD_OK) {
        return false;
    }
    uint64_t ap = 0;
    if (DPIDR_VERSION(f->dpidr) >= 3) {
        ap = f->mcu && f->mcu->ap ? f->mcu->ap : discover_ap(d);
    }
    bool device_en;
    bool sdevice_en;
    if (ap == SWD_NO_AP || swd_ap_init(&d->ap, &d->swd, ap) != SWD_OK ||
        swd_ap_enabled(&d->ap, &device_en, &sdevice_en) != SWD_OK) {
        return false;
    }
    f->ap = ap;
    if (!device_en) {
        return false;
    }
    f->swd |= AF_TARGET_SWD_DEBUG_ENABLED;
    uint32_t pfr1;
    swd_err_t err = swd_mem_read32(&d->ap, CM_ID_PFR1, &pfr1);
    if (err != SWD_OK && !sdevice_en) {
        swd_ap_set_nonsecure(&d->ap, true);
        err = swd_mem_read32(&d->ap, CM_ID_PFR1, &pfr1);
    }
    if (err != SWD_OK) {
        return false;
    }
    f->swd |= AF_TARGET_SWD_MEMORY;
    if (pfr1 & ID_PFR1_SECURITY) {
        f->swd |= AF_TARGET_SWD_SECURE_STATE;
        if (sdevice_en) {
            f->swd |= AF_TARGET_SWD_SECURE_ACCESS;
        } else {
            swd_ap_set_nonsecure(&d->ap, true);
        }
    }
    uint16_t designer;
    uint16_t part;
    uint8_t rev;
    if (DPIDR_VERSION(f->dpidr) < 2 &&
        swd_ap_rom_id(&d->ap, &designer, &part, &rev) == SWD_OK) {
        f->targetid = (uint32_t)rev << 28 | (uint32_t)part << 12 |
                      (uint32_t)designer << 1 | 1u;
        f->mcu = af_mcu_find(f->targetid);
    }
    return true;
}

// Stage 4, the checks of an MCU with a boot ROM.
static void stage_mcu_checks(dp_t *d, af_found_t *f) {
    const af_mcu_t *m = f->mcu;
    if (!m || !m->boot_rom_end || !(f->swd & AF_TARGET_SWD_MEMORY)) {
        return;
    }
    if (m->secure_boot_rom) {
        uint32_t arch;
        if (!(f->swd & AF_TARGET_SWD_SECURE_ACCESS) ||
            swd_mem_read32(&d->ap, RP2350_ARCHSEL_STATUS, &arch) != SWD_OK ||
            (arch & 1u)) {
            return;
        }
    }
    if (swd_mem_read32(&d->ap, CM_VTOR, &f->vtor) != SWD_OK) {
        return;
    }
    f->mcu_checked = true;
    f->boot_rom = f->vtor < m->boot_rom_end;
    // Clears the record of the reset into the boot ROM, so that the boot
    // ROM's change check detects only later resets.
    uint32_t dhcsr;
    if (f->boot_rom && m->id == AF_MCU_RP2350) {
        swd_mem_read32(&d->ap, CM_DHCSR, &dhcsr);
    }
}

// Reads any bytes of target memory with word accesses.
static swd_err_t read_bytes(const swd_ap_t *ap, uint32_t addr, uint8_t *out,
                            size_t len) {
    uint32_t words[CHUNK_WORDS];
    uint32_t a = addr & ~3u;
    size_t skip = addr & 3u;
    while (len) {
        size_t n = (skip + len + 3u) / 4u;
        n = n < CHUNK_WORDS ? n : CHUNK_WORDS;
        swd_err_t err = swd_mem_read_block(ap, a, words, n);
        if (err != SWD_OK) {
            return err;
        }
        for (size_t i = skip; i < n * 4u && len; i++, len--) {
            *out++ = (uint8_t)(words[i / 4u] >> (8u * (i % 4u)));
        }
        a += (uint32_t)(n * 4u);
        skip = 0;
    }
    return SWD_OK;
}

static bool firmware_read(void *ctx, uint32_t addr, uint8_t *buf,
                          size_t len) {
    return read_bytes(&((dp_t *)ctx)->ap, addr, buf, len) == SWD_OK;
}

// Stage 5, firmware over SWD.
static void stage_firmware(dp_t *d, af_found_t *f) {
    if (!f->mcu_checked) {
        return;
    }
    f->firmware = af_firmware_swd_check(f->mcu->id, firmware_read, d,
                                        &f->board);
    const af_firmware_rule_t *fw = af_firmware_find(f->firmware);
    f->running = fw && fw->vector_table && f->vtor == fw->vector_table;
}

// Stages 1 to 4, or to 5 with firmware set. Returns whether the debug port
// responded. The caller then runs stage 6.
static bool swd_stages(af_target_t *t, dp_t *d, af_found_t *f,
                       bool firmware) {
    if (!stage_dp(t, d, f)) {
        return false;
    }
    stage_mcu(d, f);
    if (stage_memory(d, f)) {
        stage_mcu_checks(d, f);
        if (firmware) {
            stage_firmware(d, f);
        }
    }
    return true;
}

// Stage 6, release.
static void stage_release(af_target_t *t, dp_t *d, bool connected) {
    if (connected) {
        swd_power_down(&d->swd);
    }
    t->io->swd_stop(t->io->ctx);
}

// The ORICP identity check on sda, or on either line when sda is
// AF_LINE_NONE.
static af_identify_result_t oricp_check(af_target_t *t, af_line_t sda,
                                        af_line_t *found) {
    if (t->owned & AF_LINES_I2C) {
        return AF_IDENTIFY_RESULT_NO_RESPONSE;
    }
    af_line_t lines[2] = {sda, AF_LINE_NONE};
    if (sda == AF_LINE_NONE) {
        lines[0] = AF_LINE_J1_10;
        lines[1] = AF_LINE_J1_8;
    }
    af_identify_result_t result = AF_IDENTIFY_RESULT_NO_RESPONSE;
    for (unsigned i = 0; i < 2 && lines[i] != AF_LINE_NONE; i++) {
        const af_bus_t *bus = bus_on(t, lines[i]);
        af_identity_t id = bus ? af_identity(bus) : AF_IDENTITY_NONE;
        if (id == AF_IDENTITY_MATCH) {
            *found = lines[i];
            return AF_IDENTIFY_RESULT_MATCHED;
        }
        if (id == AF_IDENTITY_OTHER) {
            result = AF_IDENTIFY_RESULT_OTHER;
        }
    }
    return result;
}

// Stage 7, the firmware's own protocol.
static void stage_protocol(af_target_t *t, af_found_t *f) {
    const af_firmware_rule_t *fw = af_firmware_find(f->firmware);
    if (f->running && fw && fw->oricp) {
        f->protocol = oricp_check(t, af_oricp_sda(f->board), &f->sda) ==
                      AF_IDENTIFY_RESULT_MATCHED;
    }
}

static void identify(af_target_t *t, uint16_t flags, const uint8_t *list,
                     size_t count, uint8_t *results) {
    af_found_t f = {0};
    if (!(flags & AF_IDENTIFY_FLAG_NO_SWD) && !(t->owned & AF_LINES_SWD)) {
        dp_t d;
        stage_release(t, &d, swd_stages(t, &d, &f, true));
    }
    if (!(flags & AF_IDENTIFY_FLAG_NO_FIRMWARE_PROTOCOL)) {
        stage_protocol(t, &f);
    }
    // A hung target's firmware can't always be read, and resetting it requires
    // the board.
    if (!f.board && (f.swd & AF_TARGET_SWD_RESPONDED) &&
        f.targetid == t->found.targetid) {
        f.board = t->found.board;
    }
    bool matched = false;
    for (size_t i = 0; i < count; i++) {
        uint32_t id = af_get32(list + 4 * i);
        af_identify_result_t r = AF_IDENTIFY_RESULT_NOT_CHECKED;
        af_line_t sda = AF_LINE_NONE;
        if (!matched) {
            uint32_t board = id == f.firmware ? f.board : 0;
            r = oricp_check(t, af_oricp_sda(board), &sda);
        }
        if (r == AF_IDENTIFY_RESULT_MATCHED) {
            matched = true;
            if (id != f.firmware) {
                f.board = 0;
            }
            f.firmware = id;
            f.running = true;
            f.protocol = true;
            f.sda = sda;
        }
        af_put16(results + 2 * i, r);
    }
    t->found = f;
}

static void identified(af_target_t *t) {
    t->identifying = false;
    publish(t);
    schedule_check(t);
}

// ---------------------------------------------------------------------------
// Change checks
// ---------------------------------------------------------------------------

static bool swd_changed(af_target_t *t) {
    const af_found_t *f = &t->found;
    af_found_t g = {0};
    dp_t d;
    bool changed;
    if (!stage_dp(t, &d, &g)) {
        changed = (f->swd & AF_TARGET_SWD_RESPONDED) != 0;
        stage_release(t, &d, false);
        return changed;
    }
    if (!(f->swd & AF_TARGET_SWD_RESPONDED)) {
        stage_release(t, &d, true);
        return true;
    }
    stage_mcu(&d, &g);
    if (f->mcu || DPIDR_VERSION(g.dpidr) < 2) {
        if (stage_memory(&d, &g)) {
            stage_mcu_checks(&d, &g);
        }
    }
    if (f->mcu) {
        changed = g.swd != f->swd || g.targetid != f->targetid ||
                  g.mcu_checked != f->mcu_checked || g.boot_rom != f->boot_rom;
    } else {
        changed = g.dpidr != f->dpidr || g.targetid != f->targetid;
    }
    stage_release(t, &d, true);
    return changed;
}

static bool change_found(af_target_t *t) {
    const af_found_t *f = &t->found;
    const af_firmware_rule_t *fw = af_firmware_find(f->firmware);
    bool swd_allowed = !(t->owned & AF_LINES_SWD) &&
                       !(f->running && fw && !fw->swd_change_checks);
    if (f->protocol) {
        if (!(t->owned & AF_LINES_I2C)) {
            const af_bus_t *bus = bus_on(t, f->sda);
            if (!bus || af_identity(bus) != AF_IDENTITY_MATCH) {
                return true;
            }
        }
        return swd_allowed && swd_changed(t);
    }
    if (!swd_allowed) {
        return false;
    }
    if (f->mcu && f->mcu->id == AF_MCU_RP2350 && f->boot_rom) {
        const swd_port_t *port = t->io->swd_start(t->io->ctx);
        bool changed = !port ||
                       af_bootrom_probe(&t->rp2350, port) != AF_CORE0_BOOTROM;
        swd_stop(t);
        return changed;
    }
    return swd_changed(t);
}

static void change_check(af_target_t *t) {
    if (change_found(t)) {
        reset_detected(t, 0);
    } else {
        schedule_check(t);
    }
}

// ---------------------------------------------------------------------------
// Public
// ---------------------------------------------------------------------------

void af_target_init(af_target_t *t, const af_io_t *io,
                    const af_settings_t *settings) {
    memset(t, 0, sizeof(*t));
    t->io = io;
    t->settings = *settings;
    t->deadline_ms = -1;
    t->swd_idle_ms = -1;
    atomic_init(&t->active_board, 0);
    reset_detected(t, 0);
}

void af_target_set_settings(af_target_t *t, const af_settings_t *settings) {
    bool checks_on = !t->settings.change_check_ms && settings->change_check_ms;
    t->settings = *settings;
    if (checks_on) {
        schedule_check(t);
    }
    publish(t);
}

uint32_t af_target_poll(af_target_t *t, uint32_t max_ms) {
    int64_t n = now(t);
    // A claim holder using an SWD line has it until the claim ends.
    if (t->swd_idle_ms >= 0 && n >= t->swd_idle_ms &&
        !(t->owned & AF_LINES_SWD)) {
        swd_stop(t);
    }
    if (t->window_ms >= 0) {
        if (n < t->window_ms) {
            int64_t wait = t->window_ms - n;
            return wait < max_ms ? (uint32_t)wait : max_ms;
        }
        t->window_ms = -1;
        identify(t, 0, NULL, 0, NULL);
        identified(t);
    } else if (t->settings.change_check_ms && n >= t->next_check_ms) {
        change_check(t);
    }
    if (t->window_ms >= 0) {
        return 0;
    }
    int64_t due = t->settings.change_check_ms ? t->next_check_ms : -1;
    if (t->swd_idle_ms >= 0 && !(t->owned & AF_LINES_SWD) &&
        (due < 0 || t->swd_idle_ms < due)) {
        due = t->swd_idle_ms;
    }
    if (due < 0) {
        return max_ms;
    }
    int64_t wait = due - now(t);
    if (wait < 0) {
        wait = 0;
    }
    return wait < max_ms ? (uint32_t)wait : max_ms;
}

void af_target_after(af_target_t *t) {
    af_next_t next = t->next;
    t->next = AF_NEXT_NONE;
    if (next == AF_NEXT_RESET) {
        reset_detected(t, t->reset_delay_ms);
    } else if (next == AF_NEXT_CHECK) {
        change_check(t);
    }
}

void af_target_claim_ended(af_target_t *t) {
    if (t->owned & AF_LINES_SWD) {
        swd_stop(t);
    }
    for (unsigned line = 0; line < AF_LINE_COUNT; line++) {
        if (t->owned & AF_LINE_BIT(line)) {
            t->io->line_set(t->io->ctx, (af_line_t)line, AF_PIN_LEVEL_RELEASED);
        }
    }
    t->owned = 0;
    if (t->console_off) {
        t->console_off = false;
        t->io->console(t->io->ctx, true);
    }
}

// ---------------------------------------------------------------------------
// Operations
// ---------------------------------------------------------------------------

static bool all_zero(const uint8_t *p, size_t len) {
    uint8_t any = 0;
    for (size_t i = 0; i < len; i++) {
        any |= p[i];
    }
    return any == 0;
}

static bool level_ok(const af_connector_pin_t *pin, uint16_t level) {
    return pin && level <= AF_PIN_LEVEL_HIGH && pin->line != AF_LINE_NONE &&
           (pin->levels & AF_LEVEL_BIT(level));
}

typedef struct step {
    uint32_t at;
    af_line_t line;
    af_pin_level_t level;
} step_t;

static void run_steps(af_target_t *t, step_t *steps, size_t n) {
    for (size_t i = 1; i < n; i++) {
        step_t s = steps[i];
        size_t j = i;
        for (; j > 0 && steps[j - 1].at > s.at; j--) {
            steps[j] = steps[j - 1];
        }
        steps[j] = s;
    }
    int64_t start = now(t);
    for (size_t i = 0; i < n; i++) {
        int64_t wait = start + steps[i].at - now(t);
        if (wait > 0) {
            t->io->sleep_ms(t->io->ctx, (uint32_t)wait);
        }
        t->io->line_set(t->io->ctx, steps[i].line, steps[i].level);
    }
}

static void op_reset(af_target_t *t, af_job_t *job, uint16_t op,
                     const uint8_t *f) {
    uint32_t board = active_board(t);
    const af_connector_pin_t *rp;
    const af_connector_pin_t *bp = NULL;
    uint16_t rl;
    uint16_t bl = 0;
    uint32_t reset_ms;
    uint32_t boot_delay = 0;
    uint32_t boot_hold = 0;
    if (op == AF_OP_RESET_RESET_PINS) {
        rp = af_pin_resolve(f + AF_RESET_PINS_RESET_PIN_OFFSET, board);
        rl = af_get16(f + AF_RESET_PINS_RESET_LEVEL_OFFSET);
        reset_ms = af_get16(f + AF_RESET_PINS_RESET_MS_OFFSET);
        const uint8_t *boot_pin = f + AF_RESET_PINS_BOOT_PIN_OFFSET;
        if (!all_zero(boot_pin, AF_PIN_NAME_LEN)) {
            bp = af_pin_resolve(boot_pin, board);
            bl = af_get16(f + AF_RESET_PINS_BOOT_LEVEL_OFFSET);
            if (!level_ok(bp, bl) || bl == AF_PIN_LEVEL_RELEASED) {
                job->error = AF_ERR_OUT_OF_RANGE;
                return;
            }
        }
        boot_delay = af_get16(f + AF_RESET_PINS_BOOT_DELAY_MS_OFFSET);
        boot_hold = af_get16(f + AF_RESET_PINS_BOOT_HOLD_MS_OFFSET);
        // The boot pin is set while reset is held.
        if (!level_ok(rp, rl) || rl == AF_PIN_LEVEL_RELEASED || reset_ms == 0 ||
            reset_ms > TIME_MAX_MS || boot_delay > TIME_MAX_MS ||
            boot_hold > TIME_MAX_MS || (bp && boot_delay >= reset_ms)) {
            job->error = AF_ERR_OUT_OF_RANGE;
            return;
        }
    } else {
        const af_board_t *b = af_board_find(board);
        const af_pin_name_t *r = af_board_role(board, AF_PIN_ROLE_RESET);
        rp = af_connector_pin(r->pin);
        rl = r->active_level;
        reset_ms = b->reset_ms;
        if (op == AF_OP_RESET_RESET_BOOT) {
            const af_pin_name_t *bn = af_board_role(board, AF_PIN_ROLE_BOOT);
            bp = af_connector_pin(bn->pin);
            bl = bn->active_level;
            boot_delay = b->boot_delay_ms;
            boot_hold = b->boot_hold_ms;
        }
    }
    stop_all(t);
    t->identifying = true;
    publish(t);
    step_t steps[4] = {
        {0, rp->line, (af_pin_level_t)rl},
        {reset_ms, rp->line, AF_PIN_LEVEL_RELEASED},
    };
    size_t n = 2;
    if (bp) {
        steps[n++] = (step_t){boot_delay, bp->line, (af_pin_level_t)bl};
        steps[n++] = (step_t){reset_ms + boot_hold, bp->line,
                              AF_PIN_LEVEL_RELEASED};
    }
    run_steps(t, steps, n);
    t->window_ms = now(t) + window_len(t);
}

// Connects for SWD_MEMORY.
static bool memory_connect(af_target_t *t, dp_t *d, bool nonsecure) {
    const af_found_t *f = &t->found;
    forget_connections(t);
    const swd_port_t *port = t->io->swd_start(t->io->ctx);
    swd_err_t err = SWD_ERR_NO_ACK;
    if (port) {
        err = f->targetsel
                  ? swd_connect_multidrop(&d->swd, port, f->targetsel, NULL)
                  : swd_connect(&d->swd, port, NULL);
    }
    if (err == SWD_OK) {
        err = swd_power_up(&d->swd);
    }
    if (err == SWD_OK) {
        err = swd_ap_init(&d->ap, &d->swd, f->ap);
    }
    if (err == SWD_OK && nonsecure) {
        swd_ap_set_nonsecure(&d->ap, true);
    }
    return err == SWD_OK;
}

static swd_err_t memory_read(const swd_ap_t *ap, uint32_t addr, uint32_t len,
                             unsigned width, uint8_t *out) {
    if (width == 4) {
        return read_bytes(ap, addr, out, len);
    }
    swd_err_t err = SWD_OK;
    for (uint32_t i = 0; i < len && err == SWD_OK; i += width) {
        if (width == 2) {
            uint16_t v = 0;
            err = swd_mem_read16(ap, addr + i, &v);
            af_put16(out + i, v);
        } else {
            err = swd_mem_read8(ap, addr + i, out + i);
        }
    }
    return err;
}

// Writes len bytes at addr, a multiple of width.
static swd_err_t memory_write(const swd_ap_t *ap, uint32_t addr,
                              const uint8_t *data, uint32_t len,
                              unsigned width) {
    swd_err_t err = SWD_OK;
    if (width == 4) {
        uint32_t words[CHUNK_WORDS];
        for (uint32_t done = 0; done < len && err == SWD_OK;) {
            uint32_t n = (len - done) / 4u;
            n = n < CHUNK_WORDS ? n : CHUNK_WORDS;
            for (uint32_t i = 0; i < n; i++) {
                words[i] = af_get32(data + done + 4u * i);
            }
            err = swd_mem_write_block(ap, addr + done, words, n);
            done += 4u * n;
        }
        return err;
    }
    for (uint32_t i = 0; i < len && err == SWD_OK; i += width) {
        err = width == 2 ? swd_mem_write16(ap, addr + i, af_get16(data + i))
                         : swd_mem_write8(ap, addr + i, data[i]);
    }
    return err;
}

static void op_memory(af_target_t *t, af_job_t *job, uint16_t op,
                      const uint8_t *f, size_t n) {
    bool write = op == AF_OP_SWD_MEMORY_WRITE;
    uint32_t addr = af_get32(f + AF_SWD_READ_ADDRESS_OFFSET);
    uint32_t len = write ? (uint32_t)(n - AF_SWD_WRITE_HEAD)
                         : af_get32(f + AF_SWD_READ_LENGTH_OFFSET);
    uint16_t width = af_get16(
        f + (write ? AF_SWD_WRITE_WIDTH_OFFSET : AF_SWD_READ_WIDTH_OFFSET));
    bool nonsecure =
        af_get16(f + (write ? AF_SWD_WRITE_FLAGS_OFFSET
                            : AF_SWD_READ_FLAGS_OFFSET)) &
        AF_READ_FLAG_NON_SECURE;
    uint16_t swd = t->found.swd;
    if ((width != 1 && width != 2 && width != 4) || addr % width ||
        len % width || len < width || len > AF_MAX_TRANSFER ||
        (!nonsecure && (swd & AF_TARGET_SWD_SECURE_STATE) &&
         !(swd & AF_TARGET_SWD_SECURE_ACCESS))) {
        job->error = AF_ERR_OUT_OF_RANGE;
        return;
    }
    dp_t d;
    bool supported = false;
    if (!memory_connect(t, &d, nonsecure) ||
        swd_ap_width_supported(&d.ap, width, &supported) != SWD_OK) {
        job->error = AF_ERR_TRANSFER_FAILED;
        t->next = AF_NEXT_CHECK;
    } else if (!supported) {
        job->error = AF_ERR_OUT_OF_RANGE;
    } else {
        swd_err_t err =
            write ? memory_write(&d.ap, addr, f + AF_SWD_WRITE_HEAD, len, width)
                  : memory_read(&d.ap, addr, len, width, job->reply);
        if (err == SWD_OK) {
            job->reply_len = write ? 0 : len;
        } else if (err == SWD_ERR_FAULT) {
            job->error = AF_ERR_MEMORY_FAULT;
        } else {
            job->error = AF_ERR_TRANSFER_FAILED;
            t->next = AF_NEXT_CHECK;
        }
    }
    t->io->swd_stop(t->io->ctx);
}

// The delay before a REBOOT or REBOOT2 command resets the MCU.
static uint32_t reboot_delay(const uint8_t *packet) {
    return af_get32(packet + PB_ARGS + (packet[PB_CMD_ID] == PB_REBOOT ? 8 : 4));
}

static void relay_result(af_target_t *t, af_job_t *job, af_relay_t r) {
    if (r == AF_RELAY_FAILED || (r == AF_RELAY_CANCELLED && timed_out(t))) {
        job->error = AF_ERR_TRANSFER_FAILED;
        t->next = AF_NEXT_CHECK;
    } else if (r == AF_RELAY_CANCELLED) {
        job->error = AF_ERR_TRANSFER_FAILED;
    }
}

static void op_picoboot_swd(af_target_t *t, af_job_t *job, uint16_t service,
                            const uint8_t *f) {
    const uint8_t *packet = f + AF_PICOBOOT_PACKET_OFFSET;
    const swd_port_t *port = t->io->swd_start(t->io->ctx);
    t->swd_idle_ms = now(t) + SWD_IDLE_MS;
    if (!port) {
        job->error = AF_ERR_TRANSFER_FAILED;
        t->next = AF_NEXT_CHECK;
        return;
    }
    bool rebooting = false;
    af_relay_t r;
    if (service == AF_SVC_PICOBOOT_RP2350_SWD) {
        af_core0_t kind = af_bootrom_probe(&t->rp2350, port);
        if (kind == AF_CORE0_RESET) {
            job->error = AF_ERR_NOT_OFFERED;
            t->next = AF_NEXT_RESET;
            t->reset_delay_ms = 0;
            return;
        }
        if (kind != AF_CORE0_BOOTROM) {
            job->error = kind == AF_CORE0_NONE ? AF_ERR_TRANSFER_FAILED
                                                : AF_ERR_NOT_OFFERED;
            t->next = AF_NEXT_CHECK;
            return;
        }
        r = af_bootrom_command(&t->rp2350, packet, job->reply,
                               &job->reply_len, cancelled_swd, t, &rebooting);
    } else {
        r = af_rp2040_command(&t->rp2040, port, packet, job->reply,
                              &job->reply_len, cancelled_swd, t, &rebooting);
    }
    relay_result(t, job, r);
    // A reset during the command clears S_RESET_ST in Airfrog's own reads of
    // DHCSR, so a change check can't find it.
    if (service == AF_SVC_PICOBOOT_RP2350_SWD && t->next == AF_NEXT_CHECK) {
        t->next = AF_NEXT_RESET;
        t->reset_delay_ms = 0;
    }
    t->swd_idle_ms = now(t) + SWD_IDLE_MS;
    if (rebooting) {
        swd_stop(t);
        t->next = AF_NEXT_RESET;
        t->reset_delay_ms = reboot_delay(packet);
    }
}

static void op_picoboot_oricp(af_target_t *t, af_job_t *job,
                              const uint8_t *f, size_t n) {
    const af_bus_t *bus = bus_on(t, t->found.sda);
    if (!bus) {
        job->error = AF_ERR_TRANSFER_FAILED;
        t->next = AF_NEXT_CHECK;
        return;
    }
    const uint8_t *packet = f + AF_PICOBOOT_PACKET_OFFSET;
    af_relay_t r = af_relay_picoboot(bus, packet, n - AF_PICOBOOT_PACKET_OFFSET,
                                     job->reply, &job->reply_len);
    relay_result(t, job, r);
    uint8_t cmd = packet[PB_CMD_ID];
    if (r == AF_RELAY_OK && (cmd == PB_REBOOT || cmd == PB_REBOOT2) &&
        af_get32(job->reply + PB_STATUS_CODE) == 0) {
        t->next = AF_NEXT_RESET;
        t->reset_delay_ms = reboot_delay(packet);
    }
}

static void op_rbcp(af_target_t *t, af_job_t *job, const uint8_t *f,
                    size_t n) {
    uint32_t len = af_get32(f + AF_RBCP_LENGTH_OFFSET);
    const af_bus_t *bus = bus_on(t, t->found.sda);
    if (!bus) {
        job->error = AF_ERR_TRANSFER_FAILED;
        t->next = AF_NEXT_CHECK;
        return;
    }
    const uint8_t *frame = f + AF_RBCP_HEAD;
    bool reset = frame[0] == RBCP_GROUP_RESET;
    af_relay_t r = af_relay_rbcp(bus, frame, n - AF_RBCP_HEAD, len,
                                 job->reply, &job->reply_len);
    relay_result(t, job, r);
    if (reset) {
        if (r == AF_RELAY_FAILED) {
            job->error = AF_ERR_NOT_OFFERED;
        }
        t->next = AF_NEXT_RESET;
        t->reset_delay_ms = 0;
    }
}

// Stops Airfrog's own use of a line before a claim holder uses it.
static void take_line(af_target_t *t, af_line_t line) {
    uint32_t bit = AF_LINE_BIT(line);
    if (bit & AF_LINES_SWD) {
        swd_stop(t);
    }
    if (bit & AF_LINES_I2C) {
        t->io->i2c_stop(t->io->ctx);
    }
    if ((bit & AF_LINES_CONSOLE) && !t->console_off) {
        t->console_off = true;
        t->io->console(t->io->ctx, false);
    }
    if (!(t->owned & bit)) {
        t->owned |= bit;
        t->io->line_set(t->io->ctx, line, AF_PIN_LEVEL_RELEASED);
    }
}

static void op_gpio(af_target_t *t, af_job_t *job, uint16_t op,
                    const uint8_t *f) {
    const af_connector_pin_t *pin = af_pin_resolve(f, active_board(t));
    if (op == AF_OP_GPIO_SET) {
        uint16_t level = af_get16(f + AF_GPIO_SET_LEVEL_OFFSET);
        if (!level_ok(pin, level)) {
            job->error = AF_ERR_OUT_OF_RANGE;
            return;
        }
        take_line(t, pin->line);
        t->io->line_set(t->io->ctx, pin->line, (af_pin_level_t)level);
        return;
    }
    if (!pin || !pin->readable) {
        job->error = AF_ERR_OUT_OF_RANGE;
        return;
    }
    take_line(t, pin->line);
    memset(job->reply, 0, AF_GPIO_GET_RESPONSE_LEN);
    af_put16(job->reply + AF_GPIO_GET_RESPONSE_LEVEL_OFFSET,
             t->io->line_get(t->io->ctx, pin->line));
    job->reply_len = AF_GPIO_GET_RESPONSE_LEN;
}

static void target_cmd(af_target_t *t, af_job_t *job) {
    uint16_t service = af_get16(job->req + AF_TARGET_CMD_SERVICE_OFFSET);
    uint16_t op = af_get16(job->req + AF_TARGET_CMD_OPERATION_OFFSET);
    const uint8_t *f = job->req + AF_TARGET_CMD_HEAD;
    size_t n = job->len - AF_TARGET_CMD_HEAD;
    if (!af_target_offers(t->report, t->report_len, service, op)) {
        job->error = AF_ERR_NOT_OFFERED;
        return;
    }
    switch (service) {
    case AF_SVC_RESET:
        op_reset(t, job, op, f);
        return;
    case AF_SVC_SWD_MEMORY:
        op_memory(t, job, op, f, n);
        return;
    case AF_SVC_GPIO:
        op_gpio(t, job, op, f);
        return;
    default:
        break;
    }
    if (service == AF_SVC_PICOBOOT_ORICP &&
        op == AF_OP_PICOBOOT_ORICP_INTERFACE_RESET) {
        const af_bus_t *bus = bus_on(t, t->found.sda);
        relay_result(t, job,
                     bus ? af_relay_picoboot_reset(bus) : AF_RELAY_FAILED);
        return;
    }
    if ((service == AF_SVC_PICOBOOT_RP2350_SWD &&
         op == AF_OP_PICOBOOT_RP2350_SWD_INTERFACE_RESET) ||
        (service == AF_SVC_PICOBOOT_RP2040_SWD &&
         op == AF_OP_PICOBOOT_RP2040_SWD_INTERFACE_RESET)) {
        return;
    }
    uint32_t transfer =
        af_get32(f + (service == AF_SVC_RBCP_ORICP
                          ? AF_RBCP_LENGTH_OFFSET
                          : AF_PICOBOOT_PACKET_OFFSET + PB_TRANSFER));
    if (transfer > AF_MAX_TRANSFER) {
        job->error = AF_ERR_OUT_OF_RANGE;
        return;
    }
    uint32_t timeout = af_get32(f);
    t->deadline_ms = timeout ? now(t) + timeout : -1;
    switch (service) {
    case AF_SVC_PICOBOOT_RP2350_SWD:
    case AF_SVC_PICOBOOT_RP2040_SWD:
        op_picoboot_swd(t, job, service, f);
        break;
    case AF_SVC_PICOBOOT_ORICP:
        op_picoboot_oricp(t, job, f, n);
        break;
    default:
        op_rbcp(t, job, f, n);
        break;
    }
    t->deadline_ms = -1;
}

static void identify_cmd(af_target_t *t, af_job_t *job) {
    uint16_t flags = af_get16(job->req + AF_IDENTIFY_FLAGS_OFFSET);
    size_t count = af_get16(job->req + AF_IDENTIFY_COUNT_OFFSET);
    const uint8_t *list = job->req + AF_IDENTIFY_HEAD;
    for (size_t i = 0; i < count; i++) {
        uint32_t id = af_get32(list + 4 * i);
        const af_firmware_rule_t *fw = af_firmware_find(id);
        bool twice = false;
        for (size_t j = 0; j < i; j++) {
            twice = twice || af_get32(list + 4 * j) == id;
        }
        if (!fw || !fw->oricp || twice) {
            job->error = AF_ERR_OUT_OF_RANGE;
            return;
        }
    }
    t->window_ms = -1;
    t->identifying = true;
    publish(t);
    af_put16(job->reply + AF_IDENTIFY_RESPONSE_COUNT_OFFSET, (uint16_t)count);
    identify(t, flags, list, count, job->reply + AF_IDENTIFY_RESPONSE_HEAD);
    identified(t);
    job->reply_len = AF_IDENTIFY_RESPONSE_HEAD + 2 * count;
}

void af_target_run(af_target_t *t, af_job_t *job) {
    job->error = 0;
    job->reply_len = 0;
    t->job = job;
    if (job->type == AF_MSG_IDENTIFY) {
        identify_cmd(t, job);
    } else {
        target_cmd(t, job);
    }
    t->job = NULL;
    if (job->error) {
        job->reply_len = 0;
    }
}
