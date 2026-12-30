# Developing Airfrog

How to build Airfrog firmware and software and test it on an Airfrog.

Released Airfrog software is signed with airfrog.org's release key and
downloaded from airfrog.org. Your builds must be signed with a developer key
instead and served from your own computer by airfrog-site's `ci/dev.py`.

## Setup

Clone airfrog-v2, [airfrog-site](https://github.com/piersfinlayson/airfrog-site)
and swdhost into the same directory, using the commands in the
[README](README.md). Run the commands below in airfrog-v2.

Requirements:

- OpenSSL 3 or later as `openssl`. The `openssl` in macOS is LibreSSL and
  doesn't work.
- CMake as `cmake`

With Homebrew:

```bash
brew install openssl@3 cmake
export PATH="$(brew --prefix openssl@3)/bin:$PATH"
```

Install Python and set the paths the commands below use:

```bash
PY="$(../airfrog-site/ci/install-python.sh)/python3"
DEV=../airfrog-site/ci/dev.py
```

## Branches

CI in airfrog-v2, airfrog-site and the airfrog-ext repositories checks out the
other Airfrog repositories at the branch with its own branch's name, or at main
when they don't have one. Work on a change across repositories in branches
with the same name. one-rom-site isn't branched. Its CI uses the branch in its
`airfrog/extensions/one-rom/tests/airfrog-branch`, which is set back to `main`
once those branches are merged.

## Make a developer key

```bash
"$PY" "$DEV" keys
```

This writes the private half to `../airfrog-site/build/dev/keys/private.pem`
and the public half to `../airfrog-site/build/dev/keys/public.hex`. Keep the
key. Firmware built with it installs updates over the home network only when
they are signed with it. If the key is lost, install new developer firmware
over serial or the Airfrog Access Point started with the recovery button.

## Set the server's address and key

The local server runs at 127.0.0.1 because airfrog-ext publishes an extension
whose UI is at a local address only into a local repository. Open the
Airfrog home page and run the CLI on this computer too. The commands below use
port 18560. Any free port works.

Set these before every build:

```bash
export AIRFROG_MANIFEST=http://127.0.0.1:18560/manifest.json
export AIRFROG_KEYS="$(cat ../airfrog-site/build/dev/keys/public.hex)"
```

## Build

Build the firmware. For a Mini:

```bash
ci/build.sh mini
```

Build the developer CLI:

```bash
(cd rust && cargo build --release -p airfrog)
AF=rust/target/release/airfrog
```

The released `airfrog` CLI doesn't work with an Airfrog running developer
firmware. It stops when the Airfrog's manifest address and release keys differ
from its own.

## Serve

```bash
"$PY" "$DEV" serve --host 127.0.0.1 --port 18560
```

This builds and signs these into `../airfrog-site/build/dev/serve/` and serves
them until stopped with Ctrl-C:

- The Airfrog UI, built from airfrog-site by its `ci/build-ui.sh`.
- The manifests, written by the code of airfrog-site's release scripts in its
  `ci/`. To change a manifest's format, change that code and the code that
  reads the manifest. The support firmware and CLI manifests don't list
  releases.
- The firmware of each released model that `ci/build.sh` built with the same
  address and key. Firmware built otherwise is skipped. `--airfrog-v2 DIR`
  reads the firmware from another airfrog-v2 checkout.
- The client library.
- The extension repository `../airfrog-site/build/dev/extensions/`.
  `--extensions DIR` serves another repository.

Run it again after each change. It uses ESP-IDF from `INSTALL_DIR`, as
`ci/build.sh` does.

## Install the first developer firmware

An Airfrog running released firmware installs only firmware signed with the
release key over the home network. Install the first developer firmware over
serial with the developer CLI, while `ci/dev.py serve` runs. SERIAL_PORT is the
USB serial adapter's port:

```bash
"$AF" commission --model mini --serial-adapter SERIAL_PORT --wifi-ssid NETWORK --hostname NAME
```

This installs the latest firmware the server lists.

Or hold the recovery button for 3 seconds to start the Airfrog Access Point,
open `http://192.168.4.1/` and install this file from the System tab:

```
../airfrog-site/build/dev/serve/images/firmware/airfrog-mini/vVERSION/airfrog-mini.bin
```

Then open the Airfrog home page on the home network, for example
`http://NAME.local/`. It loads the Airfrog UI from your server.

## Update over the home network

Build the firmware again and restart `ci/dev.py serve`. Then install the
latest firmware the server lists:

```bash
"$AF" program
```

The Airfrog UI displays a release on the System tab only when it is newer
than the running firmware. Raise `PROJECT_VER` in
`apps/airfrog/CMakeLists.txt`, or install the file with Update firmware on the
System tab.

## Go back to released firmware

Install released firmware over serial with the released `airfrog` CLI:

```bash
airfrog commission --model mini --serial-adapter SERIAL_PORT --wifi-ssid NETWORK --hostname NAME
```

Or start the Airfrog Access Point with the recovery button and install
`airfrog-mini.bin` from images.airfrog.org with the developer CLI. It installs
unsigned there:

```bash
"$AF" program --airfrog 192.168.4.1 --firmware airfrog-mini.bin
```

## Extensions

Build airfrog-ext:

```bash
(cd rust && cargo build --release -p airfrog-ext)
```

An extension with a WASM module also requires wamrc, which
`ci/build-wamrc.sh` builds. Build the package `NAME-VERSION.afx` with
`airfrog-ext package` in the extension's directory, following
[airfrog-extensions' DEVELOPING](https://github.com/piersfinlayson/airfrog-extensions/blob/main/DEVELOPING.md).

`ci/dev.py serve` makes `../airfrog-site/build/dev/extensions/` with an empty
extensions manifest the first time it runs. Publish the package into it, then restart
`ci/dev.py serve`. PACKAGE is the path of `NAME-VERSION.afx`:

```bash
rust/target/release/airfrog-ext publish PACKAGE --repository ../airfrog-site/build/dev/extensions --url http://127.0.0.1:18560/extensions/
```

Install the extension from the Airfrog UI's Extensions tab, or with the
developer CLI:

```bash
"$AF" extension install --extension NAME
```

### An extension UI on this computer

Set `ui` in the extension's `extension-meta.json` to the UI's address, for
example `http://localhost:8000/hello/`, and serve the UI from there.

Without full access, the Airfrog UI forwards only these requests from the
extension UI:

- CLAIM, RELEASE, TARGET_CMD and IDENTIFY
- AIRFROG_CMD commands that start `GET_`
- EXT_CMD to its own extension

With full access it forwards every request. To give the UI full access, add
its address:

```bash
"$PY" "$DEV" serve --host 127.0.0.1 --port 18560 --full-access http://localhost:8000/hello/
```

This adds the address's website, `http://localhost:8000`, to the Airfrog
manifest's `full_access_websites`. `--full-access` can be repeated.

## Other builds

```bash
ci/build.sh
```

This builds the factory app and the Airfrog firmware for every model into
`build/<app>/<model>/`, where `<model>` is the model's key, for example `build/airfrog/mini/`. `ci/build.sh mini` builds
one model. Each is built on its chip's ESP-IDF target. The
factory app's project builds the released bootloader, version 2, with the
recovery hook. The factory app's version is in `apps/factory/version`, and the
bootloader's is `CONFIG_BOOTLOADER_PROJECT_VER` in
`apps/factory/sdkconfig.defaults`.
Each build reads its model from airfrog-site's `schema.toml`, beside this
repository or at `SITE` (`components/pins/model.cmake`). Each model's GPIOs
are in `components/pins/pins.h`. Its settings, for example Pro's PSRAM, are in
`apps/<app>/sdkconfig.model.<model>`.
`TEST_PINS=mini ci/build.sh mini-v2` builds a test model of airfrog-site's
`tests/fixtures/models.toml` with Mini's pins. `ci/qemu.sh` uses the same
variable.
The script installs the pinned Python and ESP-IDF into `/opt/espressif` first,
or into `INSTALL_DIR` if set.

`ci/release-files.py` writes the release files to
`build/airfrog/<model>/release/`:

- `airfrog-MODEL.bin`, the update image
- `airfrog-MODEL.factory.bin`, the factory image
- `airfrog-MODEL.factory/`, the factory files: the bootloader,
  `partitions.csv`'s table, otadata selecting ota_0, the factory app, the app
  and `commission.json`

The apps build with `partitions-app.csv`, the same table without the factory
partition, because ESP-IDF checks an app's size against the smallest app
partition.

```bash
ci/build-onerom.sh
```

builds One ROM's recovery and serial firmware into `build/onerom/` with the pico-sdk that
`ci/build-pico.sh` also uses. Each has a settings block that
`airfrog-cli` fills for the One ROM board
(`components/protocol/airfrog_recovery.h`).

```bash
ci/build-cli.sh
```

builds the `airfrog` CLI into `build/cli/` on macOS and Linux. The macOS build
is signed unless run with `nosign`.

```powershell
ci\build-cli.ps1
```

builds the CLI on Windows and signs it unless run with `nosign`.

ESP-IDF's HTTP server is built with
`esp-idf/patches/esp_http_server-close.patch`, which stops it closing a
session twice. A second close can end a new connection that has taken the
closed session's slot. `apps/airfrog/CMakeLists.txt` copies ESP-IDF's
`components/esp_http_server` into the build directory, applies the patch to
the copy and builds the copy in place of ESP-IDF's. The build fails if the
patch doesn't apply to the installed ESP-IDF.

The Airfrog firmware contains the release keys' public halves and the Airfrog
manifest's address, from airfrog-site's `commissioning/release-keys.js`
through `apps/airfrog/schema.cmake`. The environment variables `AIRFROG_KEYS`,
keys of 64 hex digits separated by commas, and `AIRFROG_MANIFEST` replace them
(`apps/airfrog/release-keys.cmake`). The build fails on two keys with the same
key ID, a key's first 8 bytes:

```bash
AIRFROG_KEYS=<key>,<key> AIRFROG_MANIFEST=http://HOST:PORT/manifest.json ci/build.sh mini
```

Airfrog checks firmware and extension signatures with Monocypher 4.0.2, which
`ci/fetch-monocypher.sh` fetches once from the owner's fork into
`build/monocypher/`, with its licence. `ci/vendor-noble.sh` bundles
noble-ed25519 and noble-hashes, at the versions pinned in `ci/`, into
`build/noble/noble.js` with their licences, for the home page. `ci/build.sh`
runs both. `ci/vendor-setup.sh` writes `apps/airfrog/main/vendor/setup.js` and
`base.css` from airfrog-site. Run it after changing airfrog-site's `js/`.
`ci/test.sh` fails until it has run.

airfrog-site's `schema.toml` defines the WebSocket protocol's constants and
layouts, the home page's texts, and the project name ESP-IDF writes into the
images. Its `ci/schema.py write v2 DIR` writes this repository's generated
files:

- `components/protocol/airfrog_awp.h`
- `components/protocol/airfrog_image.h`
- `components/protocol/airfrog_recovery.h`
- `rust/airfrog-ext-api/src/awp.rs`
- `rust/airfrog-cli/src/schema.rs`
- `rust/airfrog-client/src/schema.rs`
- `rust/picoboot-airfrog/src/text.rs`
- `rust/airfrog-signing-server/src/models.rs`
- `ci/awp.py`
- `apps/airfrog/schema.cmake`
- `apps/airfrog/main/page-texts.js`, which the build puts in `index.html`

`ci/test.sh` fails when one of them, or a table in
`docs/websocket-protocol.md` or `docs/recovery-protocol.md`, differs from the
schema.

## Recovery setting storage

Airfrog's settings are stored in NVS, which the bootloader can't read. The
bootloader requires the RECOVERY setting, so the firmware writes RECOVERY to
the `boot_settings` partition as well as to NVS.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 4 | magic | `AFRC`, 0x43524641 |
| 4 | 4 | recovery | 0 off. Any other value is on |

- At startup and whenever RECOVERY changes, the firmware writes the
  `boot_settings` partition if it doesn't match NVS.
- If the magic field isn't `AFRC`, for example after the partition has been
  erased, RECOVERY is off.
- A factory reset erases NVS but not the `boot_settings` partition. At the
  next startup the firmware updates the `boot_settings` partition to match NVS,
  so its recovery field becomes 0.

## Releasing

Each firmware has its own releases:

- `airfrog-MODEL`, a released model's Airfrog firmware, at the version
  `ci/build.sh` builds
- `onerom-airfrog-recovery`, One ROM's recovery firmware, at the version in
  `onerom/recovery-version`
- `onerom-airfrog-serial-recovery`, One ROM's serial firmware, at
  the version in `onerom/serial-recovery-version`
- `pico-airfrog-serial-adapter`, the Pico's serial adapter firmware, at the
  version in `pico/serial-adapter-version`

```bash
ci/release.sh ../airfrog-site ../images.airfrog.org airfrog-mini https://HOST:8444
```

publishes a release of the firmware in an images.airfrog.org checkout, at the
paths airfrog-site's `urls.toml` defines. An Airfrog firmware release has its
release files and Airfrog's internal JS setup module. The signing server at
the last argument signs the app, and the release files contain the signed
file. It fails when:

- `release-keys.js` doesn't have the release key and the backup key
- the firmware doesn't contain both keys and its Airfrog manifest's address
- the factory app's or the bootloader's sources have changed since the model's
  last release without a higher version (`ci/release-check.py`)
- the release would change a published file

`ci/release-app.sh SITE IMAGES MODEL APP` publishes an Airfrog firmware
release from an app that is already signed, without the key checks.
`ci/release.sh` runs it after its key checks and signing, and airfrog-site's
`ci/dev.py` runs it with an app signed with the developer key.

Then, in airfrog-site:

- `ci/release-firmware.py` adds the release to the firmware manifest, or to the
  support firmware manifest for firmware other than Airfrog's, and signs the
  manifest.
- `ci/promote-firmware.py` makes a release the latest of its firmware.
- `ci/release-cli.py` adds a release of the `airfrog` CLI to the CLI manifest
  and signs it. `ci/promote-cli.py` makes it the latest.
- `ci/release-ui.py` publishes the Airfrog UI and signs the UI
  manifest.
- `ci/release-airfrog.py` signs the Airfrog manifest, which is published at
  `https://meta.piers.rocks/airfrog/manifest.json`.

## Testing

The Rust gates, which CI runs:

- `ci/rust-lint.sh` checks formatting and clippy.
- `ci/rust-tests.sh` runs the tests.
- `ci/rust-docs.sh` builds the documentation with warnings as errors.
- `ci/test-crates.sh` runs the tests on Windows and macOS.

```bash
ci/test.sh
```

builds and runs the tests of `components/protocol/`, `components/bootrom/`,
`components/target/`, `components/extensions/`, `components/leds/` and
`components/recovery/` with the host's C compiler. The relay's tests run
against a model of One ROM's I2C registers, and the factory app's request
handling against the recovery firmware's own I2C device.

```bash
ci/qemu.sh
```

builds the Airfrog firmware with QEMU's Ethernet in place of WiFi and
commissions it with its release files in QEMU for each model. It then runs:

- `test/qemu_ws.py`: the HTTP server and the WebSocket
- `test/qemu_ota.py`: messages over serial, firmware update and the return to
  the previous firmware without OTA_CONFIRM
- `test/qemu_recovery.py`: the firmware under bootloader versions 1 and 2, and
  the factory app

QEMU doesn't emulate One
ROM's I2C device, so One ROM never responds over I2C.

When a test fails, `ci/qemu.sh` displays the end of the firmware's log and the
last packets of QEMU's network, marking those the network card didn't store. It
keeps the recording and the card's log beside the firmware's log in
`build/qemu/MODEL/`.

```bash
ci/test-home-page.sh
```

tests the Airfrog home page in a headless Chrome against the firmware in QEMU,
with manifests signed by the test keys that `test/make_keys.py` generates.
QEMU's firmware is built with those keys and the Airfrog manifest's address
on port 18190. QEMU builds have test routes, `/qemu-ap` and `/qemu-button`,
in place of the access point and the recovery button, and `/qemu-leds`,
which returns the status LED's state and the RGB colours sent.

```bash
ci/test-esp-rom.sh
```

tests the `airfrog` CLI's ROM loader client against QEMU. It requires
`ci/build.sh mini` first.
