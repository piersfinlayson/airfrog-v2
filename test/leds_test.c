// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Host tests of components/leds/status_led.c: the status LED's priority and
// each pattern's timeline.

#include <string.h>

#include "airfrog_awp.h"
#include "check.h"
#include "status_led.h"

int failures;
int checks;
const char *current;

// The running state: joined, without the access point.
static const af_status_inputs_t running = {.joined = true};

static void test_priority(void) {
    af_status_inputs_t in = running;
    CHECK(af_status_led_choose(&in, false) == AF_STATUS_PATTERN_ON);
    in.joined = false;
    CHECK(af_status_led_choose(&in, false) == AF_STATUS_PATTERN_JOINING);
    // The access point over joining WiFi and running.
    in.ap_up = true;
    CHECK(af_status_led_choose(&in, false) == AF_STATUS_PATTERN_AP);
    in.joined = true;
    CHECK(af_status_led_choose(&in, false) == AF_STATUS_PATTERN_AP);
    // The disabled setting over Airfrog's state.
    in.disabled = true;
    CHECK(af_status_led_choose(&in, false) == AF_STATUS_PATTERN_OFF);
    in.ap_up = false;
    CHECK(af_status_led_choose(&in, false) == AF_STATUS_PATTERN_OFF);
    in.joined = false;
    CHECK(af_status_led_choose(&in, false) == AF_STATUS_PATTERN_OFF);
    // The override over the disabled setting and Airfrog's state.
    in.override = AF_STATUS_LED_MODE_ON;
    CHECK(af_status_led_choose(&in, false) == AF_STATUS_PATTERN_ON);
    in.disabled = false;
    in.ap_up = true;
    CHECK(af_status_led_choose(&in, false) == AF_STATUS_PATTERN_ON);
    in.override = AF_STATUS_LED_MODE_OFF;
    CHECK(af_status_led_choose(&in, false) == AF_STATUS_PATTERN_OFF);
    in.ap_up = false;
    in.joined = true;
    CHECK(af_status_led_choose(&in, false) == AF_STATUS_PATTERN_OFF);
    // The button's access point and locate over the override.
    in.button_ap = true;
    in.ap_up = true;
    CHECK(af_status_led_choose(&in, false) == AF_STATUS_PATTERN_BUTTON_AP);
    in.override = AF_STATUS_LED_MODE_ON;
    CHECK(af_status_led_choose(&in, false) == AF_STATUS_PATTERN_BUTTON_AP);
    in.disabled = true;
    CHECK(af_status_led_choose(&in, false) == AF_STATUS_PATTERN_BUTTON_AP);
    // Locate over the button's access point.
    CHECK(af_status_led_choose(&in, true) == AF_STATUS_PATTERN_LOCATE);
    in.button_ap = false;
    in.override = AF_STATUS_LED_MODE_OFF;
    CHECK(af_status_led_choose(&in, true) == AF_STATUS_PATTERN_LOCATE);
    in = running;
    CHECK(af_status_led_choose(&in, true) == AF_STATUS_PATTERN_LOCATE);
    // A firmware update over everything else.
    in.updating = true;
    CHECK(af_status_led_choose(&in, false) == AF_STATUS_PATTERN_UPDATE);
    CHECK(af_status_led_choose(&in, true) == AF_STATUS_PATTERN_UPDATE);
    in.disabled = true;
    in.override = AF_STATUS_LED_MODE_OFF;
    CHECK(af_status_led_choose(&in, false) == AF_STATUS_PATTERN_UPDATE);
    in.override = AF_STATUS_LED_MODE_ON;
    CHECK(af_status_led_choose(&in, false) == AF_STATUS_PATTERN_UPDATE);
    in.button_ap = true;
    in.ap_up = true;
    CHECK(af_status_led_choose(&in, true) == AF_STATUS_PATTERN_UPDATE);
}

// Whether a pattern of count flashes every 2 s is lit at t.
static bool flashes(int count, int t) {
    t %= 2000;
    return t < 300 * count && t % 300 < 150;
}

