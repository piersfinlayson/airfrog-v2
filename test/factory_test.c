// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Host tests of components/recovery's request handling, the factory app's
// part of docs/recovery-protocol.md. The I2C One ROM is the recovery
// firmware's own device (onerom/src/oricp.c) on a fake flash, and Airfrog's
// flash is a fake slot.

#include <stdlib.h>
#include <string.h>

#include "airfrog_image.h"
#include "check.h"
#include "oricp.h"
#include "proto.h"
#include "request.h"

int failures;
int checks;
const char *current;

#define FLASH_BASE 0x10000000u
#define FLASH_SIZE 0x200000u
#define SLOT 0x180000u
#define MODEL 1u

// One ROM: the device, its flash and the I2C transactions to it.
static uint8_t *onerom;
static oricp_t dev;
static int64_t now;
static unsigned transactions;
static int fail_from;
static int fail_count;
static bool program_fails;
static unsigned programs;
// Where not 0, replaces the code of a failed PICOBOOT status.
static uint32_t status_code;
// The status of this command reads in progress whatever the device's.
static uint8_t stuck_cmd;
// Where 0 or more, every READ after this many reads in progress.
static int stuck_after_reads;
static int reads_sent;

// Airfrog: the slot and the factory app's writes.
static uint8_t *slot;
static uint32_t slot_size;
static bool begin_ok, verify_ok, select_ok, erase_ok;
// A write at this offset fails.
static uint32_t write_fails_at;
static int begins, verifies, selects, erases, writes;
// action_started() calls, and the slot and settings erases before the first.
static int starts, begins_at_start, erases_at_start;
// Every line logged since setup(), each ended by a newline.
static char logged[4096];

static uint8_t dev_read(void *ctx, uint32_t addr) {
    (void)ctx;
    return addr - FLASH_BASE < FLASH_SIZE ? onerom[addr - FLASH_BASE] : 0;
}

static bool dev_result(void *ctx, uint32_t result) {
    (void)ctx;
    programs++;
    if (program_fails) {
        return false;
    }
    uint8_t *was = onerom + (AF_RECOVERY_REQUEST_ADDR - FLASH_BASE);
    uint8_t page[ORICP_PAGE];
    oricp_result_page(was, result, page);
    for (unsigned i = 0; i < ORICP_PAGE; i++) {
        was[i] &= page[i];
    }
    return true;
}

static uint32_t dev_now(void *ctx) {
    (void)ctx;
    return (uint32_t)now;
}

static const oricp_ops_t dev_ops = {
    .read = dev_read,
    .result = dev_result,
    .now_ms = dev_now,
};

// A transaction, unless it is one of the failing ones. With the bus the
// wrong way round, every transaction fails.
static bool transaction(void *ctx) {
    int n = (int)transactions++;
    bool swapped = ctx != NULL;
    return !swapped && !(fail_from >= 0 && n >= fail_from &&
                         (fail_count < 0 || n < fail_from + fail_count));
}

static bool bus_write(void *ctx, uint8_t ptr, const uint8_t *data, size_t len) {
    if (!transaction(ctx)) {
        return false;
    }
    if (ptr == AF_PTR_PB_COMMAND && len == ORICP_PACKET_LEN && data[8] == 0x84) {
        reads_sent++;
    }
    oricp_receive(&dev, ptr);
    for (size_t i = 0; i < len; i++) {
        oricp_receive(&dev, data[i]);
    }
    oricp_finish(&dev);
    oricp_poll(&dev);
    return true;
}

static bool bus_read(void *ctx, uint8_t ptr, uint8_t *buf, size_t len) {
    if (!transaction(ctx)) {
        return false;
    }
    oricp_receive(&dev, ptr);
    oricp_finish(&dev);
    for (size_t i = 0; i < len; i++) {
        buf[i] = oricp_request(&dev);
    }
    oricp_finish(&dev);
    oricp_poll(&dev);
    if (status_code && ptr == AF_PTR_PB_STATUS && len >= 8 && af_get32(buf + 4) != 0) {
        af_put32(buf + 4, status_code);
    }
    if (ptr == AF_PTR_PB_STATUS && len >= 10 &&
        ((stuck_cmd && buf[8] == stuck_cmd) ||
         (stuck_after_reads >= 0 && reads_sent > stuck_after_reads && buf[8] == 0x84))) {
        buf[9] = 1;
    }
    return true;
}

static void bus_recover(void *ctx) {
    (void)ctx;
}

static int64_t bus_now(void *ctx) {
    (void)ctx;
    return now;
}

static void bus_sleep(void *ctx, uint32_t ms) {
    (void)ctx;
    now += ms;
    oricp_poll(&dev);
}

static bool bus_cancelled(void *ctx) {
    (void)ctx;
    return false;
}

static int swapped_marker;
static const af_bus_t right = {NULL, bus_write, bus_read, bus_recover, bus_now, bus_sleep, bus_cancelled};
static const af_bus_t wrong = {&swapped_marker, bus_write, bus_read, bus_recover, bus_now, bus_sleep, bus_cancelled};

