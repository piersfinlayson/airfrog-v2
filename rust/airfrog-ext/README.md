# airfrog-ext

Creates, packages and publishes [Airfrog](https://airfrog.org) extensions. See [airfrog-extensions](https://github.com/piersfinlayson/airfrog-extensions) for writing and publishing an extension.

## Building

airfrog-ext is built in [airfrog-v2](https://github.com/piersfinlayson/airfrog-v2)
with [airfrog-site](https://github.com/piersfinlayson/airfrog-site) alongside
it:

```sh
git clone https://github.com/piersfinlayson/airfrog-v2.git
git clone https://github.com/piersfinlayson/airfrog-site.git
cd airfrog-v2/rust
cargo build --release -p airfrog-ext
```

`SITE` selects another airfrog-site directory.

## wamrc

`package` and `publish` compile an extension's WASM module with wamrc,
WAMR's AOT compiler. Build it in `airfrog-v2`:

```sh
ci/build-wamrc.sh
```

This writes `build/wamrc/wamrc`, the WAMR version in `wamr/version` with
airfrog-v2's patches. It requires CMake and a C and C++ compiler. The first
build also builds Espressif's LLVM, which requires Ninja and ccache.
`WAMR_LLVM` selects an LLVM already built.

airfrog-ext runs the `wamrc` in its own directory, or the one `--wamrc PATH`
or `AIRFROG_WAMRC` selects, and fails with any other wamrc.

## new

```sh
airfrog-ext new NAME --lang c|rust
```

Creates an extension project in `NAME/`. `NAME/README.md` contains the steps
to build and package it.

## api

```sh
airfrog-ext api
```

Updates the WASM API headers of the C project in the current directory. In a
Rust project, change the `airfrog-ext-api` version in `Cargo.toml` instead.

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

- is over 1 MB
- isn't a valid WASM module, or is a component
- imports anything from a module other than `afx`
- exports `afx_start` or an `afx_call_` function of the wrong type. The types
  are `EXPORTS` in `src/module.rs`
- exports `malloc` or `free`, or exports that WAMR uses as malloc or free:
  `__new` of type (i32, i32) -> i32 with `__retain` or `__pin` of type
  i32 -> i32, or `__release` or `__unpin` of type i32 -> ()
- has 64-bit memory
- has memory or a table that can grow: a maximum missing or above its
  initial size
- has active data outside its memory
- uses more than 64 KB of RAM

`homepage` is required and must be an `https://` address.

`ui` must be an `https://` address, or an `http://127.0.0.1` or
`http://localhost` address at any port.

## publish

```sh
airfrog-ext publish PACKAGE [--repository DIR] [--url URL] [--site DIR] [--wamrc PATH]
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
  the extensions manifest
- adds the version to the extensions manifest `manifest.json`, highest version
  first
- deletes `manifest.json.minisig`, which no longer matches

The image's address in the extensions manifest is under `URL`, which ends in
`/`. By default it is the directory of `EXTENSIONS_MANIFEST` in airfrog-site's
`urls.toml`, from `--site DIR`, `SITE` or airfrog-site beside airfrog-v2.

It fails, changing nothing, when:

- the package fails `package`'s checks
- the package contains `extension.wasm` and the metadata doesn't have
  `build_output`, or the reverse
- the version is already published, or one that differs from it only in
  case
- the extension is depublished
- `ui` is an `http://127.0.0.1` or `http://localhost` address and `URL`
  isn't
- another extension in the extensions manifest has its UI on the same host
  name with a different author or contact

airfrog-site's `ci/release-extensions.py` signs the extensions manifest and
the images. Airfrog installs an unsigned image only over serial or the Airfrog
Access Point started with the recovery button.

## depublish

```sh
airfrog-ext depublish NAME [--repository DIR]
```

Marks the extension NAME depublished in the extensions manifest in `DIR`, the
current directory by default, and deletes `manifest.json.minisig`.
