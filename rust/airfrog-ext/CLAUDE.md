# airfrog-ext

Creates, packages and publishes Airfrog extensions.

## Building

In `airfrog-v2/rust`:

```sh
cargo build --release -p airfrog-ext
```

The build reads the WAMR version from `airfrog-v2/wamr/version`, the
Airfrog models from airfrog-site's `schema.toml` (`SITE`, or airfrog-site
beside airfrog-v2) and embeds the WASM API headers from
`components/extensions/include/` and `components/protocol/`.

`package` and `publish` compile WASM modules with wamrc, WAMR's AOT
compiler, patched to add `--enable-termination-checks`. Build it in
`airfrog-v2`:

```sh
ci/build-wamrc.sh
```

The script builds `build/wamrc/wamrc` from `ci/fetch-wamr.sh`'s WAMR checkout,
which must be at the commit in `wamr/commit`, with `wamr/patches/` applied. `WAMR_SRC` is as for `ci/fetch-wamr.sh`.

wamrc links with Espressif's LLVM, which has the RISC-V and Xtensa targets
the ESP32-C3 and ESP32-S3 require. `WAMR_LLVM` is its build directory. Without
`WAMR_LLVM`, the script builds it in the checkout with WAMR's
`build-scripts/build_llvm.py --platform xtensa --arch RISCV`, unless it is
already built there. That downloads Espressif's LLVM and requires `ninja`.
The script fails when the LLVM doesn't have both targets.

airfrog-ext runs the `wamrc` in its own directory, or the one `--wamrc PATH`
or `AIRFROG_WAMRC` selects. It fails unless the program is wamrc of the WAMR
version in `wamr/version` with `--enable-termination-checks`. An extension
without a module doesn't use wamrc.

## new

```sh
airfrog-ext new NAME --lang c|rust
```

Writes the project of extension `NAME` in `NAME/`. Its WASM module logs
each event. Each language's project contains `extension-meta.json`, with
fields to fill in, and:

- C: `src/main.c`, the WASM API headers in `include/`, and a
  `Makefile` that builds `build/NAME.wasm` with wasi-sdk's clang: `make
  WASI_SDK=DIR`.
- Rust: `src/lib.rs`, `Cargo.toml`, which depends on `airfrog-ext-api` from
  crates.io, and `.cargo/config.toml`, which builds for
  `wasm32-unknown-unknown`: `cargo build --release`.

Both link with an 8 KB stack and one 64 KB page of memory that can't grow,
and export `__heap_base` and `__data_end` so WAMR allocates only the memory
the module uses.

## api

```sh
airfrog-ext api
```

Updates the WASM API headers of the C project in the current directory. In a Rust project, change the `airfrog-ext-api` version
in `Cargo.toml` instead.

## package

```sh
airfrog-ext package [--wamrc PATH]
```

Checks `extension-meta.json` in the current directory and creates the
extension package `NAME-VERSION.afx` there. For an extension with
`build_output`, it checks the WASM module at that path and compiles it for
each Airfrog model. The package is a zip file containing:

- `extension-meta.json`, unchanged
- `extension.wasm`, the WASM module, for an extension with one
- `images/`, the extension image for each model, or one image with
  model 0 for an extension without a module

A WASM module fails when it:

- is over 1 MiB
- imports anything from a module other than `afx`
- exports `malloc` or `free`, or exports that WAMR uses as malloc or free:
  `__new` of type (i32, i32) -> i32 with `__retain` or `__pin` of type
  i32 -> i32, or `__release` or `__unpin` of type i32 -> ()
- has 64-bit memory
- has memory or a table that can grow: a maximum missing or above its
  initial size
- has active data outside its memory
- uses more than 64 KB of RAM

Its RAM is the memory and tables WAMR allocates for it. WAMR allocates the
initial memory, or `__heap_base` rounded up to 8 when the module exports
`__heap_base` and `__data_end`, doesn't use `memory.size` or `memory.grow`,
and `__data_end` rounded up to 16 isn't above `__heap_base`. The templates'
modules export both, so their memory is their stack and data. Each table is
24 bytes and 4 bytes per element.

wamrc compiles the module to run from flash (`--xip`) with
`--enable-termination-checks`. In each image the module starts at a multiple
of 4 bytes, after zeros.

`ui` is an `https://` address, or an `http://127.0.0.1` or
`http://localhost` address at any port and path, so a UI can be installed
unsigned and tested before it is hosted.

## publish

```sh
airfrog-ext publish PACKAGE [--repository DIR] [--url URL] [--wamrc PATH]
```

Publishes an extension package to the Airfrog Extension Repository in `DIR`,
the current directory by default:

- writes `NAME/VERSION/extension-meta.json` and, for an extension with a
  module, `NAME/VERSION/extension.wasm`
- compiles the module for each model and writes each extension image to
  `NAME/VERSION/wamr-WAMR/model-N.bin`, or writes
  `NAME/VERSION/wamr-0.0.0/model-0.bin` for an extension without a module
- compiles every stored module, depublished or not, that doesn't have images
  for this airfrog-ext's WAMR version, writes those images and adds them to
  the extensions manifest. Stored modules aren't checked again.
- adds the version to the extensions manifest `manifest.json`, highest version
  first
- deletes `manifest.json.minisig`, which no longer matches

The image's address in the extensions manifest is under `URL`, which ends in
`/`. By default it is the directory of `EXTENSIONS_MANIFEST` in airfrog-site's `urls.toml`,
from `--site DIR`, `SITE` or airfrog-site beside airfrog-v2.

The package's images aren't used. Its `extension-meta.json` is read up to
2,048 bytes and its `extension.wasm` up to 1 MiB. It makes the same checks
as `package`
and fails, changing nothing, when:

- the package contains `extension.wasm` and the metadata doesn't have
  `build_output`, or the reverse
- the version is already published, or one that differs from it only in
  case
- the extension is depublished
- `ui` is an `http://127.0.0.1` or `http://localhost` address and `URL`
  isn't
- another extension in the extensions manifest has its UI on the same
  host name with a different author or contact

Sign the extensions manifest and the images with airfrog-site's
`ci/release-extensions.py`. It fails for an extensions manifest containing a UI that isn't
`https://`. Until then the images are unsigned, so Airfrog installs them only
over serial or the Airfrog Access Point started with the recovery button.

## depublish

```sh
airfrog-ext depublish NAME [--repository DIR]
```

Marks the extension depublished in `manifest.json` and deletes
`manifest.json.minisig`. Fails when the extension isn't in the extensions
manifest or is already depublished. Sign the extensions manifest as after
`publish`.

## Tests

```sh
cargo test -p airfrog-ext
```

The tests use a fake wamrc. Two tests are ignored by default:

- the real wamrc, from `build/wamrc/wamrc` or `AIRFROG_WAMRC`
- building a new C project, with `WASI_SDK`

Run them with `cargo test -p airfrog-ext -- --ignored`.
