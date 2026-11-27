# Airfrog Recovery Through One ROM

Airfrog connects to another board, the target. A One ROM target uses this
protocol to have Airfrog reinstall its firmware or erase its settings. One
ROM's recovery firmware implements One ROM's side. The `onerom airfrog
recovery` commands write it and the request to One ROM's flash.

1. One ROM sends a pattern on J1-10 and J1-8 as Airfrog starts.
2. Airfrog acknowledges the pattern and starts its factory app.
3. One ROM provides an I2C device on J1-10 and J1-8.
4. Airfrog reads the request header from the device, and the image if there is
   one. It performs the request, writes the result to the device and restarts.

Version 2 or later of Airfrog's bootloader is required. Version 1 doesn't read
J1-10 and J1-8.

## Pins

- One ROM powers Airfrog through J1-2, 5 V. J1-1, J1-7 and J1-9 are ground.
  Powering One ROM on starts both.
- Airfrog pulls J1-10 and J1-8 up through 4.7 kΩ.
- One ROM only pulls a pin low or releases it.
- Both pins are 3.3 V and aren't 5 V tolerant.
- When the Airfrog recovery setting is on, Airfrog's bootloader reads both
  pins once each time Airfrog starts. It drives J1-10 low only to acknowledge
  the pattern, for at most 2 ms.
- The setting is off by default. It is turned on during commissioning, or with
  the RECOVERY flag of SET_SETTINGS over serial or the access point at first
  setup or started with the recovery button (see
  [websocket-protocol.md](websocket-protocol.md)). When it is off, Airfrog
  ignores the pins when it starts.

## The pattern

Each phase lasts 1 ms.

| Phase | J1-10 | J1-8 |
|---|---|---|
| A | Low | Released |
| B | Released | Low |
| C | Low | Low |

The pattern is the sequence A B C B A C A B, repeated until Airfrog
acknowledges it. One ROM's recovery firmware starts the pattern at reset. On a
Mini fitted to a Fire 24 F, Airfrog's bootloader reads the pins 51 ms after
power-up, when the pattern has been running for 36 to 40 ms.
The Pro hasn't been measured.

If either pin is low, Airfrog samples both pins every 100 µs for up to 10 ms.
Airfrog detects the pattern after 8 consecutive phases that match the
sequence, starting at any phase. It detects phases of 0.8 to 1.08 ms at every
start.

### Acknowledgement

1. In the first B phase after detecting the pattern, Airfrog pulls J1-10 low
   within 100 µs of the start of the phase.
2. One ROM reads J1-10 0.5 ms into each B phase. If it is low, Airfrog has
   acknowledged the pattern. One ROM then releases J1-8 and stops the pattern.
3. Airfrog releases J1-10 when J1-8 is high, or after 2 ms.

Airfrog then starts its factory app. One ROM waits for J1-10 and J1-8 to be
high, then provides its I2C device.

The factory app looks for the I2C device for at least 5 s. If there is none,
Airfrog restarts and its bootloader reads the pins again. A One ROM that missed
the acknowledgement is still sending the pattern, so Airfrog detects it again.

## The I2C device

The device implements the parts of One ROM's I2C Control Protocol (ORICP)
listed below. ORICP is specified in `plugins/system/usb/I2C-PROTOCOL.md` in the
One ROM repository.

- The device's address is 0x4F.
- The device is in Normal mode.
- SDA is either J1-10 or J1-8, and SCL is the other. Airfrog reads the identity
  block with SDA on each pin in turn and uses the arrangement that responds.
- Airfrog is the only I2C master, at 400 kHz.

| Pointer | Access | Use |
|---|---|---|
| 0xE0 | Write | PICOBOOT command packet |
| 0xE1 | Read, write | IN data (read) and OUT data (write) |
| 0xE2 | Read | Command status |
| 0xE3 | Write | Reset, after a failed transaction |
| 0xF0 | Read | Identity block |

Identity block:

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 4 | magic | ASCII `ORIC` |
| 4 | 1 | major | 0 |
| 5 | 1 | minor | 1 |
| 6 | 1 | patch | ORICP patch version |
| 7 | 1 | flags | Bit 0: clear for Normal mode. Bit 1: set when the picoboot(x) device is present |
| 8 | 8 | | As defined by ORICP |

Airfrog checks the magic, major and minor fields.