static int fl_choose(void *ctx, uint32_t *size) {
    (void)ctx;
    *size = slot_size;
    return 1;
}

static bool fl_erase_slot(void *ctx) {
    (void)ctx;
    begins++;
    memset(slot, 0xFF, SLOT + 1);
    return begin_ok;
}

static bool fl_write(void *ctx, uint32_t offset, const uint8_t *data, size_t len) {
    (void)ctx;
    writes++;
    if (offset + len > slot_size || offset == write_fails_at) {
        return false;
    }
    memcpy(slot + offset, data, len);
    return true;
}

static bool fl_verify(void *ctx) {
    (void)ctx;
    verifies++;
    return verify_ok;
}

static bool fl_select(void *ctx) {
    (void)ctx;
    selects++;
    return select_ok;
}

static bool fl_erase(void *ctx) {
    (void)ctx;
    erases++;
    return erase_ok;
}

static void fl_started(void *ctx) {
    (void)ctx;
    if (starts++ == 0) {
        begins_at_start = begins;
        erases_at_start = erases;
    }
}

static void fl_log(void *ctx, const char *line) {
    (void)ctx;
    size_t used = strlen(logged);
    snprintf(logged + used, sizeof(logged) - used, "%s\n", line);
}

// Whether line was logged since setup().
static bool was_logged(const char *line) {
    size_t n = strlen(line);
    for (const char *p = logged; (p = strstr(p, line)) != NULL; p++) {
        if ((p == logged || p[-1] == '\n') && p[n] == '\n') {
            return true;
        }
    }
    return false;
}

static const request_flash_t flash = {
    .choose = fl_choose,
    .erase_slot = fl_erase_slot,
    .write = fl_write,
    .verify = fl_verify,
    .select = fl_select,
    .erase_settings = fl_erase,
    .action_started = fl_started,
    .log = fl_log,
};

static uint8_t *header(void) {
    return onerom + (AF_RECOVERY_REQUEST_ADDR - FLASH_BASE);
}

static uint8_t *image(void) {
    return onerom + (AF_RECOVERY_IMAGE_ADDR - FLASH_BASE);
}

// A request as the Airfrog library writes it: an erased sector with the
// header, the result byte erased, and an image of size bytes for model.
static void request(uint8_t action, uint32_t size, uint16_t model) {
    memset(onerom, 0xFF, FLASH_SIZE);
    memset(header(), 0xFF, 0x1000);
    uint8_t *h = header();
    memset(h, 0, AF_RECOVERY_REQUEST_LEN);
    memcpy(h, AF_RECOVERY_REQUEST_MAGIC, 4);
    h[AF_RECOVERY_REQUEST_VERSION_OFFSET] = AF_RECOVERY_REQUEST_VERSION;
    h[AF_RECOVERY_REQUEST_ACTION_OFFSET] = action;
    h[AF_RECOVERY_REQUEST_RESULT_OFFSET] = 0xFF;
    af_put32(h + AF_RECOVERY_REQUEST_RESULT_ADDR_OFFSET, AF_RECOVERY_RESULT_ADDR);
    if (action == REQUEST_REINSTALL) {
        for (uint32_t i = 0; i < size; i++) {
            image()[i] = (uint8_t)(i * 7 + (i >> 9));
        }
        af_put16(image() + AF_IMAGE_MODEL_OFFSET, model);
        af_put32(h + AF_RECOVERY_REQUEST_IMAGE_SIZE_OFFSET, size);
        af_sha256_t ctx;
        af_sha256_init(&ctx);
        af_sha256_update(&ctx, image(), size);
        af_sha256_final(&ctx, h + AF_RECOVERY_REQUEST_IMAGE_SHA256_OFFSET);
    }
}

static void setup(void) {
    now = 0;
    transactions = 0;
    fail_from = -1;
    fail_count = -1;
    program_fails = false;
    status_code = 0;
    stuck_cmd = 0;
    stuck_after_reads = -1;
    reads_sent = 0;
    programs = 0;
    slot_size = SLOT;
    begin_ok = verify_ok = select_ok = erase_ok = true;
    write_fails_at = UINT32_MAX;
    begins = verifies = selects = erases = writes = 0;
    starts = begins_at_start = erases_at_start = 0;
    logged[0] = 0;
    oricp_init(&dev, &dev_ops);
}

static request_outcome_t run(request_result_t *res) {
    const af_bus_t *buses[2] = {&right, &wrong};
    *res = 0;
    return request_run(buses, 2, &flash, MODEL, res);
}

static uint32_t written_result(void) {
    return af_get32(onerom + (AF_RECOVERY_RESULT_ADDR - FLASH_BASE));
}

// The result, the header's result byte and its zeroed magic.
static void check_result(request_result_t want) {
    CHECK(written_result() == want);
    CHECK(header()[AF_RECOVERY_REQUEST_RESULT_OFFSET] == want);
    CHECK(af_get32(header()) == 0);
    CHECK(programs == 1);
    CHECK(oricp_poll(&dev));
}

