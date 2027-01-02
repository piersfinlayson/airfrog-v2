// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Host tests of components/target: identification, TARGET, change checks,
// the boot window, IDENTIFY and the services' operations. SWD reaches
// swdhost's simulated target and I2C reaches test/model.c.

#include <stdlib.h>
#include <string.h>

#include "check.h"
#include "command.h"
#include "model.h"
#include "sim.h"
#include "target.h"

int failures;
int checks;
const char *current;

#define FLASH 0x10000000u
#define BOOTSEL_SWD                                                         \
    (AF_TARGET_SWD_CHECKED | AF_TARGET_SWD_RESPONDED | AF_TARGET_SWD_DEBUG_ENABLED |            \
     AF_TARGET_SWD_MEMORY | AF_TARGET_SWD_SECURE_STATE | AF_TARGET_SWD_SECURE_ACCESS)

// ---------------------------------------------------------------------------
// The fake io
// ---------------------------------------------------------------------------

typedef struct step {
    int64_t at;
    af_line_t line;
    af_pin_level_t level;
} step_t;

static model_t m;
static af_bus_t model_bus_ok, model_bus_absent;
// The line the model's SDA is on.
static af_line_t model_sda;
static af_pin_level_t levels[AF_LINE_COUNT];
static af_pin_level_t inputs[AF_LINE_COUNT];
static step_t steps[16];
static size_t step_count;
static unsigned swd_starts;
static bool swd_driven;
static unsigned i2c_uses;
static unsigned changes;
static bool console_on;
static uint8_t last_report[AF_TARGET_LEN_MAX];
static size_t last_report_len;
static af_target_t t;

static const swd_port_t *io_swd_start(void *ctx) {
    (void)ctx;
    swd_starts++;
    swd_driven = true;
    return &sim.port;
}

static void io_swd_stop(void *ctx) {
    (void)ctx;
    swd_driven = false;
}

static const af_bus_t *io_i2c(void *ctx, af_line_t sda) {
    (void)ctx;
    i2c_uses++;
    return sda == model_sda ? &model_bus_ok : &model_bus_absent;
}

static void io_i2c_stop(void *ctx) {
    (void)ctx;
}

// Releasing J1-4 boots the target, into its bootloader when J1-6 is low, as
// the One ROM boards' RUN and BOOTSEL do.
static void io_line_set(void *ctx, af_line_t line, af_pin_level_t level) {
    (void)ctx;
    if (line == AF_LINE_J1_4 && levels[line] == AF_PIN_LEVEL_LOW &&
        level == AF_PIN_LEVEL_RELEASED) {
        bool bootsel = levels[AF_LINE_J1_6] == AF_PIN_LEVEL_LOW ||
                       !sim_flash_bootable();
        sim_boot(bootsel ? SIM_BOOT_BOOTSEL : SIM_BOOT_FLASH);
    }
    levels[line] = level;
    if (step_count < 16) {
        steps[step_count++] = (step_t){m.now, line, level};
    }
}

static af_pin_level_t io_line_get(void *ctx, af_line_t line) {
    (void)ctx;
    return inputs[line];
}

static void io_console(void *ctx, bool on) {
    (void)ctx;
    console_on = on;
}

static int64_t io_now(void *ctx) {
    (void)ctx;
    return m.now;
}

static unsigned sleeps;

static void io_sleep(void *ctx, uint32_t ms) {
    (void)ctx;
    sleeps++;
    m.now += ms;
}

static void io_changed(void *ctx) {
    (void)ctx;
    changes++;
    last_report_len = af_target_report(&t, last_report);
}

static const af_io_t io = {
    .swd_start = io_swd_start,
    .swd_stop = io_swd_stop,
    .i2c = io_i2c,
    .i2c_stop = io_i2c_stop,
    .line_set = io_line_set,
    .line_get = io_line_get,
    .console = io_console,
    .now_ms = io_now,
    .sleep_ms = io_sleep,
    .changed = io_changed,
};

static const af_settings_t defaults = {0, AF_BOOT_WINDOW_AUTO, 1000, 1,
                                       3600, 10};

static void reset_io(void) {
    model_init(&m);
    model_bus(&m, &model_bus_ok, false);
    model_bus(&m, &model_bus_absent, true);
    model_sda = AF_LINE_J1_10;
    memset(levels, 0, sizeof(levels));
    memset(inputs, 0, sizeof(inputs));
    step_count = 0;
    swd_starts = 0;
    swd_driven = false;
    i2c_uses = 0;
    changes = 0;
    console_on = true;
}

// ---------------------------------------------------------------------------
// One ROM and One ROM Lab images in the simulated flash
// ---------------------------------------------------------------------------

static void put_str(uint32_t addr, const char *s) {
    memcpy(sim.flash + (addr - FLASH), s, strlen(s) + 1);
}

static void put_word(uint32_t addr, uint32_t v) {
    af_put32(sim.flash + (addr - FLASH), v);
}

// onerom_info_t at 0x200, then its metadata, hardware structure and hw_rev
// string at 0x1000.
static void flash_image(const char *magic, uint16_t type, uint16_t minor,
                        const char *meta_magic, const char *hw_rev) {
    memset(sim.flash, 0xFF, 0x2000);
    uint8_t *info = sim.flash + 0x200;
    memcpy(info, magic, 4);
    af_put16(info + 4, 0);
    af_put16(info + 6, minor);
    af_put32(info + 28, FLASH + 0x1000);
    af_put16(info + 40, type);
    // An image's block, so that the simulated bootrom boots it.
    put_word(FLASH + 0x1C0, SIM_BLOCK_START);
    put_word(FLASH + 0x1C4, 0x00010142u);
    put_word(FLASH + 0x1C8, SIM_BLOCK_END);
    put_str(FLASH + 0x1000, meta_magic);
    put_word(FLASH + 0x1000 + 20, FLASH + 0x1100);
    put_word(FLASH + 0x1100, hw_rev ? FLASH + 0x1200 : 0);
    if (hw_rev) {
        put_str(FLASH + 0x1200, hw_rev);
    }
}

static void onerom(const char *hw_rev) {
    flash_image("ORRM", 0xFFFF, 8, "ONEROM_METADATA", hw_rev);
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static void start(const af_settings_t *s) {
    reset_io();
    af_target_init(&t, &io, s);
}

// Polls until identification is due, then once more.
static void settle(void) {
    for (int i = 0; i < 10 && t.identifying; i++) {
        m.now += af_target_poll(&t, 1000);
    }
    af_target_poll(&t, 1000);
}

static uint16_t state(void) {
    return af_get16(last_report);
}

static uint16_t swd_bits(void) {
    return af_get16(last_report + 2);
}

static uint32_t targetid(void) {
    return af_get32(last_report + 4);
}

static uint32_t firmware(void) {
    return af_get32(last_report + 8);
}

static uint16_t fw_flags(void) {
    return af_get16(last_report + 12);
}

// Whether TARGET's services are exactly the pairs in list.
static bool services_are(const uint16_t *list, size_t n) {
    if (af_get16(last_report + 14) != 4 * n ||
        last_report_len != 16 + 4 * n) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        if (af_get16(last_report + 16 + 4 * i) != list[2 * i] ||
            af_get16(last_report + 18 + 4 * i) != list[2 * i + 1]) {
            return false;
        }
    }
    return true;
}

static uint8_t req[16 + AF_PICOBOOT_HEAD + AF_MAX_TRANSFER];
// The last job's, exactly af_target_reply_max() bytes, so the address sanitizer
// finds a longer reply.
static uint8_t *reply;
static bool gone;

static bool job_gone(void *ctx) {
    (void)ctx;
    return gone;
}

// Runs the job in req and then af_target_after().
static af_job_t run_job(uint16_t type, size_t len) {
    free(reply);
    reply = malloc(af_target_reply_max(type, req, len));
    af_job_t job = {
        .type = type,
        .req = req,
        .len = len,
        .reply = reply,
        .gone = job_gone,
    };
    af_target_run(&t, &job);
    af_target_after(&t);
    return job;
}

// Runs a TARGET_CMD with fields[0..len).
static af_job_t run(uint16_t service, uint16_t op, const uint8_t *fields,
                    size_t len) {
    af_put16(req, service);
    af_put16(req + 2, op);
    if (len > 0) {
        memcpy(req + 4, fields, len);
    }
    return run_job(AF_MSG_TARGET_CMD, 4 + len);
}

static af_job_t identify_req(uint16_t flags, const uint32_t *list,
                             size_t count) {
    uint8_t p[64];
    af_put16(p, flags);
    af_put16(p + 2, (uint16_t)count);
    for (size_t i = 0; i < count; i++) {
        af_put32(p + 4 + 4 * i, list[i]);
    }
    memcpy(req, p, 4 + 4 * count);
    return run_job(AF_MSG_IDENTIFY, 4 + 4 * count);
}

