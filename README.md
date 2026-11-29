# Airfrog

<img src="https://airfrog.org/images/airfrog-quarter.png" alt="Airfrog beside a US quarter" align="right" width="360">

[Airfrog](https://airfrog.org) is a tiny WiFi co-processor for microcontrollers, adding wireless networking, programming and management.

This repository contains Airfrog's firmware, command line interface and tooling. The hardware design is in [airfrog-pcb](https://github.com/piersfinlayson/airfrog-pcb).

### New to Airfrog?

Start at [airfrog.org](https://airfrog.org):

- [Getting started](https://airfrog.org/getting-started/)
- [Hardware](https://airfrog.org/hardware/)
- [Commissioning](https://airfrog.org/commissioning/)
- [CLI](https://airfrog.org/cli/)
- [Recovery](https://airfrog.org/recovery/)

The rest of this README is for people who want to build or modify Airfrog, or write software that uses it.

## Technical Overview

Airfrog is an ESP32-based device, with firmware written in C using ESP-IDF.

Supporting tooling, such as the CLI, is written in Rust.

Airfrog provides an open API to build extensions, which add small discrete chunks of function to Airfrog.  These consist of one or both of:

- a web UI element hosted online and accessible from Airfrog's management UI
- a WASM module running on board Airfrog.

WASM modules are written in C or Rust.

Extensions can be published to and installed from the online Airfrog extensions repository, or loaded directly into Airfrog from a file.

Airfrog PCBs are custom designs in the [airfrog-pcb](https://github.com/piersfinlayson/airfrog-pcb) repo:

- Airfrog Mini - using an ESP32 C3 Mini
- Airfrog Pro - using an ESP32 S3 Mini

## Building

The build uses [airfrog-site](https://github.com/piersfinlayson/airfrog-site) and [swdhost](https://github.com/piersfinlayson/swdhost), which must be checked out beside this repository:

```bash
git clone https://github.com/piersfinlayson/airfrog-v2.git
git clone https://github.com/piersfinlayson/airfrog-site.git
git clone https://github.com/piersfinlayson/swdhost.git
```

Build the firmware for every Airfrog model:

```bash
cd airfrog-v2
mkdir -p ~/espressif
INSTALL_DIR=~/espressif ci/build.sh
```

The script installs the pinned version of ESP-IDF in `INSTALL_DIR`. The firmware is in `build/airfrog/`.

Build the CLI:

```bash
cd rust
cargo build --release -p airfrog
```

[DEVELOPING](DEVELOPING.md) covers the other builds, the tests and releasing.

## Protocols

- [Airfrog WebSocket Protocol](docs/websocket-protocol.md) - used by clients to communicate with Airfrog
- [Airfrog Recovery Protocol](docs/recovery-protocol.md) - used by One ROM to recover an Airfrog

## Developing

To build your own Airfrog software and test it on an Airfrog, see [DEVELOPING](DEVELOPING.md).

## Extensions

[Extensions](https://github.com/piersfinlayson/airfrog-extensions) add functions to Airfrog. To write one, see [DEVELOPING](https://github.com/piersfinlayson/airfrog-extensions/blob/main/DEVELOPING.md).

## Repository layout

| Directory | Contents |
|---|---|
| `apps/` | The Airfrog firmware and factory applications |
| `components/` | Components used by the apps |
| `docs/` | Protocol specifications |
| `rust/` | Rust crates, including the CLI and client library |
| `onerom/` | One ROM's Airfrog recovery firmware |
| `pico/` | Serial adapter firmware for the Pico/Pico 2 |
| `ci/` | Build and test scripts |
| `test/` | Firmware tests |

## Rust crates

| Crate | Contents |
|---|---|
| [airfrog](rust/airfrog) | The CLI |
| [airfrog-cli](rust/airfrog-cli) | The library used by the CLI |
| [airfrog-client](rust/airfrog-client) | The client library |
| [airfrog-fake](rust/airfrog-fake) | A fake Airfrog for testing clients |
| [picoboot-airfrog](rust/picoboot-airfrog) | A WiFi transport for picoboot |
| [airfrog-ext](rust/airfrog-ext) | Used to package and publish extensions |
| [airfrog-ext-api](rust/airfrog-ext-api) | Airfrog's Rust extension API |

## Licence

MIT. See [LICENSE](LICENSE).