static void test_reinstall(void) {
    static const uint32_t sizes[] = {1, 4095, 4096, 4097, 300001, AF_RECOVERY_IMAGE_MAX};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        uint32_t size = sizes[i] < AF_IMAGE_MODEL_OFFSET + 2 ? AF_IMAGE_MODEL_OFFSET + 2
                                                               : sizes[i];
        setup();
        request(REQUEST_REINSTALL, size, MODEL);
        request_result_t res;
        CHECK(run(&res) == REQUEST_RAN);
        CHECK(res == REQUEST_DONE);
        CHECK(memcmp(slot, image(), size) == 0);
        CHECK(slot[size] == 0xFF);
        CHECK(begins == 1 && verifies == 1 && selects == 1 && erases == 0);
        CHECK(writes == (int)((size + REQUEST_CHUNK - 1) / REQUEST_CHUNK));
        CHECK(was_logged("Reinstalling firmware"));
        CHECK(was_logged("Erasing firmware partition ota_1"));
        CHECK(was_logged("Recovery complete"));
        check_result(REQUEST_DONE);
    }
}

static void test_erase_settings(void) {
    setup();
    request(REQUEST_ERASE_SETTINGS, 0, 0);
    request_result_t res;
    CHECK(run(&res) == REQUEST_RAN);
    CHECK(res == REQUEST_DONE);
    CHECK(erases == 1 && begins == 0 && selects == 0);
    CHECK(was_logged("Erasing settings"));
    check_result(REQUEST_DONE);

    setup();
    request(REQUEST_ERASE_SETTINGS, 0, 0);
    erase_ok = false;
    CHECK(run(&res) == REQUEST_RAN);
    CHECK(res == REQUEST_ERASE_FAILED);
    CHECK(was_logged("Settings erase failed"));
    CHECK(was_logged("Recovery failed: error code 8"));
    check_result(REQUEST_ERASE_FAILED);
}

// An image too short to contain the model number fails.
static void test_no_model(void) {
    setup();
    request(REQUEST_REINSTALL, AF_IMAGE_MODEL_OFFSET + 1, MODEL);
    request_result_t res;
    CHECK(run(&res) == REQUEST_RAN);
    CHECK(res == REQUEST_INVALID_FIRMWARE);
    CHECK(begins == 0 && writes == 0);
    CHECK(was_logged("Image too short to contain an Airfrog model"));
    check_result(REQUEST_INVALID_FIRMWARE);
}

static void test_other_model(void) {
    setup();
    request(REQUEST_REINSTALL, 5000, MODEL + 1);
    request_result_t res;
    CHECK(run(&res) == REQUEST_RAN);
    CHECK(res == REQUEST_WRONG_MODEL);
    // Checked in the first READ, before the slot is erased.
    CHECK(begins == 0 && writes == 0 && selects == 0);
    CHECK(was_logged("Airfrog model mismatch: image model 2"));
    CHECK(!was_logged("Erasing firmware partition ota_1"));
    check_result(REQUEST_WRONG_MODEL);

    // ESP-IDF's verification fails another model's image on its chip, so
    // the model is checked first.
    setup();
    request(REQUEST_REINSTALL, 5000, MODEL + 1);
    verify_ok = false;
    CHECK(run(&res) == REQUEST_RAN);
    CHECK(res == REQUEST_WRONG_MODEL);
    CHECK(verifies == 0);
    check_result(REQUEST_WRONG_MODEL);
}

static void test_wrong_sha256(void) {
    setup();
    request(REQUEST_REINSTALL, 9000, MODEL);
    header()[AF_RECOVERY_REQUEST_IMAGE_SHA256_OFFSET + 31] ^= 1;
    request_result_t res;
    CHECK(run(&res) == REQUEST_RAN);
    CHECK(res == REQUEST_SHA256_MISMATCH);
    CHECK(verifies == 0 && selects == 0);
    CHECK(was_logged("Image SHA-256 mismatch"));
    CHECK(was_logged("Recovery failed: error code 3"));
    check_result(REQUEST_SHA256_MISMATCH);
}

// The header's size is longer than the image the target holds.
static void test_short_image(void) {
    setup();
    request(REQUEST_REINSTALL, 9000, MODEL);
    af_put32(header() + AF_RECOVERY_REQUEST_IMAGE_SIZE_OFFSET, 9500);
    request_result_t res;
    CHECK(run(&res) == REQUEST_RAN);
    CHECK(res == REQUEST_SHA256_MISMATCH);
    CHECK(selects == 0);
    check_result(REQUEST_SHA256_MISMATCH);
}

