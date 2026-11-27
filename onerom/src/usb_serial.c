// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The serial firmware's USB descriptors: one CDC serial port with Raspberry
// Pi's ID for pico-sdk's CDC UART (github.com/raspberrypi/usb-pid), which the
// product string identifies. The Pico's serial adapter firmware (pico/) has its
// own product string.

#include "airfrog_recovery.h"
#include "pico/unique_id.h"
#include "tusb.h"

#define MAX_POWER_MA 100

#ifndef USB_PRODUCT
#define USB_PRODUCT AF_RECOVERY_USB_PRODUCT
#endif

#if PICO_RP2040
#define USB_PID 0x000A
#else
#define USB_PID 0x0009
#endif

enum { ITF_CDC, ITF_CDC_DATA, ITF_COUNT };
enum { STR_LANG, STR_MANUF, STR_PRODUCT, STR_SERIAL, STR_CDC, STR_COUNT };

#define CONFIG_LEN (TUD_CONFIG_DESC_LEN + TUD_CDC_DESC_LEN)

static const tusb_desc_device_t device = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = TUSB_CLASS_MISC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = 0x2E8A,
    .idProduct = USB_PID,
    .bcdDevice = 0x0100,
    .iManufacturer = STR_MANUF,
    .iProduct = STR_PRODUCT,
    .iSerialNumber = STR_SERIAL,
    .bNumConfigurations = 1,
};

static const uint8_t config[CONFIG_LEN] = {
    TUD_CONFIG_DESCRIPTOR(1, ITF_COUNT, 0, CONFIG_LEN, 0, MAX_POWER_MA),
    TUD_CDC_DESCRIPTOR(ITF_CDC, STR_CDC, 0x81, 8, 0x02, 0x82, 64),
};

static char serial[PICO_UNIQUE_BOARD_ID_SIZE_BYTES * 2 + 1];

static const char *const strings[STR_COUNT] = {
    [STR_MANUF] = AF_RECOVERY_USB_MANUFACTURER,
    [STR_PRODUCT] = USB_PRODUCT,
    [STR_SERIAL] = serial,
    [STR_CDC] = USB_PRODUCT,
};

const uint8_t *tud_descriptor_device_cb(void) {
    return (const uint8_t *)&device;
}

const uint8_t *tud_descriptor_configuration_cb(uint8_t index) {
    (void)index;
    return config;
}

const uint16_t *tud_descriptor_string_cb(uint8_t index, uint16_t langid) {
    (void)langid;
    static uint16_t desc[32];
    if (!serial[0]) {
        pico_get_unique_board_id_string(serial, sizeof(serial));
    }
    size_t len;
    if (index == STR_LANG) {
        desc[1] = 0x0409;
        len = 1;
    } else if (index < STR_COUNT) {
        const char *s = strings[index];
        for (len = 0; len < 31 && s[len]; len++) {
            desc[1 + len] = (uint8_t)s[len];
        }
    } else {
        return NULL;
    }
    desc[0] = (uint16_t)(TUSB_DESC_STRING << 8 | (2 * len + 2));
    return desc;
}