// Every millisecond of two periods.
static void test_timelines(void) {
    int wrong[7] = {0};
    for (int t = 0; t < 4000; t++) {
        wrong[0] += af_status_led_lit(AF_STATUS_PATTERN_OFF, t);
        wrong[1] += !af_status_led_lit(AF_STATUS_PATTERN_ON, t);
        wrong[2] += af_status_led_lit(AF_STATUS_PATTERN_JOINING, t) !=
                    (t % 2000 < 1900);
        wrong[3] += af_status_led_lit(AF_STATUS_PATTERN_AP, t) != flashes(1, t);
        wrong[4] += af_status_led_lit(AF_STATUS_PATTERN_BUTTON_AP, t) !=
                    flashes(2, t);
        wrong[5] += af_status_led_lit(AF_STATUS_PATTERN_LOCATE, t) !=
                    flashes(3, t);
        wrong[6] += af_status_led_lit(AF_STATUS_PATTERN_UPDATE, t) !=
                    (t % 200 >= 100);
    }
    for (int i = 0; i < 7; i++) {
        CHECK(wrong[i] == 0);
    }
    // The edges.
    CHECK(af_status_led_lit(AF_STATUS_PATTERN_JOINING, 1899) &&
          !af_status_led_lit(AF_STATUS_PATTERN_JOINING, 1900) &&
          !af_status_led_lit(AF_STATUS_PATTERN_JOINING, 1999) &&
          af_status_led_lit(AF_STATUS_PATTERN_JOINING, 2000));
    CHECK(af_status_led_lit(AF_STATUS_PATTERN_AP, 149) &&
          !af_status_led_lit(AF_STATUS_PATTERN_AP, 150) &&
          !af_status_led_lit(AF_STATUS_PATTERN_AP, 300) &&
          af_status_led_lit(AF_STATUS_PATTERN_AP, 2000));
    CHECK(!af_status_led_lit(AF_STATUS_PATTERN_BUTTON_AP, 299) &&
          af_status_led_lit(AF_STATUS_PATTERN_BUTTON_AP, 300) &&
          af_status_led_lit(AF_STATUS_PATTERN_BUTTON_AP, 449) &&
          !af_status_led_lit(AF_STATUS_PATTERN_BUTTON_AP, 450) &&
          !af_status_led_lit(AF_STATUS_PATTERN_BUTTON_AP, 600));
    CHECK(af_status_led_lit(AF_STATUS_PATTERN_LOCATE, 600) &&
          af_status_led_lit(AF_STATUS_PATTERN_LOCATE, 749) &&
          !af_status_led_lit(AF_STATUS_PATTERN_LOCATE, 750) &&
          !af_status_led_lit(AF_STATUS_PATTERN_LOCATE, 900) &&
          af_status_led_lit(AF_STATUS_PATTERN_LOCATE, 2000));
    CHECK(!af_status_led_lit(AF_STATUS_PATTERN_UPDATE, 99) &&
          af_status_led_lit(AF_STATUS_PATTERN_UPDATE, 100) &&
          af_status_led_lit(AF_STATUS_PATTERN_UPDATE, 199) &&
          !af_status_led_lit(AF_STATUS_PATTERN_UPDATE, 200));
}

// Each pattern's timing starts when the LED starts displaying it.
static void test_pattern_start(void) {
    af_status_led_t led;
    af_status_led_init(&led, 1000);
    CHECK(led.pattern == AF_STATUS_PATTERN_OFF);
    af_status_inputs_t in = {0};
    // Joining WiFi from 1000.
    CHECK(af_status_led_update(&led, &in, 1000) &&
          led.pattern == AF_STATUS_PATTERN_JOINING);
    CHECK(!af_status_led_update(&led, &in, 2900));
    CHECK(af_status_led_update(&led, &in, 3000));
    // The access point from 3234 flashes at once and from then on.
    in.ap_up = true;
    CHECK(af_status_led_update(&led, &in, 3234) &&
          led.pattern == AF_STATUS_PATTERN_AP && led.since_ms == 3234);
    CHECK(af_status_led_update(&led, &in, 3383));
    CHECK(!af_status_led_update(&led, &in, 3384));
    CHECK(!af_status_led_update(&led, &in, 5233));
    CHECK(af_status_led_update(&led, &in, 5234) && led.since_ms == 3234);
    // Unchanged inputs don't start it again.
    CHECK(!af_status_led_update(&led, &in, 5400) && led.since_ms == 3234);
    // The override, on then off.
    in.override = AF_STATUS_LED_MODE_ON;
    CHECK(af_status_led_update(&led, &in, 5500) &&
          led.pattern == AF_STATUS_PATTERN_ON);
    in.override = AF_STATUS_LED_MODE_OFF;
    CHECK(!af_status_led_update(&led, &in, 5510) &&
          led.pattern == AF_STATUS_PATTERN_OFF);
    // The button's access point from 6000.
    in.button_ap = true;
    CHECK(af_status_led_update(&led, &in, 6000) && led.since_ms == 6000);
    CHECK(!af_status_led_update(&led, &in, 6150));
    CHECK(af_status_led_update(&led, &in, 6300));
    CHECK(!af_status_led_update(&led, &in, 6450));
    // Running once the button's time ends and the override is cleared.
    in = running;
    CHECK(af_status_led_update(&led, &in, 7000) &&
          led.pattern == AF_STATUS_PATTERN_ON);
    // A disabled status LED is off.
    in.disabled = true;
    CHECK(!af_status_led_update(&led, &in, 7010));
    in.override = AF_STATUS_LED_MODE_ON;
    CHECK(af_status_led_update(&led, &in, 7020));
}