static void test_too_large(void) {
    setup();
    request(REQUEST_REINSTALL, 5000, MODEL);
    af_put32(header() + AF_RECOVERY_REQUEST_IMAGE_SIZE_OFFSET, AF_RECOVERY_IMAGE_MAX + 1);
    request_result_t res;
    CHECK(run(&res) == REQUEST_RAN);
    CHECK(res == REQUEST_TOO_LARGE);
    CHECK(begins == 0 && writes == 0);
    CHECK(was_logged("Image size not in 1-1572864: 1572865"));
    check_result(REQUEST_TOO_LARGE);

    // A byte larger than the slot, which is smaller here.
    setup();
    request(REQUEST_REINSTALL, 5000, MODEL);
    slot_size = 4999;
    CHECK(run(&res) == REQUEST_RAN);
    CHECK(res == REQUEST_TOO_LARGE);
    CHECK(begins == 0 && writes == 0);
    CHECK(was_logged("Image larger than the firmware partition: 5000 bytes"));
    check_result(REQUEST_TOO_LARGE);

    // Size 0, with the SHA-256 of nothing.
    setup();
    request(REQUEST_REINSTALL, 5000, MODEL);
    af_put32(header() + AF_RECOVERY_REQUEST_IMAGE_SIZE_OFFSET, 0);
    af_sha256_t empty;
    af_sha256_init(&empty);
    af_sha256_final(&empty, header() + AF_RECOVERY_REQUEST_IMAGE_SHA256_OFFSET);
    CHECK(run(&res) == REQUEST_RAN);
    CHECK(res == REQUEST_INVALID_FIRMWARE);
    CHECK(begins == 0);
    CHECK(was_logged("Image size not in 1-1572864: 0"));
    check_result(REQUEST_INVALID_FIRMWARE);
}

static void test_flash_failures(void) {
    request_result_t res;
    static const struct {
        bool *flag;
        request_result_t result;
        const char *line;
    } failures_[] = {
        {&begin_ok, REQUEST_ERASE_FAILED, "Firmware partition erase failed: ota_1"},
        {&verify_ok, REQUEST_INVALID_FIRMWARE, "Image verification failed"},
        {&select_ok, REQUEST_WRITE_FAILED, "otadata write failed"},
    };
    for (size_t i = 0; i < sizeof(failures_) / sizeof(failures_[0]); i++) {
        setup();
        request(REQUEST_REINSTALL, 5000, MODEL);
        *failures_[i].flag = false;
        CHECK(run(&res) == REQUEST_RAN);
        CHECK(res == failures_[i].result);
        CHECK(was_logged(failures_[i].line));
        check_result(failures_[i].result);
    }
    // A failed write.
    setup();
    request(REQUEST_REINSTALL, 5000, MODEL);
    write_fails_at = 4096;
    CHECK(run(&res) == REQUEST_RAN);
    CHECK(res == REQUEST_WRITE_FAILED);
    CHECK(was_logged("Flash write failed at offset 4096"));
    check_result(REQUEST_WRITE_FAILED);
}

// A header without the magic isn't a request, and no result is written.
static void test_not_a_request(void) {
    setup();
    request(REQUEST_REINSTALL, 5000, MODEL);
    header()[0] = 'X';
    request_result_t res;
    CHECK(run(&res) == REQUEST_NONE);
    CHECK(begins == 0 && erases == 0 && programs == 0);
    CHECK(written_result() == 0xFFFFFFFFu);
    CHECK(was_logged("Request not found"));

    // An erased header, as when One ROM's flash holds no request.
    setup();
    memset(onerom, 0xFF, FLASH_SIZE);
    CHECK(run(&res) == REQUEST_NONE);
    CHECK(was_logged("Request not found"));
}

// A header with the magic that isn't valid gets result 9 at One ROM's result
// address, whatever its own result address.
static void test_header_invalid(void) {
    static const struct {
        uint8_t action;
        unsigned offset;
        uint8_t value;
    } changes[] = {
        {REQUEST_REINSTALL, AF_RECOVERY_REQUEST_VERSION_OFFSET, 2},
        {REQUEST_REINSTALL, AF_RECOVERY_REQUEST_ACTION_OFFSET, 0},
        {REQUEST_REINSTALL, AF_RECOVERY_REQUEST_ACTION_OFFSET, 3},
        {REQUEST_REINSTALL, AF_RECOVERY_REQUEST_ZERO_OFFSET, 1},
        {REQUEST_REINSTALL, AF_RECOVERY_REQUEST_RESERVED_OFFSET, 1},
        {REQUEST_REINSTALL, AF_RECOVERY_REQUEST_LEN - 1, 1},
        // An erase's image size and SHA-256 are zero.
        {REQUEST_ERASE_SETTINGS, AF_RECOVERY_REQUEST_IMAGE_SIZE_OFFSET, 1},
        {REQUEST_ERASE_SETTINGS, AF_RECOVERY_REQUEST_IMAGE_SIZE_OFFSET + 3, 1},
        {REQUEST_ERASE_SETTINGS, AF_RECOVERY_REQUEST_IMAGE_SHA256_OFFSET, 1},
        {REQUEST_ERASE_SETTINGS, AF_RECOVERY_REQUEST_IMAGE_SHA256_OFFSET + 31, 1},
    };
    for (size_t i = 0; i < sizeof(changes) / sizeof(changes[0]); i++) {
        setup();
        request(changes[i].action, 5000, MODEL);
        header()[changes[i].offset] = changes[i].value;
        af_put32(header() + AF_RECOVERY_REQUEST_RESULT_ADDR_OFFSET, AF_RECOVERY_RESULT_ADDR + 4);
        request_result_t res;
        CHECK(run(&res) == REQUEST_RAN);
        CHECK(res == REQUEST_HEADER_INVALID);
        CHECK(begins == 0 && erases == 0);
        CHECK(was_logged("Request header not valid"));
        CHECK(was_logged("Recovery failed: error code 9"));
        check_result(REQUEST_HEADER_INVALID);
    }
}