static void pin(uint8_t *p, const char *name) {
    memset(p, 0, 8);
    memcpy(p, name, strlen(name));
}

// ---------------------------------------------------------------------------
// Identification
// ---------------------------------------------------------------------------

static void test_boot_window_then_identify(void) {
    sim_reset();
    sim_boot(SIM_BOOT_BOOTSEL);
    start(&defaults);
    CHECK(t.identifying && changes == 1 && state() == 0);
    CHECK(swd_bits() == 0 && targetid() == 0 && firmware() == 0);
    const uint16_t during[] = {1, 3, 6, 0};
    CHECK(services_are(during, 2));
    CHECK(af_target_active_board(&t) == 0);

    // The automatic boot window is the longest of any firmware's, and
    // neither SWD nor I2C is used during it.
    CHECK(af_target_poll(&t, 1000) == af_boot_window_auto());
    m.now += af_boot_window_auto() - 1;
    af_target_poll(&t, 1000);
    CHECK(t.identifying && swd_starts == 0 && i2c_uses == 0);
    m.now += 1;
    af_target_poll(&t, 1000);
    CHECK(!t.identifying && state() == 1);
    CHECK(swd_bits() == BOOTSEL_SWD);
    CHECK(targetid() == 0x00040927u && firmware() == 0 && fw_flags() == 0);
    const uint16_t found[] = {1, 3, 2, 0, 3, 0, 6, 0};
    CHECK(services_are(found, 4));
    // The firmware's own protocol isn't used without firmware found running.
    CHECK(i2c_uses == 0);
}

static void test_onerom_running(void) {
    sim_reset();
    onerom("fire-24-d");
    sim_boot(SIM_BOOT_FLASH);
    start(&defaults);
    // fire-24-d's SDA is J1-8.
    model_sda = AF_LINE_J1_8;
    settle();
    CHECK(firmware() == AF_FIRMWARE_ONE_ROM && fw_flags() == AF_TARGET_FW_FLAG_RUNNING);
    CHECK(af_target_active_board(&t) == 0x101);
    CHECK(t.found.protocol && t.found.sda == AF_LINE_J1_8);
    // The board's pin map has RUN and BOOTSEL, so every RESET operation.
    const uint16_t list[] = {1, 0, 2, 0, 4, 0, 5, 0, 6, 0};
    CHECK(services_are(list, 5));

    // Change checks read ORICP's identity, and don't use SWD.
    unsigned swd = swd_starts;
    unsigned i2c = i2c_uses;
    m.now += af_target_poll(&t, 5000);
    af_target_poll(&t, 5000);
    CHECK(swd_starts == swd && i2c_uses == i2c + 1 && !t.identifying);

    // ORICP stops responding: a change, then the boot window, then
    // identification again.
    m.present = false;
    m.now += af_target_poll(&t, 5000);
    af_target_poll(&t, 5000);
    CHECK(t.identifying && state() == 0);
    m.present = true;
    settle();
    CHECK(!t.identifying && firmware() == AF_FIRMWARE_ONE_ROM);
}

static void test_onerom_silent(void) {
    sim_reset();
    onerom("fire-24-c");
    sim_boot(SIM_BOOT_FLASH);
    start(&defaults);
    m.present = false;
    settle();
    CHECK(firmware() == AF_FIRMWARE_ONE_ROM && fw_flags() == AF_TARGET_FW_FLAG_RUNNING);
    CHECK(!t.found.protocol);
    const uint16_t list[] = {1, 0, 2, 0, 6, 0};
    CHECK(services_are(list, 3));

    // One ROM's rules don't allow SWD change checks while it runs, and its
    // protocol doesn't respond, so there are none.
    unsigned swd = swd_starts;
    unsigned i2c = i2c_uses;
    for (int i = 0; i < 5; i++) {
        m.now += af_target_poll(&t, 5000);
    }
    CHECK(swd_starts == swd && i2c_uses == i2c && !t.identifying);
}

static void test_onerom_in_bootloader(void) {
    sim_reset();
    onerom("fire-28-c");
    sim_boot(SIM_BOOT_BOOTSEL);
    start(&defaults);
    settle();
    // Found in flash, not running.
    CHECK(firmware() == AF_FIRMWARE_ONE_ROM && fw_flags() == 0);
    CHECK(af_target_active_board(&t) == 0x108);
    const uint16_t list[] = {1, 0, 2, 0, 3, 0, 6, 0};
    CHECK(services_are(list, 4));

    // Change checks read core 0's state, until it leaves the boot ROM, and
    // release SWDIO and SWCLK after each.
    unsigned swd = swd_starts;
    m.now += af_target_poll(&t, 5000);
    af_target_poll(&t, 5000);
    CHECK(swd_starts == swd + 1 && !t.identifying && !swd_driven);
    sim_boot(SIM_BOOT_FLASH);
    m.now += af_target_poll(&t, 5000);
    af_target_poll(&t, 5000);
    CHECK(t.identifying);
    settle();
    CHECK(fw_flags() == AF_TARGET_FW_FLAG_RUNNING);
}

static void test_onerom_versions(void) {
    // v0.7.x wrote SDRR.
    sim_reset();
    flash_image("SDRR", 0xFFFF, 7, "ONEROM_METADATA", "fire-40-c");
    sim_boot(SIM_BOOT_FLASH);
    start(&defaults);
    settle();
    CHECK(firmware() == AF_FIRMWARE_ONE_ROM && af_target_active_board(&t) == 0x10F);

    // Before v0.7.0 isn't supported.
    sim_reset();
    flash_image("SDRR", 0xFFFF, 6, "ONEROM_METADATA", "fire-40-c");
    sim_boot(SIM_BOOT_FLASH);
    start(&defaults);
    settle();
    CHECK(firmware() == 0 && af_target_active_board(&t) == 0);

    // Another member of the family, an unknown hw_rev and bad metadata.
    sim_reset();
    flash_image("ORRM", 7, 8, "ONEROM_METADATA", "fire-24-d");
    sim_boot(SIM_BOOT_FLASH);
    start(&defaults);
    settle();
    CHECK(firmware() == 0);
    sim_reset();
    flash_image("ORRM", 0xFFFF, 8, "ONEROM_METADATA", "ice-24-d");
    sim_boot(SIM_BOOT_FLASH);
    start(&defaults);
    settle();
    CHECK(firmware() == AF_FIRMWARE_ONE_ROM && af_target_active_board(&t) == 0);
    sim_reset();
    flash_image("ORRM", 0xFFFF, 8, "OTHER_METADATA", "fire-24-d");
    sim_boot(SIM_BOOT_FLASH);
    start(&defaults);
    settle();
    CHECK(firmware() == AF_FIRMWARE_ONE_ROM && af_target_active_board(&t) == 0);
}

static void test_lab(void) {
    sim_reset();
    flash_image("ORRM", 1, 4, "ONEROM_LAB_META", "fire-28-d");
    sim_boot(SIM_BOOT_FLASH);
    start(&defaults);
    settle();
    // Lab's running test is One ROM's: VTOR at the vector table in flash.
    CHECK(firmware() == AF_FIRMWARE_ONE_ROM_LAB && fw_flags() == AF_TARGET_FW_FLAG_RUNNING);
    CHECK(af_target_active_board(&t) == 0x109);
    CHECK(i2c_uses == 0);
    // Without hw_rev.
    sim_reset();
    flash_image("ORRM", 1, 4, "ONEROM_LAB_META", NULL);
    sim_boot(SIM_BOOT_FLASH);
    start(&defaults);
    settle();
    CHECK(firmware() == AF_FIRMWARE_ONE_ROM_LAB && af_target_active_board(&t) == 0);

    // SWD change checks run: stages 1 to 4 on an MCU with rules.
    unsigned swd = swd_starts;
    m.now += af_target_poll(&t, 5000);
    af_target_poll(&t, 5000);
    CHECK(swd_starts == swd + 1 && !t.identifying);
    sim_boot(SIM_BOOT_BOOTSEL);
    m.now += af_target_poll(&t, 5000);
    af_target_poll(&t, 5000);
    CHECK(t.identifying);
}

static void test_swd_absent(void) {
    sim_reset();
    sim.disconnected = true;
    start(&defaults);
    settle();
    CHECK(state() == 1 && swd_bits() == AF_TARGET_SWD_CHECKED && targetid() == 0);
    const uint16_t list[] = {1, 3, 6, 0};
    CHECK(services_are(list, 2));
    // Stage 1 until SWD responds.
    m.now += af_target_poll(&t, 5000);
    af_target_poll(&t, 5000);
    CHECK(!t.identifying);
    sim.disconnected = false;
    m.now += af_target_poll(&t, 5000);
    af_target_poll(&t, 5000);
    CHECK(t.identifying);
}

