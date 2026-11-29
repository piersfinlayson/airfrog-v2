// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Airfrog's GPIOs, with a column for each model. The module pins in each
// row's comment are from airfrog-pcb's scripts/airfrog.py, Mini's then Pro's,
// and each GPIO is from the module datasheet's pin table. J1-7, J1-9, the
// status LED and the RGB LED are on v0.2.1 and not v0.2.0.
//
// A build with a model, AF_MODEL_<constant> (model.cmake), has PIN_<name>,
// each row's GPIO for that model.

#ifndef PINS_H
#define PINS_H

// The GPIOs wired to a connector pin, one row per line: name, Mini GPIO, Pro
// GPIO, drive. J2-2 and J2-3 are wired to J1-3 and J1-5.
// - DIRECT: the line can be released, driven low or high, and read.
// - PULL_LOW: the GPIO drives an N-MOSFET's gate, and a high gate pulls the
//   line low. The line can only be pulled low or released, and can't be read.
#define AF_LINES(X)                                        \
    X(J1_3, 5, 17, DIRECT)     /* module pins 19, 21 */    \
    X(J1_4, 7, 21, PULL_LOW)   /* module pins 21, 25 */    \
    X(J1_5, 6, 15, DIRECT)     /* module pins 20, 19 */    \
    X(J1_6, 4, 16, PULL_LOW)   /* module pins 18, 20 */    \
    X(J1_7, 3, 47, DIRECT)     /* module pins 6, 27 */     \
    X(J1_8, 1, 14, DIRECT)     /* module pins 13, 18 */    \
    X(J1_9, 18, 18, DIRECT)    /* module pins 26, 22 */    \
    X(J1_10, 0, 13, DIRECT)    /* module pins 12, 17 */    \
    X(J2_6, 9, 0, DIRECT)      /* module pins 23, 4 */     \
    X(J2_7, 20, 44, DIRECT)    /* module pins 30, 40 */    \
    X(J2_8, 21, 43, DIRECT)    /* module pins 31, 39 */

// The GPIOs wired to Airfrog's own parts: name, Mini GPIO, Pro GPIO. The
// status LED is on while its GPIO is low. The RGB LED's data is sent with the
// WS2812B protocol.
#define AF_ONBOARD_GPIOS(X)                                \
    X(RECOVERY_BUTTON, 10, 12) /* module pins 16, 16 */    \
    X(STATUS_LED, 2, 11)       /* module pins 5, 15 */     \
    X(RGB, 8, 48)              /* module pins 22, 30 */

#define AF_PULL_LOW_DIRECT 0
#define AF_PULL_LOW_PULL_LOW 1
// 1 for a PULL_LOW line, 0 for a DIRECT one.
#define AF_IS_PULL_LOW(drive) AF_PULL_LOW_##drive

#if defined(AF_MODEL_MINI)
#define AF_GPIO(mini, pro) (mini)
#elif defined(AF_MODEL_PRO)
#define AF_GPIO(mini, pro) (pro)
#endif

#ifdef AF_GPIO
#define AF_PIN_LINE(name, mini, pro, drive) PIN_##name = AF_GPIO(mini, pro),
#define AF_PIN_ONBOARD(name, mini, pro) PIN_##name = AF_GPIO(mini, pro),
enum { AF_LINES(AF_PIN_LINE) AF_ONBOARD_GPIOS(AF_PIN_ONBOARD) };
#undef AF_PIN_LINE
#undef AF_PIN_ONBOARD
#endif

#endif