// A device whose command stays in progress ends at the deadline with result
// 6, which is still written.
static void test_deadline(void) {
    setup();
    request(REQUEST_REINSTALL, 9000, MODEL);
    stuck_cmd = 0x84;
    request_result_t res;
    CHECK(run(&res) == REQUEST_RAN);
    CHECK(res == REQUEST_ONEROM_UNREADABLE);
    CHECK(now >= REQUEST_DEADLINE_MS && now < REQUEST_DEADLINE_MS + 1000);
    CHECK(was_logged("Request read failed"));
    CHECK(was_logged("Request took longer than 120 s"));
    check_result(REQUEST_ONEROM_UNREADABLE);

    // The same part way through the image: the header's READ and the image's
    // first READ complete, then the device holds the second. Nothing is
    // selected.
    setup();
    request(REQUEST_REINSTALL, 9000, MODEL);
    stuck_after_reads = 2;
    CHECK(run(&res) == REQUEST_RAN);
    CHECK(res == REQUEST_ONEROM_UNREADABLE);
    CHECK(was_logged("Image read failed at offset 4096"));
    CHECK(was_logged("Request took longer than 120 s"));
    CHECK(begins == 1 && selects == 0);
    check_result(REQUEST_ONEROM_UNREADABLE);
}

// The fast blink starts once, before the slot or the settings are erased,
// when the request is a valid one.
static void test_action_started(void) {
    request_result_t res;
    setup();
    request(REQUEST_REINSTALL, 5000, MODEL);
    CHECK(run(&res) == REQUEST_RAN && res == REQUEST_DONE);
    CHECK(starts == 1 && begins_at_start == 0);

    setup();
    request(REQUEST_ERASE_SETTINGS, 0, 0);
    CHECK(run(&res) == REQUEST_RAN && res == REQUEST_DONE);
    CHECK(starts == 1 && erases_at_start == 0);

    // A reinstall that fails before the slot is erased has started.
    setup();
    request(REQUEST_REINSTALL, 5000, MODEL + 1);
    CHECK(run(&res) == REQUEST_RAN && res == REQUEST_WRONG_MODEL);
    CHECK(starts == 1);

    // Not found, not a request, not valid, or not read: the status LED stays
    // lit.
    setup();
    request(REQUEST_ERASE_SETTINGS, 0, 0);
    const af_bus_t *buses[2] = {&wrong, &wrong};
    CHECK(request_run(buses, 2, &flash, MODEL, &res) == REQUEST_NOT_FOUND);
    CHECK(starts == 0);

    setup();
    request(REQUEST_REINSTALL, 5000, MODEL);
    header()[0] = 'X';
    CHECK(run(&res) == REQUEST_NONE);
    CHECK(starts == 0);

    setup();
    request(REQUEST_ERASE_SETTINGS, 0, 0);
    header()[AF_RECOVERY_REQUEST_VERSION_OFFSET] = 2;
    CHECK(run(&res) == REQUEST_RAN && res == REQUEST_HEADER_INVALID);
    CHECK(starts == 0);

    setup();
    request(REQUEST_ERASE_SETTINGS, 0, 0);
    fail_from = 1;
    fail_count = 4 * 3;
    CHECK(run(&res) == REQUEST_RAN && res == REQUEST_ONEROM_UNREADABLE);
    CHECK(starts == 0);
}

// The slot written is never the one Airfrog starts.
static void test_install_slot(void) {
    static const struct {
        int selected;
        bool valid0, valid1;
        int slot;
    } cases[] = {
        {0, true, true, 1},  {1, true, true, 0},  {0, false, true, 0},
        {1, true, false, 1}, {0, false, false, 0}, {-1, false, false, 0},
        {-1, true, false, 1}, {-1, false, true, 0}, {-1, true, true, 0},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const bool valid[2] = {cases[i].valid0, cases[i].valid1};
        CHECK(request_install_slot(cases[i].selected, valid) == cases[i].slot);
    }
}