static void test_secure_access_off(void) {
    sim_reset();
    sim_boot(SIM_BOOT_BOOTSEL);
    sim.sdevice_en = false;
    start(&defaults);
    settle();
    CHECK(swd_bits() == (AF_TARGET_SWD_CHECKED | AF_TARGET_SWD_RESPONDED |
                         AF_TARGET_SWD_DEBUG_ENABLED | AF_TARGET_SWD_MEMORY |
                         AF_TARGET_SWD_SECURE_STATE));
    // Without Secure access, stage 4 and the boot ROM's PICOBOOT don't run.
    const uint16_t list[] = {1, 3, 2, 0, 6, 0};
    CHECK(services_are(list, 3));

    // Debug disabled.
    sim_reset();
    sim.device_en = false;
    start(&defaults);
    settle();
    CHECK(swd_bits() == (AF_TARGET_SWD_CHECKED | AF_TARGET_SWD_RESPONDED));

    // A RISC-V core 0.
    sim_reset();
    sim_boot(SIM_BOOT_BOOTSEL);
    sim.core0_riscv = true;
    start(&defaults);
    settle();
    CHECK(swd_bits() == BOOTSEL_SWD && !t.found.mcu_checked);
}

static void test_stm32(void) {
    const sim_config_t cfg = {
        .version = 1,
        .asize = 32,
        .start = SIM_JTAG,
        .chip = SIM_CHIP_STM32F103,
    };
    sim_reset_config(&cfg);
    start(&defaults);
    settle();
    CHECK(swd_bits() == (AF_TARGET_SWD_CHECKED | AF_TARGET_SWD_RESPONDED |
                         AF_TARGET_SWD_DEBUG_ENABLED | AF_TARGET_SWD_MEMORY));
    CHECK(((targetid() >> 12) & 0xFFFFu) == 0x410 &&
          ((targetid() >> 1) & 0x7FFu) == 0x020 && (targetid() & 1u));
    CHECK(t.found.mcu && t.found.mcu->id == AF_MCU_STM32F103);
    const uint16_t list[] = {1, 3, 2, 0, 6, 0};
    CHECK(services_are(list, 3));
    // A change check finds the same.
    m.now += af_target_poll(&t, 5000);
    af_target_poll(&t, 5000);
    CHECK(!t.identifying);

    const sim_config_t f411 = {
        .version = 1,
        .asize = 32,
        .start = SIM_JTAG,
        .chip = SIM_CHIP_STM32F411,
    };
    sim_reset_config(&f411);
    start(&defaults);
    settle();
    CHECK(t.found.mcu && t.found.mcu->id == AF_MCU_STM32F411);
}

// An MCU without rules: change checks compare DPIDR and TARGETID.
static void test_unknown_mcu(void) {
    const sim_config_t cfg = {.version = 1, .asize = 32, .start = SIM_JTAG};
    sim_reset_config(&cfg);
    start(&defaults);
    settle();
    CHECK(t.found.mcu == NULL && ((targetid() >> 12) & 0xFFFFu) == 0x413);
    const uint16_t list[] = {1, 3, 2, 0, 6, 0};
    CHECK(services_are(list, 3));
    m.now += af_target_poll(&t, 5000);
    af_target_poll(&t, 5000);
    CHECK(!t.identifying);
    sim.disconnected = true;
    m.now += af_target_poll(&t, 5000);
    af_target_poll(&t, 5000);
    CHECK(t.identifying);
}

static void test_rp2040(void) {
    sim_reset_rp2040();
    sim_boot(SIM_BOOT_BOOTSEL);
    start(&defaults);
    settle();
    CHECK(targetid() == 0x01002927u && t.found.targetsel == 0x01002927u);
    CHECK(swd_bits() == (AF_TARGET_SWD_CHECKED | AF_TARGET_SWD_RESPONDED |
                         AF_TARGET_SWD_DEBUG_ENABLED | AF_TARGET_SWD_MEMORY));
    const uint16_t list[] = {1, 3, 2, 0, 6, 0, 7, 0};
    CHECK(services_are(list, 4));

    // PICOBOOT READ of the boot ROM's magic.
    uint8_t f[36] = {0};
    uint8_t *packet = f + 4;
    af_put32(packet, 0x431FD10Bu);
    packet[8] = 0x84;
    packet[9] = 8;
    af_put32(packet + 12, 4);
    af_put32(packet + 16, 0x10);
    af_put32(packet + 20, 4);
    af_job_t job = run(AF_SVC_PICOBOOT_RP2040_SWD, AF_OP_PICOBOOT_RP2040_SWD_COMMAND, f, 36);
    CHECK(job.error == 0 && job.reply_len == 20);
    CHECK(reply[16] == 'M' && reply[17] == 'u' && reply[18] == 1);

    // SWD_MEMORY over the multidrop debug port.
    uint8_t r[12] = {0};
    af_put32(r, 0x10);
    af_put32(r + 4, 4);
    af_put16(r + 8, 4);
    job = run(AF_SVC_SWD_MEMORY, AF_OP_SWD_MEMORY_READ, r, 12);
    CHECK(job.error == 0 && job.reply_len == 4 && reply[0] == 'M');

    // The core leaves the boot ROM.
    sim_boot(SIM_BOOT_FLASH);
    m.now += af_target_poll(&t, 5000);
    af_target_poll(&t, 5000);
    CHECK(t.identifying);
}

// ---------------------------------------------------------------------------
// IDENTIFY
// ---------------------------------------------------------------------------

static void test_identify(void) {
    sim_reset();
    sim.device_en = false;
    start(&defaults);
    settle();
    CHECK(firmware() == 0);

    // Listed firmware without an own-protocol check, or listed twice.
    uint32_t lab = AF_FIRMWARE_ONE_ROM_LAB;
    CHECK(identify_req(0, &lab, 1).error == AF_ERR_OUT_OF_RANGE);
    uint32_t twice[] = {AF_FIRMWARE_ONE_ROM, AF_FIRMWARE_ONE_ROM};
    CHECK(identify_req(0, twice, 2).error == AF_ERR_OUT_OF_RANGE);
    uint32_t unknown = 9;
    CHECK(identify_req(0, &unknown, 1).error == AF_ERR_OUT_OF_RANGE);

    // One ROM with SWD disabled, found over ORICP. TARGET is sent with
    // IDENTIFYING and again before the response.
    uint32_t onerom_id = AF_FIRMWARE_ONE_ROM;
    unsigned before = changes;
    unsigned swd = swd_starts;
    af_job_t job = identify_req(AF_IDENTIFY_FLAG_NO_SWD, &onerom_id, 1);
    CHECK(job.error == 0 && job.reply_len == 4);
    CHECK(af_get16(reply) == 1 && af_get16(reply + 2) == AF_IDENTIFY_RESULT_MATCHED);
    CHECK(changes == before + 2 && swd_starts == swd);
    CHECK(firmware() == AF_FIRMWARE_ONE_ROM && fw_flags() == AF_TARGET_FW_FLAG_RUNNING);
    CHECK(swd_bits() == 0);
    const uint16_t list[] = {1, 3, 4, 0, 5, 0, 6, 0};
    CHECK(services_are(list, 4));

    // Its change checks use ORICP.
    unsigned i2c = i2c_uses;
    m.now += af_target_poll(&t, 5000);
    af_target_poll(&t, 5000);
    CHECK(i2c_uses == i2c + 1 && !t.identifying);

    // No response, and a different response.
    m.present = false;
    job = identify_req(AF_IDENTIFY_FLAG_NO_SWD, &onerom_id, 1);
    CHECK(af_get16(reply + 2) == AF_IDENTIFY_RESULT_NO_RESPONSE && firmware() == 0);
    m.present = true;
    m.identity[0] = 'X';
    job = identify_req(AF_IDENTIFY_FLAG_NO_SWD, &onerom_id, 1);
    CHECK(af_get16(reply + 2) == AF_IDENTIFY_RESULT_OTHER);

    // With flags 0 and no firmware, identification as after a reset.
    job = identify_req(0, NULL, 0);
    CHECK(job.error == 0 && job.reply_len == 2 && af_get16(reply) == 0);
    CHECK(swd_bits() == (AF_TARGET_SWD_CHECKED | AF_TARGET_SWD_RESPONDED));
}

