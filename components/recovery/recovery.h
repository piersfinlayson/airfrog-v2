// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Airfrog recovery without ESP-IDF: the bootloader hook's logic, the pattern
// and the button (docs/recovery-protocol.md).

#ifndef RECOVERY_H
#define RECOVERY_H

#include <stdbool.h>
#include <stdint.h>

#include "airfrog_awp.h"

// The boot_settings partition's first 8 bytes: RECOVERY_SECTOR_MAGIC then the
// Airfrog recovery setting, 0 off and any other value on, both 32-bit
// little-endian.
#define RECOVERY_SECTOR_MAGIC 0x43524641u
#define RECOVERY_SECTOR_LEN 8u

// The reason word in RTC memory: RECOVERY_REASON_MAGIC in the top 24 bits and
// a recovery_reason_t in the low 8.
#define RECOVERY_REASON_MAGIC 0x41465200u
#define RECOVERY_REASON_MASK 0xFFFFFF00u

typedef enum recovery_reason {
    RECOVERY_REASON_NONE = 0,
    // The hook acknowledged the pattern and booted the factory partition.
    RECOVERY_REASON_PATTERN = 1,
    // The button was released within RECOVERY_HOLD_MS. The main app doesn't
    // start extensions' WASM modules.
    RECOVERY_REASON_BUTTON = 2,
} recovery_reason_t;

// The reason a word records, or RECOVERY_REASON_NONE without the magic.
recovery_reason_t recovery_reason(uint32_t word);
uint32_t recovery_reason_word(recovery_reason_t reason);

// In an app: reads the reason word from RTC memory and clears it.
recovery_reason_t recovery_take_reason(void);

// Whether a boot_settings sector's first RECOVERY_SECTOR_LEN bytes enable
// recovery. An erased or unrecognised sector doesn't.
bool recovery_enabled(const uint8_t *sector);

// The pattern on J1-10 and J1-8: its phases in order, each lasting
// RECOVERY_PHASE_US. The target reads J1-10 RECOVERY_ACK_READ_US into each B
// phase. The hook samples the lines every RECOVERY_SAMPLE_US.
#define RECOVERY_SEQUENCE "ABCBACAB"
#define RECOVERY_PHASE_US 1000u
#define RECOVERY_ACK_READ_US 500u

#define RECOVERY_SAMPLE_US 100u
// How long the hook watches for the pattern.
#define RECOVERY_WATCH_SAMPLES 100u
// A phase lasts 0.8 to 1.2 ms.
#define RECOVERY_PHASE_MIN 8u
#define RECOVERY_PHASE_MAX 12u
#define RECOVERY_PHASES 8u
// How long after a match the hook waits for a B phase to start. The next B
// phase starts at most four phases after a match.
#define RECOVERY_WAIT_B_SAMPLES 50u
// How long the hook holds J1-10 low at most.
#define RECOVERY_ACK_SAMPLES 20u

typedef enum recovery_step {
    // Sample again RECOVERY_SAMPLE_US after the last sample.
    RECOVERY_STEP_SAMPLE,
    // Pull J1-10 low, then sample again.
    RECOVERY_STEP_HOLD,
    // Release J1-10 and boot the factory partition.
    RECOVERY_STEP_ACKNOWLEDGED,
    // There is no pattern. Boot as normal.
    RECOVERY_STEP_NONE,
} recovery_step_t;

typedef struct recovery_pattern {
    uint8_t state;
    // The class of the current run of samples, and its length.
    uint8_t cur;
    uint8_t run;
    // A class seen on the last sample only, which may be a transition.
    uint8_t pend;
    uint8_t pend_n;
    // The first run started before the watch, so its length isn't known.
    bool first;
    uint8_t prev;
    uint8_t phases[RECOVERY_PHASES];
    uint8_t count;
    uint16_t samples;
    // Whether the target released J1-8 while J1-10 was held.
    bool released;
} recovery_pattern_t;

void recovery_pattern_init(recovery_pattern_t *p);

// Records the next sample. High is true for a line at 3.3 V. While J1-10 is
// held low its sample is ignored.
recovery_step_t recovery_pattern_sample(recovery_pattern_t *p, bool j1_10,
                                        bool j1_8);

// The button. Polled while pressed.

#define RECOVERY_HOLD_MS 10000u

// The status LED's blinks: on and off for each half period, starting off.
#define RECOVERY_SLOW_BLINK_MS 500u
#define RECOVERY_FAST_BLINK_MS 100u
// The fast blink at RECOVERY_HOLD_MS lasts at least this long from the start
// of the settings erase.
#define RECOVERY_ERASE_BLINK_MS 2000u

typedef enum recovery_button {
    RECOVERY_BUTTON_WAIT,
    RECOVERY_BUTTON_RELEASED,
    RECOVERY_BUTTON_HELD,
} recovery_button_t;

recovery_button_t recovery_button(bool pressed, uint32_t held_ms);

// The recovery button while the main app runs. A press is the button held for
// RECOVERY_AP_HOLD_MS. It counts only after the button has been seen released
// since the app started, and once for each hold.
#define RECOVERY_AP_HOLD_MS (AF_BUTTON_HOLD_S * 1000u)

typedef struct recovery_press {
    bool released;
    bool counted;
    uint32_t held_ms;
} recovery_press_t;

// Adds a reading of the button, ms after the last. Returns true when it
// completes a press.
bool recovery_press(recovery_press_t *p, bool pressed, uint32_t ms);

// The hook, through the bootloader's I/O.

typedef enum recovery_line {
    RECOVERY_J1_10,
    RECOVERY_J1_8,
} recovery_line_t;

typedef enum recovery_boot {
    // Boot as the bootloader would without the hook.
    RECOVERY_BOOT_NORMAL,
    RECOVERY_BOOT_FACTORY,
} recovery_boot_t;

typedef struct recovery_io {
    void *ctx;
    // Reads the boot_settings partition's first RECOVERY_SECTOR_LEN bytes.
    // False when there is no boot_settings partition.
    bool (*read_sector)(void *ctx, uint8_t *buf);
    bool (*line)(void *ctx, recovery_line_t line);
    void (*hold_j1_10)(void *ctx, bool hold);
    bool (*button)(void *ctx);
    // Waits until RECOVERY_SAMPLE_US after its last return, or after the
    // first call since start_samples().
    void (*start_samples)(void *ctx);
    void (*wait_sample)(void *ctx);
    void (*sleep_ms)(void *ctx, uint32_t ms);
    // Milliseconds since an arbitrary start. It may wrap.
    uint32_t (*now_ms)(void *ctx);
    void (*feed_watchdog)(void *ctx);
    // Erases the next block of the nvs, extensions and ext_values
    // partitions. Returns false, erasing nothing, once they're all erased.
    bool (*erase_block)(void *ctx);
    void (*status_led)(void *ctx, bool on);
    void (*record)(void *ctx, recovery_reason_t reason);
} recovery_io_t;

// Polling interval of the button.
#define RECOVERY_BUTTON_POLL_MS 10u

recovery_boot_t recovery_hook(const recovery_io_t *io);

#endif