// One ROM's own results when Airfrog stops.
static void test_onerom_quiet(void) {
    // No command within 15 s of the device starting.
    setup();
    request(REQUEST_REINSTALL, 5000, MODEL);
    now = 100;
    oricp_init(&dev, &dev_ops);
    now = 100 + ORICP_START_WAIT_MS - 1;
    CHECK(oricp_quiet(&dev, 100) == 0);
    now++;
    CHECK(oricp_quiet(&dev, 100) == AF_RECOVERY_ONEROM_NOT_READ);

    // An identity read isn't a command.
    setup();
    request(REQUEST_REINSTALL, 5000, MODEL);
    uint8_t id[16];
    bus_read(NULL, 0xF0, id, sizeof(id));
    now = ORICP_START_WAIT_MS;
    CHECK(oricp_quiet(&dev, 0) == AF_RECOVERY_ONEROM_NOT_READ);

    // 30 s without a transaction once the request has started.
    setup();
    request(REQUEST_REINSTALL, 5000, MODEL);
    uint8_t p[ORICP_PACKET_LEN] = {0};
    af_put32(p, 0x431fd10bu);
    af_put32(p + 4, 1);
    p[8] = 0x84;
    af_put32(p + 12, 64);
    af_put32(p + 16, AF_RECOVERY_REQUEST_ADDR);
    af_put32(p + 20, 64);
    now = 20000;
    bus_write(NULL, 0xE0, p, sizeof(p));
    CHECK(oricp_quiet(&dev, 0) == 0);
    now = 20000 + ORICP_SILENT_MS - 1;
    CHECK(oricp_quiet(&dev, 0) == 0);
    now++;
    CHECK(oricp_quiet(&dev, 0) == AF_RECOVERY_ONEROM_STOPPED);

    // Recording it is the result's page program.
    uint8_t *was = header();
    uint8_t page[ORICP_PAGE];
    oricp_result_page(was, AF_RECOVERY_ONEROM_STOPPED, page);
    CHECK(page[AF_RECOVERY_REQUEST_RESULT_OFFSET] == AF_RECOVERY_ONEROM_STOPPED);
    CHECK(af_get32(page) == 0);

    // A request that ran: nothing to record.
    setup();
    request(REQUEST_ERASE_SETTINGS, 0, 0);
    request_result_t res;
    CHECK(run(&res) == REQUEST_RAN);
    now += ORICP_SILENT_MS;
    CHECK(oricp_quiet(&dev, 0) == 0);

    // A result whose status Airfrog doesn't read ends One ROM's request 30 s
    // after the result.
    setup();
    request(REQUEST_ERASE_SETTINGS, 0, 0);
    af_put32(p + 4, 2);
    p[8] = 0x05;
    af_put32(p + 12, 4);
    af_put32(p + 16, AF_RECOVERY_RESULT_ADDR);
    af_put32(p + 20, 4);
    bus_write(NULL, 0xE0, p, sizeof(p));
    uint8_t word[4] = {1, 0, 0, 0};
    bus_write(NULL, 0xE1, word, sizeof(word));
    CHECK(dev.result_written);
    CHECK(oricp_quiet(&dev, 0) == 0);
    now += ORICP_SILENT_MS - 1;
    CHECK(!oricp_poll(&dev));
    now++;
    CHECK(oricp_poll(&dev));
}

static void test_not_found(void) {
    setup();
    request(REQUEST_ERASE_SETTINGS, 0, 0);
    const af_bus_t *buses[2] = {&wrong, &wrong};
    request_result_t res;
    CHECK(request_run(buses, 2, &flash, MODEL, &res) == REQUEST_NOT_FOUND);
    CHECK(now >= REQUEST_FIND_MS && now < REQUEST_FIND_MS + 2 * REQUEST_FIND_POLL_MS);
    CHECK(erases == 0);
    CHECK(was_logged("Target I2C device not found"));

    // SDA on the other line.
    setup();
    request(REQUEST_ERASE_SETTINGS, 0, 0);
    const af_bus_t *other[2] = {&wrong, &right};
    CHECK(request_run(other, 2, &flash, MODEL, &res) == REQUEST_RAN);
    CHECK(res == REQUEST_DONE);

    // The device answers after 4 s.
    setup();
    request(REQUEST_ERASE_SETTINGS, 0, 0);
    fail_from = 0;
    fail_count = 75;
    CHECK(run(&res) == REQUEST_RAN);
    CHECK(res == REQUEST_DONE);
}

// Failed transactions are repeated.
static void test_retries(void) {
    for (int from = 0; from < 40; from += 3) {
        setup();
        request(REQUEST_REINSTALL, 5000, MODEL);
        fail_from = 2 + from;
        fail_count = 2;
        request_result_t res;
        CHECK(run(&res) == REQUEST_RAN);
        CHECK(res == REQUEST_DONE);
        check_result(REQUEST_DONE);
    }
    // Every transaction fails from part way through the image: no result is
    // written.
    setup();
    request(REQUEST_REINSTALL, 5000, MODEL);
    fail_from = 20;
    fail_count = -1;
    request_result_t res;
    CHECK(run(&res) == REQUEST_RESULT_UNWRITTEN);
    CHECK(res == REQUEST_ONEROM_UNREADABLE);
    CHECK(programs == 0);
    CHECK(was_logged("Image read failed at offset 0"));
    CHECK(was_logged("I2C device not responding"));
    CHECK(was_logged("Result write failed"));
}