static void test_identify_overrides_swd(void) {
    // SWD finds One ROM in flash, not running. ORICP shows it running.
    sim_reset();
    onerom("fire-24-e");
    sim_boot(SIM_BOOT_BOOTSEL);
    start(&defaults);
    model_sda = AF_LINE_J1_8;
    settle();
    CHECK(fw_flags() == 0);
    uint32_t id = AF_FIRMWARE_ONE_ROM;
    af_job_t job = identify_req(AF_IDENTIFY_FLAG_NO_FIRMWARE_PROTOCOL, &id, 1);
    CHECK(job.error == 0 && af_get16(reply + 2) == AF_IDENTIFY_RESULT_MATCHED);
    CHECK(fw_flags() == AF_TARGET_FW_FLAG_RUNNING && t.found.board == 0x102);

    // A detected reset, here into the bootloader, starts automatic
    // identification, which doesn't repeat the listed checks.
    uint8_t f[28] = {0};
    pin(f, "J1-4");
    af_put16(f + 8, AF_PIN_LEVEL_LOW);
    af_put16(f + 10, 20);
    pin(f + 12, "J1-6");
    af_put16(f + 20, AF_PIN_LEVEL_LOW);
    af_put16(f + 24, 10);
    CHECK(run(AF_SVC_RESET, AF_OP_RESET_RESET_PINS, f, 28).error == 0);
    settle();
    CHECK(fw_flags() == 0);
}

// ---------------------------------------------------------------------------
// RESET and GPIO
// ---------------------------------------------------------------------------

static void test_reset(void) {
    sim_reset();
    onerom("fire-28-c");
    sim_boot(SIM_BOOT_FLASH);
    start(&defaults);
    m.present = false;
    settle();
    CHECK(fw_flags() == AF_TARGET_FW_FLAG_RUNNING);

    // RESET_BOOT with the board's pins and timings. TARGET goes to
    // IDENTIFYING before the response.
    unsigned before = changes;
    step_count = 0;
    int64_t start_ms = m.now;
    af_job_t job = run(AF_SVC_RESET, AF_OP_RESET_RESET_BOOT, NULL, 0);
    CHECK(job.error == 0 && job.reply_len == 0);
    CHECK(changes == before + 1 && state() == 0);
    CHECK(step_count == 4);
    CHECK(steps[0].line == AF_LINE_J1_4 && steps[0].level == AF_PIN_LEVEL_LOW &&
          steps[0].at == start_ms);
    CHECK(steps[1].line == AF_LINE_J1_6 && steps[1].level == AF_PIN_LEVEL_LOW &&
          steps[1].at == start_ms + 10);
    CHECK(steps[2].line == AF_LINE_J1_4 &&
          steps[2].level == AF_PIN_LEVEL_RELEASED && steps[2].at == start_ms + 20);
    CHECK(steps[3].line == AF_LINE_J1_6 &&
          steps[3].level == AF_PIN_LEVEL_RELEASED &&
          steps[3].at == start_ms + 120);
    // The board stays set while identifying with a fixed board, but not with
    // the automatic one.
    CHECK(af_target_active_board(&t) == 0);
    settle();
    CHECK(fw_flags() == 0 && sim.boot == SIM_BOOT_BOOTSEL);

    // RESET.
    step_count = 0;
    CHECK(run(AF_SVC_RESET, AF_OP_RESET_RESET, NULL, 0).error == 0);
    CHECK(step_count == 2);
    settle();
    CHECK(fw_flags() == AF_TARGET_FW_FLAG_RUNNING);
}

// A target whose memory can't be accessed over SWD any more can still be reset.
static void test_reset_hung(void) {
    sim_reset();
    onerom("fire-28-c");
    sim_boot(SIM_BOOT_FLASH);
    start(&defaults);
    m.present = false;
    settle();
    CHECK(af_target_active_board(&t) == 0x108);

    // A reset after which the memory can't be accessed.
    sim.fault_addr = 0xE000ED44; // ID_PFR1
    CHECK(run(AF_SVC_RESET, AF_OP_RESET_RESET, NULL, 0).error == 0);
    settle();
    CHECK(swd_bits() == (AF_TARGET_SWD_CHECKED | AF_TARGET_SWD_RESPONDED |
                         AF_TARGET_SWD_DEBUG_ENABLED));
    CHECK(firmware() == 0 && fw_flags() == 0);
    const uint16_t hung[] = {1, 0, 6, 0};
    CHECK(services_are(hung, 2));
    CHECK(af_target_active_board(&t) == 0x108);
    step_count = 0;
    CHECK(run(AF_SVC_RESET, AF_OP_RESET_RESET, NULL, 0).error == 0);
    CHECK(step_count == 2 && steps[0].line == AF_LINE_J1_4);
    sim.fault_addr = 0;
    settle();
    CHECK(fw_flags() == AF_TARGET_FW_FLAG_RUNNING);

    // Hung again, and then disconnected, so the next target can be another one.
    sim.fault_addr = 0xE000ED44;
    CHECK(run(AF_SVC_RESET, AF_OP_RESET_RESET, NULL, 0).error == 0);
    settle();
    CHECK(af_target_active_board(&t) == 0x108);
    for (int i = 0; i < 2; i++) {
        sim.disconnected = i == 0;
        m.now += 1000;
        af_target_poll(&t, 1000);
        settle();
        CHECK(!(swd_bits() & AF_TARGET_SWD_RESPONDED) == (i == 0));
        const uint16_t unknown[] = {1, 3, 6, 0};
        CHECK(services_are(unknown, 2) && af_target_active_board(&t) == 0);
    }
}

static void test_reset_pins(void) {
    sim_reset();
    sim.disconnected = true;
    start(&defaults);
    settle();
    // Without a board, RESET and RESET_BOOT aren't offered.
    CHECK(run(AF_SVC_RESET, AF_OP_RESET_RESET, NULL, 0).error ==
          AF_ERR_NOT_OFFERED);

    uint8_t f[28] = {0};
    pin(f, "J1-8");
    af_put16(f + 8, AF_PIN_LEVEL_HIGH);
    af_put16(f + 10, 5);
    pin(f + 12, "J1-6");
    af_put16(f + 20, AF_PIN_LEVEL_LOW);
    af_put16(f + 22, 1);
    af_put16(f + 24, 3);
    step_count = 0;
    CHECK(run(AF_SVC_RESET, AF_OP_RESET_RESET_PINS, f, 28).error == 0);
    CHECK(step_count == 4 && steps[0].line == AF_LINE_J1_8 &&
          steps[0].level == AF_PIN_LEVEL_HIGH);
    CHECK(steps[3].line == AF_LINE_J1_6 && steps[3].at - steps[0].at == 8);

    const struct {
        const char *reset;
        uint16_t level;
        uint16_t ms;
        const char *boot;
        uint16_t boot_level;
        uint16_t delay;
    } bad[] = {
        {"J1-11", 1, 10, NULL, 0, 0},
        {"RUN", 1, 10, NULL, 0, 0},
        {"J1-4", 2, 10, NULL, 0, 0},
        {"J1-4", 0, 10, NULL, 0, 0},
        {"J1-4", 3, 10, NULL, 0, 0},
        {"J1-4", 1, 0, NULL, 0, 0},
        {"J1-4", 1, 10001, NULL, 0, 0},
        {"J1-2", 1, 10, NULL, 0, 0},
        {"J1-4", 1, 10, "J1-6", 2, 0},
        {"J1-4", 1, 10, "J1-6", 0, 0},
        {"J1-4", 1, 10, "J9-1", 1, 0},
        {"J1-4", 1, 10, "J1-6", 1, 10001},
        // The boot pin is set while reset is held.
        {"J1-4", 1, 10, "J1-6", 1, 10},
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        memset(f, 0, sizeof(f));
        pin(f, bad[i].reset);
        af_put16(f + 8, bad[i].level);
        af_put16(f + 10, bad[i].ms);
        if (bad[i].boot) {
            pin(f + 12, bad[i].boot);
            af_put16(f + 20, bad[i].boot_level);
        }
        af_put16(f + 22, bad[i].delay);
        CHECK(run(AF_SVC_RESET, AF_OP_RESET_RESET_PINS, f, 28).error ==
              AF_ERR_OUT_OF_RANGE);
    }
    // A name with bytes after its terminator.
    memset(f, 0, sizeof(f));
    pin(f, "J1-4");
    f[6] = 'x';
    af_put16(f + 8, 1);
    af_put16(f + 10, 10);
    CHECK(run(AF_SVC_RESET, AF_OP_RESET_RESET_PINS, f, 28).error ==
          AF_ERR_OUT_OF_RANGE);
}