Airfrog only sends the PICOBOOT commands READ (0x84) and WRITE (0x05), which
are defined in RP2350 datasheet section 5.6.4. All addresses are in One ROM's
PICOBOOT address space.

If a transaction fails, or its status isn't OK, Airfrog writes to 0xE3 and
retries the transaction, up to 3 times. If it still fails, Airfrog writes
result 6 to 0x10010040 if possible and restarts. A request that hasn't finished
120 s after Airfrog finds the device also ends with result 6.

## The request header

Airfrog reads the 64-byte header at 0x10010000 with a single READ. Multi-byte
fields are little-endian. The request contains 0xFF in the Result byte, the
erased state of flash, so that One ROM can record the result by programming its
flash.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 4 | Magic | ASCII `AFRQ` |
| 4 | 1 | Version | 1 |
| 5 | 1 | Action | 1 reinstall Airfrog's firmware, 2 erase Airfrog's settings |
| 6 | 1 | Result | One ROM's record of the result. Airfrog doesn't read it |
| 7 | 1 | | Zero |
| 8 | 4 | Image size | In bytes. Zero when erasing the settings |
| 12 | 32 | Image SHA-256 | SHA-256 of the image. Zero when erasing the settings |
| 44 | 4 | Result address | 0x10010040, the address of the 4-byte result |
| 48 | 16 | | Zero |

Erasing the settings erases Airfrog's password, WiFi settings, other settings
and extensions. Airfrog then starts as at first setup, with the access point's
default name and password, and with the recovery setting off.

## The image

- The image is Airfrog firmware for this Airfrog's model. It contains the model
  number, which is defined in airfrog-site's `schema.toml`.
- It starts at 0x10011000 and is at most 1.5 MB.
- Airfrog writes it to the firmware slot that isn't selected, or to the
  selected slot when its firmware isn't valid.
- Airfrog reads the first 4 KB and checks the model number before it erases
  that slot. It reads the rest in order with 4 KB READs. The last READ may be
  shorter.
- Airfrog checks the image's SHA-256 against the header, then runs ESP-IDF's
  image verification. It installs the image only if every check passes.
- Airfrog doesn't check a signature or the version, so unsigned and older
  firmware installs as it does over serial.
- Airfrog selects the new firmware as valid. It doesn't return to the previous
  firmware if the new one fails to start.

## The result

Airfrog writes the 4-byte little-endian result to the result address with
WRITE, then restarts. Its bootloader reads J1-10 and J1-8 again, as it does each
time Airfrog starts.

One ROM's recovery firmware programs the result there and into the header's
Result byte, and zeroes the header's magic so the request runs once. It then
restarts into its USB bootloader.

| Result | Meaning |
|---|---|
| 1 | Done |
| 2 | The image is for another Airfrog model |
| 3 | The image's SHA-256 doesn't match the header |
| 4 | The image isn't valid Airfrog firmware: its size is 0, it is too short to contain the model number, or it fails ESP-IDF's image verification |
| 5 | The image is larger than 1.5 MB or the firmware partition |
| 6 | Reading the header or the image from One ROM failed |
| 7 | Writing Airfrog's flash failed |
| 8 | Erasing Airfrog's flash failed |
| 9 | The request header isn't valid |

One ROM's recovery firmware records its own result when Airfrog stops
responding:

| One ROM result | Meaning |
|---|---|
| 0x80 | Airfrog didn't acknowledge the pattern within 15 s |
| 0x81 | Airfrog acknowledged the pattern but didn't start the request within 15 s |
| 0x82 | Airfrog started the request, then stopped for 30 s without writing a result |

A request with a 1.34 MB image took 35.6 s on a Mini, most of it reading the
image.

Airfrog logs the details of each failure on J2's TX.

## Other cases

| Condition | Action |
|---|---|
| A pin is low, but there is no pattern | Airfrog starts normally, 10 ms later |
| The factory app is missing or damaged | Airfrog acknowledges the pattern, then starts its main app without reading the header. One ROM records 0x81 |
| The header's magic is wrong | Airfrog restarts without performing the request or writing a result. One ROM records 0x82 |
| The header's version or action is wrong, or a byte the header defines as zero isn't zero | Airfrog writes result 9 and restarts without performing the request |
| An erase succeeds but its result can't be written | The request remains, and the recovery setting is now off. At the next power-up One ROM records 0x80 |

A board connected to J1-10 and J1-8 must not send the pattern as Airfrog starts,
unless it is requesting recovery.