// The header can't be read: the result goes to One ROM's result address.
static void test_header_unread(void) {
    setup();
    request(REQUEST_ERASE_SETTINGS, 0, 0);
    // The identity read, then every transaction of the header's READ.
    fail_from = 1;
    fail_count = 4 * 3;
    request_result_t res;
    CHECK(run(&res) == REQUEST_RAN);
    CHECK(res == REQUEST_ONEROM_UNREADABLE);
    CHECK(erases == 0);
    CHECK(was_logged("Request read failed"));
    CHECK(was_logged("Recovery failed: error code 6"));
    check_result(REQUEST_ONEROM_UNREADABLE);
}

// The device fails a WRITE to another address with its status, which the log
// identifies by name.
static void test_status_name(void) {
    setup();
    request(REQUEST_ERASE_SETTINGS, 0, 0);
    af_put32(header() + AF_RECOVERY_REQUEST_RESULT_ADDR_OFFSET, AF_RECOVERY_RESULT_ADDR + 4);
    request_result_t res;
    CHECK(run(&res) == REQUEST_RESULT_UNWRITTEN);
    CHECK(was_logged("Result write failed"));
    CHECK(was_logged("PICOBOOT command failed: INVALID_ADDRESS"));

    // A status the RP2350 datasheet doesn't name.
    setup();
    request(REQUEST_ERASE_SETTINGS, 0, 0);
    af_put32(header() + AF_RECOVERY_REQUEST_RESULT_ADDR_OFFSET, AF_RECOVERY_RESULT_ADDR + 4);
    status_code = 18;
    CHECK(run(&res) == REQUEST_RESULT_UNWRITTEN);
    CHECK(was_logged("PICOBOOT command failed: unknown status code 18"));
}

static void test_result_unwritten(void) {
    setup();
    request(REQUEST_ERASE_SETTINGS, 0, 0);
    program_fails = true;
    request_result_t res;
    CHECK(run(&res) == REQUEST_RESULT_UNWRITTEN);
    CHECK(!oricp_poll(&dev));
}

// The device on its own: commands it doesn't run, and addresses outside the
// request.
static uint32_t device_command(uint8_t cmd, uint32_t addr, uint32_t len) {
    uint8_t p[ORICP_PACKET_LEN] = {0};
    af_put32(p, 0x431fd10bu);
    af_put32(p + 4, 9);
    p[8] = cmd;
    p[9] = 8;
    af_put32(p + 12, len);
    af_put32(p + 16, addr);
    af_put32(p + 20, len);
    bus_write(NULL, 0xE0, p, sizeof(p));
    uint8_t status[16];
    bus_read(NULL, 0xE2, status, sizeof(status));
    return status[9] ? 0xFFFFFFFFu : af_get32(status + 4);
}

static void test_device(void) {
    setup();
    request(REQUEST_REINSTALL, 5000, MODEL);
    uint8_t id[16];
    bus_read(NULL, 0xF0, id, sizeof(id));
    CHECK(memcmp(id, "ORIC", 4) == 0 && id[4] == 0 && id[5] == 1 && id[7] == 2);
    CHECK(device_command(0x03, AF_RECOVERY_REQUEST_ADDR, 0) == 1);
    CHECK(device_command(0x0A, 0, 0) == 1);
    CHECK(device_command(0x84, FLASH_BASE, 64) == 4);
    CHECK(device_command(0x84, AF_RECOVERY_IMAGE_ADDR + AF_RECOVERY_IMAGE_MAX - 4, 5) == 4);
    CHECK(device_command(0x84, AF_RECOVERY_IMAGE_ADDR + AF_RECOVERY_IMAGE_MAX + 4, 4) == 4);
    // Only the header and the image: not the rest of the header's sector or
    // the result.
    CHECK(device_command(0x84, AF_RECOVERY_REQUEST_ADDR + 60, 8) == 4);
    CHECK(device_command(0x84, AF_RECOVERY_RESULT_ADDR, 4) == 4);
    CHECK(device_command(0x84, AF_RECOVERY_IMAGE_ADDR - 4, 8) == 4);
    CHECK(device_command(0x84, AF_RECOVERY_REQUEST_ADDR + 60, 4) == 0xFFFFFFFFu);
    bus_write(NULL, 0xE3, NULL, 0);
    CHECK(device_command(0x84, AF_RECOVERY_IMAGE_ADDR, 4096) == 0xFFFFFFFFu);
    bus_write(NULL, 0xE3, NULL, 0);
    CHECK(device_command(0x84, 0x20000000u, 4) == 4);
    CHECK(device_command(0x05, AF_RECOVERY_REQUEST_ADDR, 4) == 4);
    CHECK(device_command(0x05, AF_RECOVERY_RESULT_ADDR, 8) == 4);
    CHECK(device_command(0x84, AF_RECOVERY_REQUEST_ADDR, 0) == 0);

    // A READ abandoned for 1 s fails.
    CHECK(device_command(0x84, AF_RECOVERY_REQUEST_ADDR, 64) == 0xFFFFFFFFu);
    now += ORICP_ABANDON_MS;
    oricp_poll(&dev);
    uint8_t status[16];
    bus_read(NULL, 0xE2, status, sizeof(status));
    CHECK(status[9] == 0 && af_get32(status + 4) == 8);

    // A status read while the result is written doesn't end the request. The
    // events run without oricp_poll() here.
    uint8_t p[ORICP_PACKET_LEN] = {0};
    af_put32(p, 0x431fd10bu);
    af_put32(p + 4, 10);
    p[8] = 0x05;
    af_put32(p + 12, 4);
    af_put32(p + 16, AF_RECOVERY_RESULT_ADDR);
    af_put32(p + 20, 4);
    oricp_receive(&dev, 0xE0);
    for (size_t i = 0; i < sizeof(p); i++) {
        oricp_receive(&dev, p[i]);
    }
    oricp_finish(&dev);
    oricp_receive(&dev, 0xE1);
    for (int i = 0; i < 4; i++) {
        oricp_receive(&dev, i == 0 ? 1 : 0);
    }
    oricp_finish(&dev);
    oricp_receive(&dev, 0xE2);
    oricp_finish(&dev);
    CHECK(oricp_request(&dev) == 10);
    oricp_finish(&dev);
    CHECK(!oricp_poll(&dev));
    CHECK(dev.result_written);
    bus_read(NULL, 0xE2, status, sizeof(status));
    CHECK(status[9] == 0 && af_get32(status + 4) == 0);
    CHECK(oricp_poll(&dev));

    // Every RBCP command fails.
    uint8_t frame[3] = {0x01, 0x02, 0x00};
    bus_write(NULL, 0x00, frame, sizeof(frame));
    uint8_t hdr[8];
    bus_read(NULL, 0x00, hdr, sizeof(hdr));
    CHECK(hdr[0] == 1 && hdr[1] == 2 && af_get16(hdr + 2) == 1);
    CHECK(hdr[4] == 0x01 && hdr[5] == 0xFE);
}

