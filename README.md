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

Airfrog is an ESP32-based device with firmware written in C using ESP-IDF.

The CLI and other tooling are written in Rust.

Extensions add functions to Airfrog through an open API. An extension has one or both of:

- a web UI hosted online and opened from its tab in the Airfrog UI
- a WASM module running on Airfrog

WASM modules are written in C or Rust.

Extensions can be published to and installed from the Airfrog Extension Repository, or installed from a file.

The Airfrog models are:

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

## Extensions

To write an [extension](https://github.com/piersfinlayson/airfrog-extensions), see [DEVELOPING](https://github.com/piersfinlayson/airfrog-extensions/blob/main/DEVELOPING.md) (the airfrog-extensions repo).

## Repository layout

| Directory | Contents |
|---|---|
| `apps/` | The Airfrog firmware and the factory app |
| `components/` | Components used by the apps |
| `docs/` | Protocol specifications |
| `rust/` | Rust crates, including the CLI and client library |
| `onerom/` | One ROM's recovery and serial firmware |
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
| [airfrog-ext](rust/airfrog-ext) | The tool to create, package and publish extensions |
| [airfrog-ext-api](rust/airfrog-ext-api) | Airfrog's Rust extension API |
| [airfrog-signing-server](rust/airfrog-signing-server) | The release signing server |

## Licence

MIT. See [LICENSE](LICENSE).
