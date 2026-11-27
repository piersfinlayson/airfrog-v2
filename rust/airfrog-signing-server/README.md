# airfrog-signing-server

Signs Airfrog manifests, firmware images and extension images with the release
key. The key stays on the machine running the server. The server stores
nothing. It signs any valid file sent with the correct PIN.

## Building

In `airfrog-v2/rust`:

```sh
cargo build --release -p airfrog-signing-server
```

## Running

```sh
airfrog-signing-server --keys keys --tls-cert cert.pem --tls-key key.pem
```

- `--tls-cert` is the certificate chain and `--tls-key` its private key. The
  server terminates TLS itself.
- The server listens on `0.0.0.0:8444` unless `--listen` sets another address.
- It logs to stderr at `info` level unless `RUST_LOG` sets another level.

### Docker

In `airfrog-v2/rust`:

```sh
context=$(mktemp -d)
rsync -a --exclude target ./ "$context"
docker build -f "$context/airfrog-signing-server/Dockerfile" \
    -t airfrog-signing-server "$context"
```

The container runs as user 10001, which must be able to read the keys and the
TLS files:

```sh
docker run -d --restart unless-stopped --name airfrog-signing-server -p 8444:8444 \
    -v "$PWD/keys:/srv/keys:ro" -v "$PWD/tls:/srv/tls:ro" \
    airfrog-signing-server --keys /srv/keys \
    --tls-cert /srv/tls/cert.pem --tls-key /srv/tls/key.pem
```

## Keys

`--keys` is a directory containing one subdirectory, `release`, with two files:

- `key.pem`, the private key, encrypted. Each request contains the PIN that
  decrypts it. The server doesn't store the PIN.
- `public.pem`, the public key.

The server doesn't start without `release` or with another subdirectory. Only
the user running the server should be able to read the key files.

airfrog-site's `commissioning/release-keys.js` contains the public halves of the
release key and the backup key. The owner keeps the backup key's private half
away from the server. If the release key is lost, the backup key goes into
`release` and becomes the release key. A new backup key is then made, both
public halves go into `release-keys.js`, and the next firmware is released with
them.

### Creating the key

Create the key on the machine running the server so the private key is never
written to disk unencrypted.

- Use a long random passphrase as the PIN. Anyone with a copy of `key.pem` can
  try PINs offline.
- Don't store the PIN on the machine running the server.

In the directory containing `keys`:

1. Create the key directory:

   ```sh
   mkdir -m 700 keys/release
   ```

2. Generate the private key. openssl prompts for the PIN twice:

   ```sh
   openssl genpkey -algorithm ed25519 | openssl pkcs8 -topk8 -scrypt -out keys/release/key.pem
   ```

3. Write the public key. openssl prompts for the PIN:

   ```sh
   openssl pkey -in keys/release/key.pem -pubout -out keys/release/public.pem
   ```

4. Print the public key in hex:

   ```sh
   openssl pkey -pubin -in keys/release/public.pem -outform DER | tail -c 32 | od -An -tx1 | tr -d ' \n'
   ```

## Interface

The release key is at `https://HOST:PORT/v1/release`:

- `GET /v1/release/public-key` returns the 32-byte Ed25519 public key.
- `POST /v1/release/sign-manifest` signs a manifest of up to 1MB.
- `POST /v1/release/sign-firmware` signs an Airfrog firmware image of up to
  4MB.
- `POST /v1/release/sign-extension` signs an extension image of up to 4MB.