static void test_board_setting(void) {
    // Fixed to a One ROM board: its pin map, during identification too.
    sim_reset();
    sim.disconnected = true;
    af_settings_t s = defaults;
    s.board = 0x100;
    start(&s);
    const uint16_t during[] = {1, 0, 6, 0};
    CHECK(services_are(during, 2));
    CHECK(af_target_active_board(&t) == 0x100);
    settle();
    CHECK(services_are(during, 2));
    // The fixed board's names are accepted.
    uint8_t g[8];
    pin(g, "SEL_A");
    CHECK(run(AF_SVC_GPIO, AF_OP_GPIO_GET, g, 8).error == 0);
    af_target_claim_ended(&t);

    // Back to automatic.
    s.board = 0;
    af_target_set_settings(&t, &s);
    const uint16_t none[] = {1, 3, 6, 0};
    CHECK(services_are(none, 2));

    CHECK(af_board_valid(0) && af_board_valid(0x10F));
    CHECK(af_board_valid(1) && af_board_valid(4));
    CHECK(!af_board_valid(5) && !af_board_valid(0x110));

    // The Black Pill's NRST resets it, and it doesn't have a boot pin.
    s.board = 4;
    af_target_set_settings(&t, &s);
    const uint16_t pill[] = {1, 1, 1, 3, 6, 0};
    CHECK(services_are(pill, 3));
    step_count = 0;
    CHECK(run(AF_SVC_RESET, AF_OP_RESET_RESET, NULL, 0).error == 0);
    CHECK(step_count == 2 && steps[0].line == AF_LINE_J1_4 &&
          steps[1].at - steps[0].at == 20);
    uint8_t pico[128];
    CHECK(af_pin_map_payload(2, pico) == 12 + 4 * 24 && af_get32(pico) == 2);
    CHECK(af_get16(pico + 12 + 3 * 24 + 16) == AF_PIN_ROLE_BOOT);
    uint8_t out[256];
    CHECK(af_pin_map_payload(0, out) == 12 && af_get32(out) == 0);
    // fire-24-g: SEL_D and SEL_C are the same pins as SWDIO and SWCLK.
    CHECK(af_pin_map_payload(0x105, out) == 12 + 8 * 24);
    CHECK(af_get32(out) == 0x105 && af_get16(out + 4) == 20);
    CHECK(af_get16(out + 6) == 10 && af_get16(out + 8) == 100);
    CHECK(af_get16(out + 10) == 8);
    CHECK(memcmp(out + 12 + 24, "SEL_D\0\0\0J1-3\0\0\0\0", 16) == 0);
    CHECK(memcmp(out + 12 + 2 * 24, "RUN\0\0\0\0\0J1-4\0\0\0\0", 16) == 0);
    CHECK(af_get16(out + 12 + 2 * 24 + 16) == AF_PIN_ROLE_RESET);
    CHECK(af_get16(out + 12 + 2 * 24 + 18) == AF_PIN_LEVEL_LOW);
    CHECK(memcmp(out + 12 + 4 * 24, "SEL_C\0\0\0J1-5\0\0\0\0", 16) == 0);
    CHECK(af_get16(out + 12 + 5 * 24 + 16) == AF_PIN_ROLE_BOOT);
    // fire-24-c, fire-28-a and fire-28-b don't have SEL_C and SEL_D.
    for (uint32_t id = 0x100; id <= 0x107; id += id == 0x100 ? 6 : 1) {
        CHECK(af_pin_map_payload(id, out) == 12 + 6 * 24);
        CHECK(memcmp(out + 12 + 24, "RUN\0", 4) == 0);
    }
    CHECK(af_pin_map_payload(0x101, out) == 12 + 8 * 24);
    CHECK(af_pin_map_payload(0x10F, out) == 12 + 8 * 24);
    uint8_t name[8];
    pin(name, "SEL_C");
    CHECK(af_pin_resolve(name, 0x105) == af_pin_resolve((const uint8_t *)"J1-5\0\0\0\0", 0));
    CHECK(af_pin_resolve(name, 0x100) == NULL);
    CHECK(af_oricp_sda(0x103) == AF_LINE_J1_8);
    CHECK(af_oricp_sda(0x104) == AF_LINE_J1_10);
    CHECK(af_oricp_sda(2) == AF_LINE_NONE);
}

static void test_gpio(void) {
    sim_reset();
    onerom("fire-32-a");
    sim_boot(SIM_BOOT_BOOTSEL);
    start(&defaults);
    settle();
    uint8_t f[12] = {0};

    // A pin map name, and a connector name.
    pin(f, "SEL_A");
    af_put16(f + 8, AF_PIN_LEVEL_HIGH);
    CHECK(run(AF_SVC_GPIO, AF_OP_GPIO_SET, f, 12).error == 0);
    CHECK(levels[AF_LINE_J1_10] == AF_PIN_LEVEL_HIGH);
    inputs[AF_LINE_J1_8] = AF_PIN_LEVEL_LOW;
    pin(f, "J1-8");
    af_job_t job = run(AF_SVC_GPIO, AF_OP_GPIO_GET, f, 8);
    CHECK(job.error == 0 && job.reply_len == 4 && af_get16(reply) == 1);
    inputs[AF_LINE_J1_8] = AF_PIN_LEVEL_HIGH;
    run(AF_SVC_GPIO, AF_OP_GPIO_GET, f, 8);
    CHECK(af_get16(reply) == 2);

    // J1-7 and J1-9 can be driven and read. J1_7 isn't a pin's name.
    pin(f, "J1-7");
    af_put16(f + 8, AF_PIN_LEVEL_HIGH);
    CHECK(run(AF_SVC_GPIO, AF_OP_GPIO_SET, f, 12).error == 0);
    CHECK(levels[AF_LINE_J1_7] == AF_PIN_LEVEL_HIGH);
    inputs[AF_LINE_J1_9] = AF_PIN_LEVEL_LOW;
    pin(f, "J1-9");
    job = run(AF_SVC_GPIO, AF_OP_GPIO_GET, f, 8);
    CHECK(job.error == 0 && af_get16(reply) == 1);
    pin(f, "J1_7");
    CHECK(run(AF_SVC_GPIO, AF_OP_GPIO_SET, f, 12).error == AF_ERR_OUT_OF_RANGE);

    // J1-4 and J1-6 are low or released, and unreadable.
    pin(f, "J1-4");
    af_put16(f + 8, AF_PIN_LEVEL_HIGH);
    CHECK(run(AF_SVC_GPIO, AF_OP_GPIO_SET, f, 12).error == AF_ERR_OUT_OF_RANGE);
    af_put16(f + 8, AF_PIN_LEVEL_LOW);
    CHECK(run(AF_SVC_GPIO, AF_OP_GPIO_SET, f, 12).error == 0);
    CHECK(run(AF_SVC_GPIO, AF_OP_GPIO_GET, f, 8).error == AF_ERR_OUT_OF_RANGE);
    pin(f, "J1-1");
    af_put16(f + 8, AF_PIN_LEVEL_RELEASED);
    CHECK(run(AF_SVC_GPIO, AF_OP_GPIO_SET, f, 12).error == AF_ERR_OUT_OF_RANGE);
    CHECK(run(AF_SVC_GPIO, AF_OP_GPIO_GET, f, 8).error == AF_ERR_OUT_OF_RANGE);
    pin(f, "J1-3");
    af_put16(f + 8, 3);
    CHECK(run(AF_SVC_GPIO, AF_OP_GPIO_SET, f, 12).error == AF_ERR_OUT_OF_RANGE);

    // J2-2 is J1-3. While the claim holder uses the SWD lines Airfrog
    // doesn't use SWD itself.
    pin(f, "J2-2");
    af_put16(f + 8, AF_PIN_LEVEL_LOW);
    CHECK(run(AF_SVC_GPIO, AF_OP_GPIO_SET, f, 12).error == 0);
    CHECK(levels[AF_LINE_J1_3] == AF_PIN_LEVEL_LOW);
    unsigned swd = swd_starts;
    for (int i = 0; i < 3; i++) {
        m.now += af_target_poll(&t, 5000);
    }
    CHECK(swd_starts == swd);

    // J2-7 stops the console until the claim ends.
    pin(f, "J2-7");
    af_put16(f + 8, AF_PIN_LEVEL_HIGH);
    CHECK(run(AF_SVC_GPIO, AF_OP_GPIO_SET, f, 12).error == 0 && !console_on);
    af_target_claim_ended(&t);
    CHECK(console_on && t.owned == 0);
    CHECK(levels[AF_LINE_J1_3] == AF_PIN_LEVEL_RELEASED &&
          levels[AF_LINE_J1_4] == AF_PIN_LEVEL_RELEASED &&
          levels[AF_LINE_J1_7] == AF_PIN_LEVEL_RELEASED &&
          levels[AF_LINE_J2_7] == AF_PIN_LEVEL_RELEASED);
    m.now += af_target_poll(&t, 5000);
    CHECK(swd_starts == swd + 1);
}

// ---------------------------------------------------------------------------
// SWD_MEMORY
// ---------------------------------------------------------------------------

static af_job_t mem_read(uint32_t addr, uint32_t len, uint16_t width,
                         uint16_t flags) {
    uint8_t f[12];
    af_put32(f, addr);
    af_put32(f + 4, len);
    af_put16(f + 8, width);
    af_put16(f + 10, flags);
    return run(AF_SVC_SWD_MEMORY, AF_OP_SWD_MEMORY_READ, f, 12);
}

