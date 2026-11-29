# airfrog-ext

Creates, packages and publishes [Airfrog](https://airfrog.org) extensions. See [airfrog-extensions](https://github.com/piersfinlayson/airfrog-extensions) for writing and publishing an extension.

## Building

airfrog-ext is built in [airfrog-v2](https://github.com/piersfinlayson/airfrog-v2)
with [airfrog-site](https://github.com/piersfinlayson/airfrog-site) beside
it:

```sh
git clone https://github.com/piersfinlayson/airfrog-v2.git
git clone https://github.com/piersfinlayson/airfrog-site.git
cd airfrog-v2/rust
cargo build --release -p airfrog-ext
```

This writes `airfrog-v2/rust/target/release/airfrog-ext`. The build reads
the Airfrog models from airfrog-site's `schema.toml`. `SITE` selects another
airfrog-site directory.

## wamrc

`package` and `publish` compile an extension's WASM module with wamrc,
WAMR's AOT compiler. It must be the WAMR version in airfrog-v2's
`wamr/version`, patched to add `--enable-termination-checks`. Build it in
`airfrog-v2`:

```sh
ci/build-wamrc.sh
```

This writes `build/wamrc/wamrc`. It requires CMake and a C and C++
compiler. wamrc links with Espressif's LLVM, which the first build also
builds. That requires Ninja and ccache. `WAMR_LLVM` selects an LLVM already built. The
script's header lists its other settings.

airfrog-ext runs the `wamrc` in its own directory, or the one `--wamrc PATH`
or `AIRFROG_WAMRC` selects. It fails unless that is the pinned, patched
wamrc. `package` doesn't run wamrc for an extension without a WASM module.
`publish` runs it for every stored module without images for this WAMR
version, whatever the extension being published.

## WASM compiler

Build a C module with [wasi-sdk](https://github.com/WebAssembly/wasi-sdk/releases)'s
clang:

```sh
make WASI_SDK=DIR
```

`DIR` is wasi-sdk's directory. The Makefile runs `DIR/bin/clang`, which can
be any clang with the WebAssembly target and `wasm-ld` beside it.

Build a Rust module with Rust's `wasm32-unknown-unknown` target:

```sh
rustup target add wasm32-unknown-unknown
cargo build --release
```

## new

```sh
airfrog-ext new NAME --lang c|rust
```

Writes a new extension project in `NAME/`, with `extension-meta.json` to fill
in and a WASM module that logs each event. A C project builds with
`make WASI_SDK=DIR` and a Rust project with `cargo build --release`.

## api

```sh
airfrog-ext api
```

Replaces the WASM API headers in the current directory's `include/` with
this airfrog-ext's. In a Rust project, change the `airfrog-ext-api` version
in `Cargo.toml` instead.

## package

```sh
airfrog-ext package [--wamrc PATH]
```

Checks `extension-meta.json` in the current directory and writes the
extension package `NAME-VERSION.afx` there. For an extension with
`build_output`, it checks the WASM module at that path and compiles it for
each Airfrog model. The package is a zip file containing:

- `extension-meta.json`, unchanged
- `extension.wasm`, the WASM module, for an extension with one
- `images/`, the extension image for each model, or one image with
  model 0 for an extension without a module

A WASM module fails when it:

- is over 1 MiB
- isn't a valid WASM module, or is a component
- imports anything from a module other than `afx`
- exports `afx_start` or an `afx_call_` function Airfrog calls with another
  type. The types are `EXPORTS` in `src/module.rs`
- exports `malloc` or `free`, or exports that WAMR uses as malloc or free:
  `__new` of type (i32, i32) -> i32 with `__retain` or `__pin` of type
  i32 -> i32, or `__release` or `__unpin` of type i32 -> ()
- has 64-bit memory
- has memory or a table that can grow: a maximum missing or above its
  initial size
- has active data outside its memory
- uses more than 64 KB of RAM

`ui` is an `https://` address, or an `http://127.0.0.1` or
`http://localhost` address at any port and path, so a UI can be installed
unsigned and tested before it is hosted.

## publish

```sh
airfrog-ext publish PACKAGE [--repository DIR] [--url URL] [--site DIR] [--wamrc PATH]
```

Publishes an extension package in the Airfrog Extension Repository in `DIR`,
the current directory by default:

- writes `NAME/VERSION/extension-meta.json` and, for an extension with a
  module, `NAME/VERSION/extension.wasm`
- compiles the module for each model and writes each extension image to
  `NAME/VERSION/wamr-WAMR/model-N.bin`, or writes
  `NAME/VERSION/wamr-0.0.0/model-0.bin` for an extension without a module
- compiles every stored module, depublished or not, that doesn't have images
  for this airfrog-ext's WAMR version, writes those images and adds them to
  the list
- adds the version to the signed list `manifest.json`, highest version first
- deletes `manifest.json.minisig`, which no longer matches

The image's address in the list is under `URL`, which ends in `/`. By default
it is the directory of `EXTENSIONS_MANIFEST` in airfrog-site's `urls.toml`,
from `--site DIR`, `SITE` or airfrog-site beside airfrog-v2.

It fails, changing nothing, when:

- the package fails `package`'s checks
- the package contains `extension.wasm` and the metadata doesn't have
  `build_output`, or the reverse
- the version is already published, or one that differs from it only in
  case
- the extension is depublished
- `ui` is an `http://127.0.0.1` or `http://localhost` address and `URL`
  isn't
- another extension in the list has its UI on the same host name with a
  different author or contact

airfrog-site's `ci/release-extensions.py` signs the list and the images.
Airfrog installs an unsigned image only over serial or the access point
started with the recovery button.