The body of a `sign-` request is the whole file. The response is a
[signature file](#signature-files) of the body's exact bytes. The client sends
the PIN in `Authorization: Bearer PIN`.

### Manifests

A `sign-manifest` body is UTF-8 JSON. Its `type` field is the manifest type:

| `type` | Manifest |
| --- | --- |
| `airfrog` | Airfrog manifest |
| `ui` | UI manifest |
| `firmware` | Firmware manifest |
| `support-firmware` | Support firmware manifest |
| `cli` | CLI manifest |
| `extensions` | Extensions manifest |

Every manifest:

- fails with 400 on an unknown field or a repeated key
- has `version` 1, the schema version
- has URLs that start with `https://` and have a host
- has `min_home_page`, `flash_size` and each `size` as positive integers

The signature covers the exact bytes sent, so the published manifest must be
those bytes.

An Airfrog manifest:

```json
{
  "type": "airfrog",
  "version": 1,
  "ui_manifest": { "url": "https://images.airfrog.org/ui/manifest.json", "key": "<64 lowercase hex digits>" },
  "firmware_manifest": { "url": "https://images.airfrog.org/firmware/manifest.json", "key": "<64 lowercase hex digits>" },
  "support_firmware_manifest": { "url": "https://images.airfrog.org/support-firmware/manifest.json", "key": "<64 lowercase hex digits>" },
  "cli_manifest": { "url": "https://images.airfrog.org/cli/manifest.json", "key": "<64 lowercase hex digits>" },
  "extensions_manifest": { "url": "https://extensions.airfrog.org/manifest.json", "key": "<64 lowercase hex digits>" },
  "js_library": "https://images.airfrog.org/js/",
  "full_access_websites": ["https://airfrog.org"]
}
```

- Every field is required except each `key`.
- Each `_manifest` field is another manifest's `url` and, optionally, the
  Ed25519 public `key` that signs it.
- `js_library` is the URL of the directory containing the published versions
  of the client library. It ends in `/`.
- `full_access_websites` is the websites whose extension UIs have full access.
  Each is `http://` or `https://`, a lowercase host and an optional port,
  without a path, and appears once. The list can be empty.

A UI manifest:

```json
{
  "type": "ui",
  "version": 1,
  "ui_version": "0.3.0",
  "min_home_page": 1,
  "entry": "https://images.airfrog.org/ui/v0.3.0/ui.js",
  "files": {
    "https://images.airfrog.org/ui/v0.3.0/ui.js": { "size": 81234, "sha256": "<64 lowercase hex digits>" },
    "https://wasm.onerom.org/releases/v0.6.2/pkg/onerom_wasm_bg.wasm": { "size": 2412345, "sha256": "<64 lowercase hex digits>" }
  }
}
```

- Every field is required.
- `ui_version` isn't empty.
- `entry` is one of the `files`.
- `files` isn't empty.

A firmware manifest:

```json
{
  "type": "firmware",
  "version": 1,
  "latest": { "airfrog-mini": "0.2.1" },
  "firmware": {
    "airfrog-mini": [
      {
        "version": "0.2.1",
        "commit": "1a2b3c4d",
        "notes": "<release notes URL>",
        "image": { "url": "https://images.airfrog.org/firmware/airfrog-mini/v0.2.1/airfrog-mini.bin", "size": 1012345, "sha256": "<64 lowercase hex digits>" },
        "setup": { "url": "https://images.airfrog.org/firmware/airfrog-mini/v0.2.1/setup.js", "size": 69000, "sha256": "<64 lowercase hex digits>" },
        "flash_size": 4194304,
        "files": [
          { "offset": 0, "url": "https://images.airfrog.org/firmware/airfrog-mini/v0.2.1/airfrog-mini.factory/bootloader.bin", "size": 20000, "sha256": "<64 lowercase hex digits>" },
          { "offset": 327680, "url": "https://images.airfrog.org/firmware/airfrog-mini/v0.2.1/airfrog-mini.factory/airfrog-mini.bin", "size": 1012345, "sha256": "<64 lowercase hex digits>" }
        ]
      }
    ]
  }
}
```

- `notes`, the release notes URL, is optional. Every other field is required.
- Each key of `firmware` is `airfrog-MODEL`, where MODEL is a released model's
  key in airfrog-site's `schema.toml`. Its value is that firmware's releases,
  at least one, highest version first, each version different.
- `latest` maps any of the firmware to its latest version, which is one of its
  releases. It can be empty.
- `version` is `MAJOR.MINOR.PATCH` in decimal without leading zeros. 0.10.0 is
  higher than 0.9.0.
- `commit` is the git commit of the build, 4 to 40 lowercase hex digits.
- `image` is the OTA image, a [signed file](#firmware-and-extension-images).
- `setup` is the Airfrog internal JS setup module served by the release's
  firmware.
- One of `files` has the same `size` and `sha256` as `image`.
- Each of `files` is written to flash at its `offset`, a multiple of 4096. The
  files don't overlap and end within `flash_size`.

A support firmware manifest, for firmware that runs on boards other than
Airfrog:

```json
{
  "type": "support-firmware",
  "version": 1,
  "latest": { "onerom-airfrog-recovery": "0.1.0" },
  "firmware": {
    "onerom-airfrog-recovery": [
      {
        "version": "0.1.0",
        "commit": "1a2b3c4d",
        "image": { "url": "https://images.airfrog.org/support-firmware/onerom-airfrog-recovery/v0.1.0/onerom-airfrog-recovery.bin", "size": 10476, "sha256": "<64 lowercase hex digits>" }
      }
    ],
    "pico-airfrog-serial-adapter": [
      {
        "version": "0.1.0",
        "commit": "1a2b3c4d",
        "image": { "url": "https://images.airfrog.org/support-firmware/pico-airfrog-serial-adapter/v0.1.0/pico-airfrog-serial-adapter.uf2", "size": 61440, "sha256": "<64 lowercase hex digits>" }
      }
    ]
  }
}
```

- The rules are the firmware manifest's, without `setup`, `flash_size` and
  `files`.
- The keys of `firmware` are any of `onerom-airfrog-recovery`,
  `onerom-airfrog-serial-recovery` and `pico-airfrog-serial-adapter`.
- `image` is the firmware.

A CLI manifest:

```json
{
  "type": "cli",
  "version": 1,
  "latest": {
    "x86_64-pc-windows-msvc": "0.2.0"
  },
  "releases": [
    {
      "version": "0.2.0",
      "platforms": [
        { "target": "x86_64-pc-windows-msvc", "url": "https://github.com/piersfinlayson/airfrog-v2/releases/download/cli-v0.2.0/airfrog-cli-0.2.0-windows-x86_64.zip", "size": 4183040, "sha256": "<64 lowercase hex digits>" }
      ]
    }
  ]
}
```

- Every field is required.
- `releases` follows the firmware manifest's rules for versions and order.
- Each release has at least one of `platforms`, each with a different `target`.
- `target` is a Rust target, or `universal-apple-darwin` for macOS.
- `latest` maps any of the targets to its latest version, which is a release
  with that target. It can be empty.

An extensions manifest, the signed list of the Airfrog Extension Repository:

```json
{
  "type": "extensions",
  "version": 1,
  "extensions": {
    "one-rom": {
      "depublished": false,
      "versions": [
        {
          "metadata": { "name": "one-rom", "version": "0.1.0", "ui": "https://onerom.org/airfrog/extensions/one-rom/0.1.0/", "...": "..." },
          "images": [
            { "model": 0, "wamr": "0.0.0", "url": "https://extensions.airfrog.org/one-rom/0.1.0/wamr-0.0.0/model-0.bin", "size": 812, "sha256": "<64 lowercase hex digits>" }
          ]
        }
      ]
    }
  }
}
```

- Every field outside `metadata` is required.
- `extensions` can be empty. Each key is an extension name, 1 to 32 lowercase
  letters, digits and hyphens without a hyphen at either end.
- `versions` is at least one version, highest first, each different.
- `metadata` is the extension's `extension-meta.json`. Only these fields are
  checked:
  - `name` is required and is the extension's key.
  - `version` is required and is a semantic version. 1.0.0-rc.1 is lower than
    1.0.0.
  - `ui`, if present, is an `https://` URL.
  - `build_output` and `ui` aren't null.
- Each image is a [signed file](#firmware-and-extension-images).
- An extension without `build_output` has one image, with `model` 0 and `wamr`
  0.0.0. An extension with `build_output` has no image with `model` 0 or
  `wamr` 0.0.0.
- `wamr` is `MAJOR.MINOR.PATCH`, each 0 to 255. No two images of a version have
  the same `model` and `wamr`.

### Firmware and extension images

A `sign-firmware` body is an Airfrog firmware image, the application binary
ESP-IDF builds:

- It is one ESP-IDF image and nothing else. Its length comes from its segment
  headers, as in ESP-IDF.
- The project in its app description is `airfrog`.
- The model number at airfrog-site's `IMAGE_MODEL_OFFSET` is a model in
  airfrog-site's `schema.toml`.

A `sign-extension` body is an extension image
(`docs/websocket-protocol.md`, "Extensions"):

- It starts `AFXI`.
- Its name is 1 to 32 lowercase letters, digits and hyphens without a hyphen at
  either end.
- Its model is 0 or a model in `schema.toml`. Model 0 and WAMR 0.0.0 mean an
  image without a module.
- Its metadata is at most 2,048 bytes.
- It ends with the last of its name, metadata and module.

The release scripts publish each image as a signed file: the image, 0 to 3 zero
bytes to a 4-byte boundary, `AFSG`, then the 74 bytes of the signature file's
second line, decoded. Airfrog checks the signature during install.

### Signature files

A signature file is in minisign's format, with minisign's legacy Ed25519
signature of the body's bytes. A manifest's signature file is published beside
it, named after it with `.minisig` added, for example `manifest.json.minisig`.

```
untrusted comment: signature from the Airfrog signing server
<base64 of "Ed", the key ID and the 64-byte signature>
trusted comment: timestamp:<seconds since 1970>	file:<kind>
<base64 of the 64-byte signature of the signature and the trusted comment>
```

- The key ID is the first 8 bytes of the public key.
- The trusted comment's fields are separated by a tab. `<kind>` is `manifest`,
  `firmware` or `extension`. It isn't read.

### Errors

An error response has a one-line text body:

| Status | Cause |
| --- | --- |
| 400 | The body isn't a valid file of the request's kind. |
| 401 | The PIN is missing or incorrect. |
| 404 | The key or path doesn't exist. |
| 405 | The method isn't valid for the path. |
| 413 | The body exceeds 1MB for a manifest, or 4MB for an image. |
| 500 | `key.pem` and `public.pem` don't match. |
| 500 | The server failed. |