static void test_otadata(void) {
    uint8_t e0[32], e1[32], entry[32];
    const uint8_t *entries[2] = {e0, e1};
    memset(e0, 0xFF, 32);
    memset(e1, 0xFF, 32);
    CHECK(request_selected_slot(entries) == -1);
    // Nothing selected: slot 0 in the first sector with sequence 1, as
    // ci/release-files.py writes it.
    CHECK(request_otadata_entry(entries, 0, entry) == 0);
    CHECK(af_get32(entry) == 1 && af_get32(entry + 24) == 2);
    CHECK(af_get32(entry + 28) == 0x4743989au);
    CHECK(entry[4] == 0xFF && entry[23] == 0xFF);
    memcpy(e0, entry, 32);
    CHECK(request_selected_slot(entries) == 0);
    CHECK(request_otadata_entry(entries, 1, entry) == 1);
    CHECK(af_get32(entry) == 2 && af_get32(entry + 28) == 0x55f63774u);
    memcpy(e1, entry, 32);
    CHECK(request_selected_slot(entries) == 1);
    CHECK(request_otadata_entry(entries, 0, entry) == 0);
    CHECK(af_get32(entry) == 3 && af_get32(entry + 28) == 0xed4a5011u);
    // From sequence 3, slot 0's next is 5, not 4, which would select slot 1.
    const uint8_t *three[2] = {entry, e1};
    uint8_t next[32];
    CHECK(request_otadata_entry(three, 0, next) == 1);
    CHECK(af_get32(next) == 5);
    CHECK(request_otadata_entry(three, 1, next) == 1);
    CHECK(af_get32(next) == 4);
    memcpy(e0, entry, 32);
    CHECK(request_selected_slot(entries) == 0);
    // A slot rolled back from, INVALID or ABORTED, isn't selected. e0 has
    // sequence 3 and e1 sequence 2.
    for (uint32_t state = 3; state <= 4; state++) {
        memcpy(e0, entry, 32);
        af_put32(e0 + 24, state);
        CHECK(request_selected_slot(entries) == 1);
        CHECK(request_otadata_entry(entries, 0, next) == 0);
        CHECK(af_get32(next) == 3);
    }
    memcpy(e0, entry, 32);
    // A sequence number whose CRC doesn't match isn't valid.
    e0[28] ^= 1;
    CHECK(request_selected_slot(entries) == 1);
    memset(e1, 0xFF, 32);
    CHECK(request_selected_slot(entries) == -1);
}

int main(void) {
    onerom = malloc(FLASH_SIZE);
    slot = malloc(SLOT + 1);
    RUN(test_reinstall);
    RUN(test_erase_settings);
    RUN(test_no_model);
    RUN(test_other_model);
    RUN(test_wrong_sha256);
    RUN(test_short_image);
    RUN(test_too_large);
    RUN(test_flash_failures);
    RUN(test_not_a_request);
    RUN(test_header_invalid);
    RUN(test_deadline);
    RUN(test_action_started);
    RUN(test_install_slot);
    RUN(test_onerom_quiet);
    RUN(test_not_found);
    RUN(test_status_name);
    RUN(test_retries);
    RUN(test_header_unread);
    RUN(test_result_unwritten);
    RUN(test_device);
    RUN(test_otadata);
    free(onerom);
    free(slot);
    printf("%d checks, %d failed\n", checks, failures);
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