static af_job_t mem_write(uint32_t addr, const uint8_t *data, uint32_t len,
                          uint16_t width, uint16_t flags) {
    uint8_t f[8 + AF_MAX_TRANSFER + 4];
    af_put32(f, addr);
    af_put16(f + 4, width);
    af_put16(f + 6, flags);
    memcpy(f + 8, data, len);
    return run(AF_SVC_SWD_MEMORY, AF_OP_SWD_MEMORY_WRITE, f, 8 + len);
}

static void test_swd_memory_write(void) {
    sim_reset();
    sim_boot(SIM_BOOT_BOOTSEL);
    start(&defaults);
    settle();
    uint8_t d[AF_MAX_TRANSFER + 4];
    for (unsigned i = 0; i < sizeof(d); i++) {
        d[i] = (uint8_t)(i * 7 + 1);
    }
    af_job_t job = mem_write(SIM_RAM_BASE, d, 16, 4, 0);
    CHECK(job.error == 0 && job.reply_len == 0 && !memcmp(sim.ram, d, 16));
    job = mem_write(SIM_RAM_BASE + 18, d + 16, 6, 2, 0);
    CHECK(job.error == 0 && !memcmp(sim.ram + 18, d + 16, 6) &&
          !memcmp(sim.ram, d, 16));
    job = mem_write(SIM_RAM_BASE + 33, d + 30, 3, 1, 0);
    CHECK(job.error == 0 && !memcmp(sim.ram + 33, d + 30, 3));
    job = mem_write(SIM_RAM_BASE + 40, d, 1, 1, 0);
    CHECK(job.error == 0 && sim.ram[40] == d[0] && sim.ram[41] == 0);
    // Written back, the bytes read as written.
    job = mem_read(SIM_RAM_BASE + 18, 6, 2, 0);
    CHECK(job.error == 0 && !memcmp(reply, d + 16, 6));
    job = mem_write(SIM_RAM_BASE, d, AF_MAX_TRANSFER, 4, 0);
    CHECK(job.error == 0 && !memcmp(sim.ram, d, AF_MAX_TRANSFER));

    CHECK(mem_write(SIM_RAM_BASE + 2, d, 4, 4, 0).error == AF_ERR_OUT_OF_RANGE);
    CHECK(mem_write(SIM_RAM_BASE, d, 6, 4, 0).error == AF_ERR_OUT_OF_RANGE);
    CHECK(mem_write(SIM_RAM_BASE, d, 0, 4, 0).error == AF_ERR_OUT_OF_RANGE);
    CHECK(mem_write(SIM_RAM_BASE, d, 4, 3, 0).error == AF_ERR_OUT_OF_RANGE);
    CHECK(mem_write(SIM_RAM_BASE, d, AF_MAX_TRANSFER + 4, 4, 0).error ==
          AF_ERR_OUT_OF_RANGE);

    // A fault stops the write. Bytes before it were written.
    memset(sim.ram, 0, 32);
    sim.fault_addr = SIM_RAM_BASE + 8;
    CHECK(mem_write(SIM_RAM_BASE, d, 16, 4, 0).error == AF_ERR_MEMORY_FAULT);
    CHECK(sim.ram[8] == 0 && sim.ram[12] == 0);
    sim.fault_addr = SIM_RAM_BASE + 4;
    memset(sim.ram, 0, 32);
    CHECK(mem_write(SIM_RAM_BASE, d, 8, 1, 0).error == AF_ERR_MEMORY_FAULT);
    CHECK(sim.ram[3] == d[3] && sim.ram[4] == 0);
    sim.fault_addr = 0;

    // Non-secure accesses can't reach Secure RAM.
    CHECK(mem_write(SIM_RAM_BASE, d, 4, 4, 1).error == AF_ERR_MEMORY_FAULT);

    sim.aps[0].word_only = true;
    CHECK(mem_write(SIM_RAM_BASE, d, 2, 2, 0).error == AF_ERR_OUT_OF_RANGE);
    CHECK(mem_write(SIM_RAM_BASE, d, 4, 4, 0).error == 0);
    sim.aps[0].word_only = false;

    sim.disconnected = true;
    CHECK(mem_write(SIM_RAM_BASE, d, 4, 4, 0).error == AF_ERR_TRANSFER_FAILED);
    CHECK(t.identifying);
    sim.disconnected = false;

    sim_reset();
    sim.sdevice_en = false;
    start(&defaults);
    settle();
    CHECK(mem_write(SIM_RAM_BASE, d, 4, 4, 0).error == AF_ERR_OUT_OF_RANGE);
}

static void test_swd_memory(void) {
    sim_reset();
    sim_boot(SIM_BOOT_BOOTSEL);
    for (unsigned i = 0; i < 64; i++) {
        sim.ram[i] = (uint8_t)(i + 1);
    }
    start(&defaults);
    settle();
    af_job_t job = mem_read(SIM_RAM_BASE, 16, 4, 0);
    CHECK(job.error == 0 && job.reply_len == 16 && reply[0] == 1 &&
          reply[15] == 16);
    job = mem_read(SIM_RAM_BASE + 2, 6, 2, 0);
    CHECK(job.error == 0 && job.reply_len == 6 && reply[0] == 3 &&
          reply[5] == 8);
    job = mem_read(SIM_RAM_BASE + 3, 3, 1, 0);
    CHECK(job.error == 0 && reply[0] == 4 && reply[2] == 6);
    job = mem_read(SIM_RAM_BASE, AF_MAX_TRANSFER, 4, 0);
    CHECK(job.error == 0 && job.reply_len == AF_MAX_TRANSFER);

    CHECK(mem_read(SIM_RAM_BASE + 2, 4, 4, 0).error == AF_ERR_OUT_OF_RANGE);
    CHECK(mem_read(SIM_RAM_BASE, 6, 4, 0).error == AF_ERR_OUT_OF_RANGE);
    CHECK(mem_read(SIM_RAM_BASE, 0, 4, 0).error == AF_ERR_OUT_OF_RANGE);
    CHECK(mem_read(SIM_RAM_BASE, 4, 3, 0).error == AF_ERR_OUT_OF_RANGE);
    CHECK(mem_read(SIM_RAM_BASE, AF_MAX_TRANSFER + 4, 4, 0).error ==
          AF_ERR_OUT_OF_RANGE);

    sim.fault_addr = SIM_RAM_BASE + 8;
    CHECK(mem_read(SIM_RAM_BASE, 16, 4, 0).error == AF_ERR_MEMORY_FAULT);
    sim.fault_addr = 0;
    // Non-secure accesses reach the Non-secure VTOR. The simulated SAU makes
    // RAM Secure.
    job = mem_read(0xE000ED08u, 4, 4, 1);
    CHECK(job.error == 0 && af_get32(reply) == SIM_NSBOOT_VTOR);
    CHECK(mem_read(SIM_RAM_BASE, 4, 4, 1).error == AF_ERR_MEMORY_FAULT);

    // A MEM-AP whose CSW.Size is fixed at 32-bit.
    sim.aps[0].word_only = true;
    CHECK(mem_read(SIM_RAM_BASE, 2, 2, 0).error == AF_ERR_OUT_OF_RANGE);
    CHECK(mem_read(SIM_RAM_BASE, 4, 4, 0).error == 0);
    sim.aps[0].word_only = false;

    // No response: TRANSFER_FAILED, then a change check finds SWD gone.
    sim.disconnected = true;
    CHECK(mem_read(SIM_RAM_BASE, 4, 4, 0).error == AF_ERR_TRANSFER_FAILED);
    CHECK(t.identifying);
    sim.disconnected = false;

    // Secure state without Secure access requires NON_SECURE.
    sim_reset();
    sim.sdevice_en = false;
    start(&defaults);
    settle();
    CHECK(mem_read(0xE000ED08u, 4, 4, 0).error == AF_ERR_OUT_OF_RANGE);
    CHECK(mem_read(0xE000ED08u, 4, 4, 1).error == 0);
}

// ---------------------------------------------------------------------------
// PICOBOOT and RBCP
// ---------------------------------------------------------------------------

static size_t pb_fields(uint8_t *f, uint32_t timeout, uint8_t cmd,
                        uint8_t size, uint32_t transfer, uint32_t a0,
                        uint32_t a1) {
    memset(f, 0, 36);
    af_put32(f, timeout);
    uint8_t *p = f + 4;
    af_put32(p, 0x431FD10Bu);
    af_put32(p + 4, 77);
    p[8] = cmd;
    p[9] = size;
    af_put32(p + 12, transfer);
    af_put32(p + 16, a0);
    af_put32(p + 20, a1);
    return 36;
}

