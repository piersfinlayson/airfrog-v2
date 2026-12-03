# airfrog-signing-server

Signs Airfrog manifests, firmware images and extension images with the release
key.

## Building

In `airfrog-v2/rust`:

```sh
cargo build --release -p airfrog-signing-server
```

## Running

```sh
airfrog-signing-server --keys keys --tls-cert cert.pem --tls-key key.pem
```

- `--tls-cert` is the certificate chain and `--tls-key` the private key.
- The server listens on `0.0.0.0:8444` by default.
- It logs to stderr at `info` level by default.

### Docker

In `airfrog-v2/rust`:

```sh
context=$(mktemp -d)
rsync -a --exclude target ./ "$context"
docker build -f "$context/airfrog-signing-server/Dockerfile" \
    -t airfrog-signing-server "$context"
```

The container runs as user 10001, which must have permission to read the keys and the
TLS files:

```sh
docker run -d --restart unless-stopped --name airfrog-signing-server -p 8444:8444 \
    -v "$PWD/keys:/srv/keys:ro" -v "$PWD/tls:/srv/tls:ro" \
    airfrog-signing-server --keys /srv/keys \
    --tls-cert /srv/tls/cert.pem --tls-key /srv/tls/key.pem
```

## Keys

`--keys` is a directory containing one subdirectory, `release`, which contains:

- `key.pem`, the private key, encrypted.
- `public.pem`, the public key.

`key.pem` is only decrypted using the PIN provided by a signing request.

Only the user running the server should have permission to read the key files.

The public keys of the release key and a backup key are in airfrog-site's
`commissioning/release-keys.js`, release key first, and are built into the
firmware. A signature from either key is valid.

Store the backup key's `key.pem` and `public.pem` away from the server. If the
release key is lost:

1. Copy the backup key's files to `keys/release`.
2. Create a new backup key.
3. In `release-keys.js`, put the old backup key first, then the new one.
4. Release new firmware.

### Creating the key

In the directory containing `keys`:

```sh
mkdir -m 700 keys/release
openssl genpkey -algorithm ed25519 | openssl pkcs8 -topk8 -scrypt -out keys/release/key.pem
openssl pkey -in keys/release/key.pem -pubout -out keys/release/public.pem
```

openssl prompts for a PIN, which encrypts `key.pem`. Use a long random
passphrase. Don't store the PIN on the server.

Display the public key in hex, for `release-keys.js`:

```sh
openssl pkey -pubin -in keys/release/public.pem -outform DER | tail -c 32 | od -An -tx1 | tr -d ' \n'
```

## Interface

- `GET /v1/release/public-key` returns the Ed25519 public key.
- `POST /v1/release/sign-manifest` signs a manifest.
- `POST /v1/release/sign-firmware` signs an Airfrog firmware image.
- `POST /v1/release/sign-extension` signs an extension image.

The request body is the file to sign and the PIN is in
`Authorization: Bearer PIN`. The response is a signature file in minisign's
format, with minisign's legacy Ed25519 signature.