static void test_locate(void) {
    af_status_led_t led;
    af_status_led_init(&led, 0);
    af_status_inputs_t in = running;
    CHECK(af_status_led_update(&led, &in, 0));
    af_status_led_locate(&led, 100);
    CHECK(af_status_led_update(&led, &in, 100) &&
          led.pattern == AF_STATUS_PATTERN_LOCATE && led.since_ms == 100);
    CHECK(!af_status_led_update(&led, &in, 250));
    CHECK(af_status_led_update(&led, &in, 400));
    CHECK(af_status_led_update(&led, &in, 700));
    CHECK(!af_status_led_update(&led, &in, 1000));
    // For 10 s, then back to running.
    CHECK(!af_status_led_update(&led, &in, 100 + AF_LOCATE_MS - 1) &&
          led.pattern == AF_STATUS_PATTERN_LOCATE);
    CHECK(af_status_led_update(&led, &in, 100 + AF_LOCATE_MS) &&
          led.pattern == AF_STATUS_PATTERN_ON);

    // LOCATE during the pattern starts it again, from its first flash.
    af_status_led_locate(&led, 20000);
    CHECK(af_status_led_update(&led, &in, 26000));
    af_status_led_locate(&led, 26200);
    CHECK(af_status_led_update(&led, &in, 26200) && led.since_ms == 26200);
    CHECK(!af_status_led_update(&led, &in, 26350));
    CHECK(!af_status_led_update(&led, &in, 26200 + AF_LOCATE_MS - 1) &&
          led.pattern == AF_STATUS_PATTERN_LOCATE);
    CHECK(af_status_led_update(&led, &in, 26200 + AF_LOCATE_MS) &&
          led.pattern == AF_STATUS_PATTERN_ON);

    // Over the override and the button's access point. The pattern under it
    // starts once locate ends.
    in.override = AF_STATUS_LED_MODE_OFF;
    in.button_ap = true;
    in.ap_up = true;
    af_status_led_locate(&led, 40000);
    CHECK(af_status_led_update(&led, &in, 40000) &&
          led.pattern == AF_STATUS_PATTERN_LOCATE);
    CHECK(af_status_led_update(&led, &in, 40000 + AF_LOCATE_MS) &&
          led.pattern == AF_STATUS_PATTERN_BUTTON_AP &&
          led.since_ms == 40000 + AF_LOCATE_MS);
    in.button_ap = false;
    CHECK(!af_status_led_update(&led, &in, 50100) &&
          led.pattern == AF_STATUS_PATTERN_OFF);
}

static void test_update(void) {
    af_status_led_t led;
    af_status_led_init(&led, 0);
    af_status_inputs_t in = running;
    CHECK(af_status_led_update(&led, &in, 0));
    // The fast blink starts with the LED off.
    in.updating = true;
    CHECK(!af_status_led_update(&led, &in, 1030) &&
          led.pattern == AF_STATUS_PATTERN_UPDATE && led.since_ms == 1030);
    CHECK(!af_status_led_update(&led, &in, 1129));
    CHECK(af_status_led_update(&led, &in, 1130));
    CHECK(!af_status_led_update(&led, &in, 1230) && led.since_ms == 1030);
    // Running once the update is abandoned or fails.
    in.updating = false;
    CHECK(af_status_led_update(&led, &in, 1240) &&
          led.pattern == AF_STATUS_PATTERN_ON);
    // Back to an override, and to the disabled setting.
    in.override = AF_STATUS_LED_MODE_OFF;
    in.updating = true;
    af_status_led_update(&led, &in, 2000);
    in.updating = false;
    CHECK(!af_status_led_update(&led, &in, 2100) &&
          led.pattern == AF_STATUS_PATTERN_OFF);
    in.override = AF_STATUS_LED_MODE_AUTO;
    in.disabled = true;
    in.updating = true;
    af_status_led_update(&led, &in, 3000);
    in.updating = false;
    CHECK(!af_status_led_update(&led, &in, 3100) &&
          led.pattern == AF_STATUS_PATTERN_OFF);
    // A LOCATE during an update is displayed for the rest of its time once
    // the update ends.
    in = running;
    in.updating = true;
    af_status_led_update(&led, &in, 10000);
    af_status_led_locate(&led, 11000);
    af_status_led_update(&led, &in, 11000);
    CHECK(led.pattern == AF_STATUS_PATTERN_UPDATE);
    in.updating = false;
    CHECK(af_status_led_update(&led, &in, 15000) &&
          led.pattern == AF_STATUS_PATTERN_LOCATE && led.since_ms == 15000);
    CHECK(af_status_led_update(&led, &in, 11000 + AF_LOCATE_MS) &&
          led.pattern == AF_STATUS_PATTERN_ON);
}

int main(void) {
    RUN(test_priority);
    RUN(test_timelines);
    RUN(test_pattern_start);
    RUN(test_locate);
    RUN(test_update);
    printf("leds: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