static void test_picoboot_rp2350(void) {
    sim_reset();
    sim_boot(SIM_BOOT_BOOTSEL);
    memset(sim.flash, 0xA5, 0x1000);
    start(&defaults);
    settle();
    uint8_t f[36 + 16];
    size_t n = pb_fields(f, 0, 0x84, 8, 16, FLASH, 16);
    af_job_t job = run(AF_SVC_PICOBOOT_RP2350_SWD, AF_OP_PICOBOOT_RP2350_SWD_COMMAND, f, n);
    CHECK(job.error == 0 && job.reply_len == 32 && af_get32(reply) == 77);
    CHECK(af_get32(reply + 4) == 0 && reply[16] == 0xA5);

    // An IN transfer over max_transfer.
    n = pb_fields(f, 0, 0x84, 8, AF_MAX_TRANSFER + 1, FLASH, 16);
    CHECK(run(AF_SVC_PICOBOOT_RP2350_SWD, AF_OP_PICOBOOT_RP2350_SWD_COMMAND, f, n).error ==
          AF_ERR_OUT_OF_RANGE);

    // Airfrog stops driving SWD while it has core 0 halted, then another
    // command connects again.
    m.now += af_target_poll(&t, 5000);
    af_target_poll(&t, 5000);
    CHECK(!t.identifying && !swd_driven);
    n = pb_fields(f, 0, 0x84, 8, 16, FLASH, 16);
    job = run(AF_SVC_PICOBOOT_RP2350_SWD, AF_OP_PICOBOOT_RP2350_SWD_COMMAND, f, n);
    CHECK(job.error == 0 && reply[16] == 0xA5);

    CHECK(run(AF_SVC_PICOBOOT_RP2350_SWD, AF_OP_PICOBOOT_RP2350_SWD_INTERFACE_RESET, NULL, 0)
              .error == 0);
    CHECK(run(AF_SVC_PICOBOOT_ORICP, AF_OP_PICOBOOT_ORICP_INTERFACE_RESET, NULL, 0).error ==
          AF_ERR_NOT_OFFERED);

    // REBOOT2 into the bootloader is a detected reset: TARGET follows, and
    // identification after the delay and the boot window.
    n = pb_fields(f, 0, 0x0A, 16, 0, 2, 50);
    unsigned before = changes;
    job = run(AF_SVC_PICOBOOT_RP2350_SWD, AF_OP_PICOBOOT_RP2350_SWD_COMMAND, f, n);
    CHECK(job.error == 0 && af_get32(reply + 4) == 0);
    CHECK(changes == before + 1 && t.identifying);
    CHECK(af_target_poll(&t, 5000) == 50u + af_boot_window_auto());
    settle();
    CHECK(!t.identifying && sim.boot == SIM_BOOT_BOOTSEL);

    // The core has left the boot ROM since TARGET was sent, without a reset.
    sim.core[0].vtor_s = FLASH;
    n = pb_fields(f, 0, 0x84, 8, 16, FLASH, 16);
    job = run(AF_SVC_PICOBOOT_RP2350_SWD, AF_OP_PICOBOOT_RP2350_SWD_COMMAND, f, n);
    CHECK(job.error == AF_ERR_NOT_OFFERED && t.identifying);
}

// A reset from the RP2350's boot ROM back into it is a change, at a change
// check and before a PICOBOOT command.
static void test_bootrom_reset(void) {
    sim_reset();
    sim_boot(SIM_BOOT_BOOTSEL);
    memset(sim.flash, 0xA5, 0x1000);
    start(&defaults);
    settle();
    CHECK(!t.identifying && t.found.boot_rom);

    // Checks after identification find no change.
    for (int i = 0; i < 3; i++) {
        m.now += af_target_poll(&t, 5000);
    }
    CHECK(!t.identifying);

    // A reset at a change check.
    sim_boot(SIM_BOOT_BOOTSEL);
    unsigned before = changes;
    m.now += af_target_poll(&t, 5000);
    af_target_poll(&t, 5000);
    CHECK(t.identifying && changes == before + 1);
    settle();
    CHECK(!t.identifying && t.found.boot_rom);
    m.now += af_target_poll(&t, 5000);
    af_target_poll(&t, 5000);
    CHECK(!t.identifying);

    // A reset before a command: NOT_OFFERED, then TARGET and identification.
    uint8_t f[36 + 16];
    size_t n = pb_fields(f, 0, 0x84, 8, 16, FLASH, 16);
    CHECK(run(AF_SVC_PICOBOOT_RP2350_SWD, AF_OP_PICOBOOT_RP2350_SWD_COMMAND, f, n).error == 0);
    sim_boot(SIM_BOOT_BOOTSEL);
    before = changes;
    CHECK(run(AF_SVC_PICOBOOT_RP2350_SWD, AF_OP_PICOBOOT_RP2350_SWD_COMMAND, f, n).error ==
          AF_ERR_NOT_OFFERED);
    CHECK(t.identifying && changes == before + 1);
    settle();
    CHECK(!t.identifying);
    af_job_t job = run(AF_SVC_PICOBOOT_RP2350_SWD, AF_OP_PICOBOOT_RP2350_SWD_COMMAND, f, n);
    CHECK(job.error == 0 && reply[16] == 0xA5);

    // A flash erase of three blocks sleeps before each, so other tasks run.
    uint8_t long_erase[36];
    size_t ln = pb_fields(long_erase, 0, 0x03, 8, 0, FLASH + 0x10000, 0x30000);
    unsigned slept = sleeps;
    CHECK(run(AF_SVC_PICOBOOT_RP2350_SWD, AF_OP_PICOBOOT_RP2350_SWD_COMMAND, long_erase, ln).error == 0);
    CHECK(sleeps - slept >= 3);

    // A command whose boot ROM call fails: TRANSFER_FAILED, then TARGET and
    // identification.
    uint8_t e[36];
    size_t en = pb_fields(e, 0, 0x03, 8, 0, FLASH, 0x1000);
    sim.core[0].call_crash = true;
    before = changes;
    CHECK(run(AF_SVC_PICOBOOT_RP2350_SWD, AF_OP_PICOBOOT_RP2350_SWD_COMMAND, e, en).error ==
          AF_ERR_TRANSFER_FAILED);
    CHECK(t.identifying && changes == before + 1);
    sim.core[0].call_crash = false;
    settle();
    CHECK(!t.identifying);
    job = run(AF_SVC_PICOBOOT_RP2350_SWD, AF_OP_PICOBOOT_RP2350_SWD_COMMAND, f, n);
    CHECK(job.error == 0 && reply[16] == 0xA5);
}

// Airfrog stops driving SWD 1 s after a PICOBOOT command, with change checks
// off too, except on a line a claim holder uses, which waits for the claim to
// end.
static void test_swd_idle(void) {
    sim_reset();
    sim_boot(SIM_BOOT_BOOTSEL);
    memset(sim.flash, 0xA5, 0x1000);
    af_settings_t s = defaults;
    s.change_check_ms = 0;
    start(&s);
    settle();
    uint8_t f[36 + 16];
    size_t n = pb_fields(f, 0, 0x84, 8, 16, FLASH, 16);
    CHECK(run(AF_SVC_PICOBOOT_RP2350_SWD, AF_OP_PICOBOOT_RP2350_SWD_COMMAND, f, n).error == 0);
    CHECK(swd_driven && af_target_poll(&t, 5000) == 1000);
    m.now += 999;
    af_target_poll(&t, 5000);
    CHECK(swd_driven);
    m.now += 1;
    CHECK(af_target_poll(&t, 5000) == 5000 && !swd_driven);
    // The next command connects again.
    af_job_t job = run(AF_SVC_PICOBOOT_RP2350_SWD, AF_OP_PICOBOOT_RP2350_SWD_COMMAND, f, n);
    CHECK(job.error == 0 && reply[16] == 0xA5);

    // With change checks on, the release comes first when it is due first.
    s.change_check_ms = 5000;
    af_target_set_settings(&t, &s);
    CHECK(run(AF_SVC_PICOBOOT_RP2350_SWD, AF_OP_PICOBOOT_RP2350_SWD_COMMAND, f, n).error == 0);
    CHECK(af_target_poll(&t, 10000) == 1000);
    s.change_check_ms = 0;
    af_target_set_settings(&t, &s);

    // A claim holder uses J1-3, then sends a command.
    uint8_t g[12] = {0};
    pin(g, "J1-3");
    af_put16(g + 8, AF_PIN_LEVEL_LOW);
    CHECK(run(AF_SVC_GPIO, AF_OP_GPIO_SET, g, 12).error == 0);
    CHECK(run(AF_SVC_PICOBOOT_RP2350_SWD, AF_OP_PICOBOOT_RP2350_SWD_COMMAND, f, n).error == 0);
    CHECK(swd_driven && af_target_poll(&t, 5000) == 5000);
    m.now += 2000;
    af_target_poll(&t, 5000);
    CHECK(swd_driven);
    af_target_claim_ended(&t);
    CHECK(!swd_driven && t.swd_idle_ms < 0);
}

static void oricp_target(void) {
    sim_reset();
    onerom("fire-24-g");
    sim_boot(SIM_BOOT_FLASH);
    start(&defaults);
    settle();
    CHECK(t.found.protocol);
}

