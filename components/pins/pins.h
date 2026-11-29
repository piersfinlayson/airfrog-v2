// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Airfrog's GPIOs, named by the connector pin or the LED they reach. J1-4 and
// J1-6 are pulled low by N-MOSFETs whose gates the _DRV GPIOs drive. J2-2 and
// J2-3 are wired to J1-3 and J1-5. The status LED and RGB LED are on v0.2.1 and not
// v0.2.0. The status LED is on while its GPIO is low. The RGB LED's data is
// sent with the WS2812B protocol. The module pin of each GPIO is from
// airfrog-pcb's scripts/airfrog.py and its GPIO from the module datasheet's
// pin table. The table is the build's model's, from AF_MODEL_<constant>
// (model.cmake).

#ifndef PINS_H
#define PINS_H

#if defined(AF_MODEL_MINI)

// ESP32-C3-MINI-1
#define PIN_J1_4_DRV 7     // module pin 21
#define PIN_J1_6_DRV 4     // module pin 18
#define PIN_J1_5 6         // module pin 20
#define PIN_J1_3 5         // module pin 19
#define PIN_J1_10 0        // module pin 12
#define PIN_J1_8 1         // module pin 13
#define PIN_RECOVERY 10    // module pin 16
#define PIN_J2_6 9         // module pin 23
#define PIN_J2_7 20        // module pin 30
#define PIN_J2_8 21        // module pin 31
#define PIN_STATUS_LED 2   // module pin 5
#define PIN_RGB 8          // module pin 22

#elif defined(AF_MODEL_PRO)

// ESP32-S3-MINI-1-N4R2
#define PIN_J1_4_DRV 21    // module pin 25
#define PIN_J1_6_DRV 16    // module pin 20
#define PIN_J1_5 15        // module pin 19
#define PIN_J1_3 17        // module pin 21
#define PIN_J1_10 13       // module pin 17
#define PIN_J1_8 14        // module pin 18
#define PIN_RECOVERY 12    // module pin 16
#define PIN_J2_6 0         // module pin 4
#define PIN_J2_7 44        // module pin 40
#define PIN_J2_8 43        // module pin 39
#define PIN_STATUS_LED 11  // module pin 15
#define PIN_RGB 48         // module pin 30

#else
#error "pins.h doesn't have this model's pins"
#endif

#endif
