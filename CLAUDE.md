# airfrog-v2

Airfrog is a WiFi transport to microcontrollers. J1 connects it to its target. On v0.2.0
J1 fits One ROM Fire's 2x5 header, and other boards connect to it by wires. The
firmware builds for each Airfrog model: Mini with an ESP32-C3-MINI-1 and Pro
with an ESP32-S3-MINI-1-N4R2.

| Directory | Contents |
|---|---|
| `apps/airfrog/` | The Airfrog firmware |
| `apps/factory/` | The factory app and the bootloader with the recovery hook |
| `apps/airfrog/main/vendor/` | The home page's styles (`base.css`) and the Airfrog internal JS setup module |
| `components/` | Code the apps use |
| `components/protocol/` | The WebSocket protocol and One ROM I2C relay, without ESP-IDF |
| `components/recovery/` | The recovery hook's logic and the factory app's request handling, without ESP-IDF |
| `components/leds/` | The status LED's priority and patterns, without ESP-IDF |
| `onerom/` | One ROM's recovery and serial firmware |
| `test/` | Host tests of the components, and tests of the Airfrog firmware in QEMU |
| `pico/` | The Pico's serial adapter firmware |
| `rust/` | Airfrog's Rust crates and its signing server |
| `docs/` | The WebSocket and recovery protocols |
| `ci/` | Build, test and release scripts |
| `esp-idf/` | Patches to ESP-IDF |
| `wamr/` | The pinned WAMR version and its patches |

Building, testing, releasing and changes across repositories are in [DEVELOPING.md](DEVELOPING.md).

## Commissioning

Commissioning writes a release, or keeps the firmware Airfrog runs, then
sends Airfrog's settings over serial. Airfrog is powered from J1's 5 V, so the target must be
powered.

airfrog.org/commissioning runs in Chrome or Edge with a 3.3 V USB serial
adapter on J2. The `airfrog` CLI uses the same serial adapter:

```bash
airfrog commission --model mini --firmware build/airfrog/mini/release/airfrog-mini.factory.bin --wifi-ssid NETWORK
airfrog monitor log
```

A Pico or Pico 2 running the firmware `ci/build-pico.sh` builds is a serial adapter.
`airfrog pico program serial-adapter --firmware
build/pico/pico-airfrog-serial-adapter.uf2` programs it. Setting the serial adapter's
port to 1200 baud reboots it into BOOTSEL mode, as pico-sdk's USB serial does.
One ROM's serial firmware does the same. Behind a hub, macOS may not
power the Pico in BOOTSEL, so connect it directly to the Mac.

Logs are on J2's TX at 115200 baud.

## WiFi

Airfrog joins the network stored in its NVS. On a network the Airfrog
home page is at http://HOSTNAME.local/. The default hostname is the Airfrog
Access Point's default name, `airfrog-XXXX`. When another device uses the
hostname over mDNS, Airfrog uses ESP-IDF's new name, `HOSTNAME-2`, until it
restarts, and GET_HOSTNAME returns both.

When Airfrog doesn't have a network stored, or has failed to join it for 10
minutes, it starts the Airfrog Access Point, a WPA2/WPA3 network named
`airfrog-XXXX` with password `airfrogx`, which SET_WIFI_AP changes. The
Airfrog home page is then at http://192.168.4.1/ and every DNS name resolves to it.
While the Airfrog Access Point is on, Airfrog tries to join its network every
30 seconds. Once Airfrog has joined, the Airfrog Access Point is disabled. With
a station connected to it, it is disabled 2 minutes later or at WIFI_AP_STOP.

Holding the recovery button for 3 s while Airfrog runs starts the Airfrog Access
Point for 5 minutes, and Airfrog stays on its network. What a client can do depends on how
it is connected (`docs/websocket-protocol.md`, "Interfaces"). A packet for the access point's
address that arrives through the station is dropped, as is one for the
station's address that arrives through the access point.

## The Airfrog firmware

Clients use Airfrog with the Airfrog WebSocket Protocol (AWP), specified in
[docs/websocket-protocol.md](docs/websocket-protocol.md). Airfrog identifies
its target over SWD and offers services for it. AIRFROG_CMD GET_BOARDS
lists the boards Airfrog supports.

With a One ROM target, Airfrog reaches One ROM's firmware over I2C on J1-8 and
J1-10, One ROM's SEL_B and SEL_A, as One ROM's
`plugins/system/usb/I2C-PROTOCOL.md` specifies. SDA is SEL_B on fire-24-d,
fire-24-e and fire-24-eadb01, and SEL_A on the other boards. When the board is unknown,
Airfrog finds which by reading One ROM's identity block both ways round.

### The Airfrog home page

The Airfrog home page reads the Airfrog manifest, signed by a release key, then
loads the Airfrog UI from the UI manifest and the firmware
manifest at the addresses it contains. Each is signed by the key the Airfrog
manifest lists for it, or is at an https address when the Airfrog manifest
doesn't list a key. It checks
every file before it starts the Airfrog UI. When the Airfrog UI doesn't load,
or the URL ends `#local`, the Airfrog home page provides the Airfrog internal JS
setup module instead, with the reason. The setup module has the Network and
System tabs of the Airfrog UI, and Target settings on Advanced. It updates the
firmware from a file, and also from the firmware manifest when the Airfrog UI
requires newer firmware.

### Firmware update

AIRFROG_CMD's OTA commands over the WebSocket write a new firmware to the
inactive OTA slot and restart into it. The bootloader returns to the previous
firmware if OTA_CONFIRM doesn't arrive within 2 minutes. Airfrog checks the
signature as the image arrives, and installs unsigned or older firmware only
over the Airfrog Access Point started with the recovery button.

### Serial

Airfrog reads HELLO, TARGET and AIRFROG_CMD messages over serial as lines of
text among its log. A password is set or removed over serial without logging in.

### Recovery

The bootloader's hook starts the factory app when the target sends the
recovery pattern on J1-10 and J1-8 as Airfrog starts
(`docs/recovery-protocol.md`), if the RECOVERY setting is on. It is off by
default. The factory app reinstalls Airfrog's firmware
or erases its settings, as the target requests over I2C.

The recovery button at power-up:

- released within 10 s: Airfrog starts without starting extensions' WASM
  modules
- held for 10 s: the bootloader erases Airfrog's settings and extensions