static void test_picoboot_oricp(void) {
    oricp_target();
    uint8_t f[36 + 64];
    size_t n = pb_fields(f, 0, PB_READ, 8, 64, 100, 64);
    af_job_t job = run(AF_SVC_PICOBOOT_ORICP, AF_OP_PICOBOOT_ORICP_COMMAND, f, n);
    CHECK(job.error == 0 && job.reply_len == 16 + 64);
    CHECK(memcmp(reply + 16, m.mem + 100, 64) == 0);

    n = pb_fields(f, 0, PB_WRITE, 8, 64, 0, 64);
    memset(f + 36, 0x3C, 64);
    job = run(AF_SVC_PICOBOOT_ORICP, AF_OP_PICOBOOT_ORICP_COMMAND, f, 36 + 64);
    CHECK(job.error == 0 && job.reply_len == 16 && m.mem[63] == 0x3C);

    CHECK(run(AF_SVC_PICOBOOT_ORICP, AF_OP_PICOBOOT_ORICP_INTERFACE_RESET, NULL, 0).error ==
          0);
    CHECK(m.resets == 1);

    // REBOOT2 is a detected reset after its delay.
    n = pb_fields(f, 0, PB_REBOOT2, 16, 0, 0, 30);
    job = run(AF_SVC_PICOBOOT_ORICP, AF_OP_PICOBOOT_ORICP_COMMAND, f, n);
    CHECK(job.error == 0 && t.identifying);
    CHECK(af_target_poll(&t, 5000) == 30u + af_boot_window_auto());
    settle();
    CHECK(t.found.protocol);

    // timeout_ms expires while the command runs.
    m.busy_polls = 1000000;
    n = pb_fields(f, 50, PB_FLASH_ERASE, 8, 0, 0, 4096);
    job = run(AF_SVC_PICOBOOT_ORICP, AF_OP_PICOBOOT_ORICP_COMMAND, f, n);
    CHECK(job.error == AF_ERR_TRANSFER_FAILED);
    m.busy_polls = 0;
    m.status[9] = 0;

    // A client that has gone.
    gone = true;
    m.busy_polls = 100;
    job = run(AF_SVC_PICOBOOT_ORICP, AF_OP_PICOBOOT_ORICP_COMMAND, f, n);
    CHECK(job.error == AF_ERR_TRANSFER_FAILED && !t.identifying);
    gone = false;
    m.busy_polls = 0;
    m.status[9] = 0;

    // The firmware stops responding: TRANSFER_FAILED and a change check.
    m.present = false;
    n = pb_fields(f, 0, PB_READ, 8, 16, 0, 16);
    job = run(AF_SVC_PICOBOOT_ORICP, AF_OP_PICOBOOT_ORICP_COMMAND, f, n);
    CHECK(job.error == AF_ERR_TRANSFER_FAILED && t.identifying);
}

static void test_rbcp_oricp(void) {
    oricp_target();
    uint8_t f[12] = {0};
    af_put32(f + 4, 8);
    af_job_t job = run(AF_SVC_RBCP_ORICP, AF_OP_RBCP_ORICP_FRAME, f, 10);
    CHECK(job.error == 0 && job.reply_len == 16 && reply[5] == 0x01);

    af_put32(f + 4, AF_MAX_TRANSFER + 1);
    CHECK(run(AF_SVC_RBCP_ORICP, AF_OP_RBCP_ORICP_FRAME, f, 10).error ==
          AF_ERR_OUT_OF_RANGE);

    // RBCP_RESET is a detected reset.
    af_put32(f + 4, 0);
    f[8] = 0xAA;
    f[9] = 0xAA;
    unsigned before = changes;
    job = run(AF_SVC_RBCP_ORICP, AF_OP_RBCP_ORICP_FRAME, f, 10);
    CHECK(job.error == 0 && changes == before + 1 && t.identifying);

    // One that the firmware doesn't answer: NOT_OFFERED, as the target has
    // reset.
    settle();
    m.present = false;
    job = run(AF_SVC_RBCP_ORICP, AF_OP_RBCP_ORICP_FRAME, f, 10);
    CHECK(job.error == AF_ERR_NOT_OFFERED && t.identifying);
}

static void test_settings_change_checks(void) {
    sim_reset();
    sim_boot(SIM_BOOT_BOOTSEL);
    af_settings_t s = {0, 0, 0, 1, 3600, 10};
    start(&s);
    // No boot window: identification at the first poll.
    CHECK(af_target_poll(&t, 1000) == 1000 && !t.identifying);
    unsigned swd = swd_starts;
    for (int i = 0; i < 5; i++) {
        m.now += af_target_poll(&t, 1000);
    }
    CHECK(swd_starts == swd);
    // Turning change checks on.
    s.change_check_ms = 200;
    af_target_set_settings(&t, &s);
    CHECK(af_target_poll(&t, 1000) == 200);
    m.now += 200;
    af_target_poll(&t, 1000);
    CHECK(swd_starts == swd + 1);
    s.boot_window_ms = 3000;
    af_target_set_settings(&t, &s);
    sim_boot(SIM_BOOT_FLASH);
    m.now += 200;
    af_target_poll(&t, 1000);
    CHECK(t.identifying && af_target_poll(&t, 5000) == 3000);
}

static void test_mcu_rules(void) {
    CHECK(af_mcu_find(0x01002927u)->id == AF_MCU_RP2040);
    CHECK(af_mcu_find(0x10040927u)->id == AF_MCU_RP2350);
    CHECK(af_mcu_find(0x00423041u)->id == AF_MCU_STM32F401);
    CHECK(af_mcu_find(0x00433041u)->id == AF_MCU_STM32F401);
    CHECK(af_mcu_find(0x00431041u)->id == AF_MCU_STM32F411);
    CHECK(af_mcu_find(0x00413041u) == NULL);
    CHECK(af_mcu_find(0) == NULL);
    CHECK(af_firmware_find(AF_FIRMWARE_ONE_ROM)->oricp);
    CHECK(af_firmware_find(3) == NULL);
    CHECK(af_board_by_hw_rev("fire-24-eadb01") == 0x103);
    CHECK(af_board_by_hw_rev("fire-24-a") == 0);
    // The Pico's name is empty.
    CHECK(af_board_by_hw_rev("") == 0);
}

// Whether the text field at *pos is s, then moves past it.
static bool text_is(const uint8_t *p, size_t *pos, const char *s) {
    size_t n = af_get16(p + *pos);
    bool same = n == strlen(s) && memcmp(p + *pos + 2, s, n) == 0;
    *pos += 2 + n;
    return same;
}

static void test_boards(void) {
    uint8_t out[AF_COMMAND_REPLY_MAX];
    size_t len = af_boards_payload(out);
    CHECK(len <= AF_COMMAND_REPLY_MAX && af_get16(out) == 20);
    size_t pos = 2;
    uint32_t ids[20] = {0};
    for (unsigned i = 0; i < 20 && pos < len; i++) {
        size_t next = pos + 2 + af_get16(out + pos);
        pos += 2;
        ids[i] = af_get32(out + pos);
        pos += 4;
        if (ids[i] == 1) {
            CHECK(text_is(out, &pos, "Pico") && text_is(out, &pos, ""));
        } else if (ids[i] == 4) {
            CHECK(text_is(out, &pos, "Black Pill") &&
                  text_is(out, &pos, ""));
        } else if (ids[i] == 0x104) {
            CHECK(text_is(out, &pos, "One ROM") &&
                  text_is(out, &pos, "fire-24-f"));
        } else {
            pos += 2 + af_get16(out + pos);
            pos += 2 + af_get16(out + pos);
        }
        CHECK(pos == next);
    }
    CHECK(pos == len && ids[0] == 1 && ids[3] == 4 && ids[4] == 0x100 &&
          ids[19] == 0x10F);
}

int main(void) {
    RUN(test_boot_window_then_identify);
    RUN(test_onerom_running);
    RUN(test_onerom_silent);
    RUN(test_onerom_in_bootloader);
    RUN(test_onerom_versions);
    RUN(test_lab);
    RUN(test_swd_absent);
    RUN(test_secure_access_off);
    RUN(test_stm32);
    RUN(test_unknown_mcu);
    RUN(test_rp2040);
    RUN(test_identify);
    RUN(test_identify_overrides_swd);
    RUN(test_reset);
    RUN(test_reset_hung);
    RUN(test_reset_pins);
    RUN(test_board_setting);
    RUN(test_gpio);
    RUN(test_swd_memory);
    RUN(test_swd_memory_write);
    RUN(test_picoboot_rp2350);
    RUN(test_picoboot_oricp);
    RUN(test_rbcp_oricp);
    RUN(test_settings_change_checks);
    RUN(test_swd_idle);
    RUN(test_bootrom_reset);
    RUN(test_mcu_rules);
    RUN(test_boards);
    printf("%d checks, %d failed\n", checks, failures);
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
