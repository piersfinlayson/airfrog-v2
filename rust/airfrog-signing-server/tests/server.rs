// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! Tests for the signing server.
//!
//! The tests generate their keys when they run. The release key is an
//! Ed25519 key encrypted with `PIN`. The TLS certificate is self-signed for
//! 127.0.0.1.

use std::fs;
use std::path::Path;
use std::sync::{Arc, OnceLock};

use airfrog_signing_server::http::{Server, serve};
use airfrog_signing_server::keys::{self, KeyName};
use airfrog_signing_server::minisign;
use airfrog_signing_server::tls;
use base64ct::{Base64, Encoding};
use ed25519_dalek::{Signature, SigningKey, VerifyingKey};
use http_body_util::{BodyExt, Full};
use hyper::body::Bytes;
use hyper::header::AUTHORIZATION;
use hyper::{Method, Request, StatusCode};
use pkcs8::der::pem::PemLabel;
use pkcs8::{
    DecodePublicKey, EncodePrivateKey, EncodePublicKey, EncryptedPrivateKeyInfoRef, LineEnding,
    PrivateKeyInfoRef,
};
use serde_json::{Value, json};
use tempfile::TempDir;
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::{TcpListener, TcpStream};
use tokio_rustls::TlsConnector;
use tokio_rustls::rustls::crypto::ring;
use tokio_rustls::rustls::pki_types::pem::PemObject;
use tokio_rustls::rustls::pki_types::{CertificateDer, ServerName};
use tokio_rustls::rustls::{ClientConfig, RootCertStore};

const PIN: &str = "test PIN";

/// The UI manifest's file that isn't its entry.
const WASM: &str = "https://wasm.example.com/v0.6.2/pkg/onerom_wasm_bg.wasm";

const SHA256: &str = "9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08";

const RELEASE: &str = "https://example.com/airfrog-mini/v0.2.1";

/// A UI manifest.
fn ui_manifest() -> String {
    format!(
        r#"{{
  "type": "ui",
  "version": 1,
  "ui_version": "0.3.0",
  "min_home_page": 1,
  "entry": "https://example.com/ui/v0.3.0/ui.js",
  "files": {{
    "https://example.com/ui/v0.3.0/ui.js": {{ "size": 81234, "sha256": "{SHA256}" }},
    "{WASM}": {{ "size": 2412345, "sha256": "{SHA256}" }}
  }}
}}
"#
    )
}

/// An Airfrog manifest.
fn airfrog_manifest() -> String {
    format!(
        r#"{{
  "type": "airfrog",
  "version": 1,
  "ui_manifest": {{ "url": "https://example.com/ui/manifest.json", "key": "{KEY}" }},
  "firmware_manifest": {{ "url": "https://example.com/firmware/manifest.json", "key": "{KEY}" }},
  "support_firmware_manifest": {{ "url": "https://example.com/support-firmware/manifest.json", "key": "{KEY}" }},
  "cli_manifest": {{ "url": "https://example.com/cli/manifest.json", "key": "{KEY}" }},
  "extensions_manifest": {{ "url": "https://example.com/extensions/manifest.json", "key": "{KEY}" }},
  "js_library": "https://example.com/js/",
  "full_access_websites": ["https://airfrog.org"]
}}
"#
    )
}

/// A key in a manifest: 64 lowercase hex digits.
const KEY: &str = "c44615e017975c65c1248565a67a4918e315aeab4fc0a67189b0f04692c6f85d";

/// An extensions manifest with a module-less extension at versions 1.0.0 and
/// 0.9.0.
fn extensions_manifest() -> String {
    format!(
        r#"{{
  "type": "extensions",
  "version": 1,
  "extensions": {{
    "hello": {{
      "depublished": false,
      "versions": [
        {{
          "metadata": {{ "name": "hello", "display_name": "Hello", "version": "1.0.0", "ui": "https://example.com/hello/" }},
          "images": [
            {{ "model": 0, "wamr": "0.0.0", "url": "https://example.com/hello/1.0.0/wamr-0.0.0/model-0.bin", "size": 812, "sha256": "{SHA256}" }}
          ]
        }},
        {{
          "metadata": {{ "name": "hello", "display_name": "Hello", "version": "0.9.0", "ui": "https://example.com/hello/" }},
          "images": [
            {{ "model": 0, "wamr": "0.0.0", "url": "https://example.com/hello/0.9.0/wamr-0.0.0/model-0.bin", "size": 811, "sha256": "{SHA256}" }}
          ]
        }}
      ]
    }}
  }}
}}
"#
    )
}

/// Checks `file` is a minisign signature file of manifest `body` by the
/// release key, as [`check_signature`] checks it.
fn check_signature_file(body: &str, file: &[u8]) {
    check_signature(body.as_bytes(), file, "manifest");
}

/// Checks `file` is a minisign signature file of `body` by the release key,
/// with a legacy signature, the key's ID, `file:` and `kind` in the trusted
/// comment and a valid global signature.
fn check_signature(body: &[u8], file: &[u8], kind: &str) {
    let text = std::str::from_utf8(file).unwrap();
    let lines: Vec<&str> = text.split('\n').collect();
    assert_eq!(lines.len(), 5, "{text}");
    assert_eq!(
        lines[0],
        format!("untrusted comment: {}", minisign::UNTRUSTED_COMMENT)
    );
    assert_eq!(lines[4], "");
    let key = public_key(KeyName::Release);
    let signed = Base64::decode_vec(lines[1]).unwrap();
    assert_eq!(signed.len(), 74);
    assert_eq!(&signed[..2], b"Ed");
    assert_eq!(&signed[2..10], &key.as_bytes()[..8]);
    let signature: [u8; 64] = signed[10..].try_into().unwrap();
    key.verify_strict(body, &Signature::from_bytes(&signature))
        .unwrap();
    let trusted = lines[2].strip_prefix("trusted comment: ").unwrap();
    let (timestamp, file) = trusted.split_once('\t').unwrap();
    assert!(
        timestamp
            .strip_prefix("timestamp:")
            .is_some_and(|t| t.parse::<u64>().is_ok()),
        "{trusted}"
    );
    assert_eq!(file, format!("file:{kind}"));
    let global: [u8; 64] = Base64::decode_vec(lines[3]).unwrap().try_into().unwrap();
    key.verify_strict(
        &minisign::global_message(&signature, trusted),
        &Signature::from_bytes(&global),
    )
    .unwrap();
}

/// A firmware manifest with Airfrog firmware releases 0.2.1 and 0.2.0, the
/// latest.
fn firmware_manifest() -> String {
    format!(
        r#"{{
  "type": "firmware",
  "version": 1,
  "latest": {{ "airfrog-mini": "0.2.0" }},
  "firmware": {{
    "airfrog-mini": [
      {{
        "version": "0.2.1",
        "commit": "1a2b3c4d",
        "image": {{ "url": "{RELEASE}/airfrog-mini.bin", "size": 1012345, "sha256": "{SHA256}" }},
        "setup": {{ "url": "{RELEASE}/setup.js", "size": 69000, "sha256": "{SHA256}" }},
        "flash_size": 4194304,
        "files": [
          {{ "offset": 0, "url": "{RELEASE}/airfrog-mini.factory/bootloader.bin", "size": 20000, "sha256": "{SHA256}" }},
          {{ "offset": 32768, "url": "{RELEASE}/airfrog-mini.factory/partition-table.bin", "size": 3072, "sha256": "{SHA256}" }},
          {{ "offset": 65536, "url": "{RELEASE}/airfrog-mini.factory/airfrog-mini.bin", "size": 1012345, "sha256": "{SHA256}" }}
        ]
      }},
      {{
        "version": "0.2.0",
        "commit": "5e6f7a8b",
        "image": {{ "url": "https://example.com/airfrog-mini/v0.2.0/airfrog-mini.bin", "size": 1000000, "sha256": "{SHA256}" }},
        "setup": {{ "url": "https://example.com/airfrog-mini/v0.2.0/setup.js", "size": 68000, "sha256": "{SHA256}" }},
        "flash_size": 4194304,
        "files": [
          {{ "offset": 65536, "url": "https://example.com/airfrog-mini/v0.2.0/airfrog-mini.factory/airfrog-mini.bin", "size": 1000000, "sha256": "{SHA256}" }}
        ]
      }}
    ]
  }}
}}
"#
    )
}

/// A support firmware manifest with a release of each firmware, one of which
/// doesn't have a latest release.
fn support_firmware_manifest() -> String {
    format!(
        r#"{{
  "type": "support-firmware",
  "version": 1,
  "latest": {{ "onerom-airfrog-recovery": "0.1.0", "pico-airfrog-serial-adapter": "0.3.0" }},
  "firmware": {{
    "onerom-airfrog-recovery": [
      {{
        "version": "0.1.0",
        "commit": "9c0d1e2f",
        "image": {{ "url": "https://example.com/onerom-airfrog-recovery/v0.1.0/onerom-airfrog-recovery.bin", "size": 10476, "sha256": "{SHA256}" }}
      }}
    ],
    "onerom-airfrog-serial-recovery": [
      {{
        "version": "0.1.0",
        "commit": "9c0d1e2f",
        "image": {{ "url": "https://example.com/onerom-airfrog-serial-recovery/v0.1.0/onerom-airfrog-serial-recovery.bin", "size": 19900, "sha256": "{SHA256}" }}
      }}
    ],
    "pico-airfrog-serial-adapter": [
      {{
        "version": "0.3.0",
        "commit": "9c0d1e2f",
        "image": {{ "url": "https://example.com/pico-airfrog-serial-adapter/v0.3.0/pico-airfrog-serial-adapter.uf2", "size": 61440, "sha256": "{SHA256}" }}
      }}
    ]
  }}
}}
"#
    )
}

/// A CLI manifest with releases 0.3.0 and 0.2.0, whose latest release for
/// Windows is 0.2.0 and for Linux 0.3.0.
fn cli_manifest() -> String {
    let platform = |target: &str, version: &str| {
        format!(
            r#"{{ "target": "{target}", "url": "https://example.com/{version}/{target}.zip", "size": 4183040, "sha256": "{SHA256}" }}"#
        )
    };
    let windows = "x86_64-pc-windows-msvc";
    let linux = "armv7-unknown-linux-gnueabihf";
    format!(
        r#"{{
  "type": "cli",
  "version": 1,
  "latest": {{ "{windows}": "0.2.0", "{linux}": "0.3.0" }},
  "releases": [
    {{ "version": "0.3.0", "platforms": [{}, {}] }},
    {{ "version": "0.2.0", "platforms": [{}] }}
  ]
}}
"#,
        platform(windows, "0.3.0"),
        platform(linux, "0.3.0"),
        platform(windows, "0.2.0"),
    )
}

/// `body` changed by `change`.
fn changed(body: &str, change: impl FnOnce(&mut Value)) -> String {
    let mut value: Value = serde_json::from_str(body).unwrap();
    change(&mut value);
    value.to_string()
}

/// `body` with `value` at JSON pointer `pointer`. An object's key is added
/// if it doesn't exist.
fn with(body: &str, pointer: &str, value: Value) -> String {
    let (parent, key) = pointer.rsplit_once('/').unwrap();
    changed(body, |v| match v.pointer_mut(parent).unwrap() {
        Value::Object(map) => {
            map.insert(key.into(), value);
        }
        Value::Array(array) => array[key.parse::<usize>().unwrap()] = value,
        _ => panic!("{pointer}"),
    })
}

/// `value` with `key` set to `new`.
fn with_value(mut value: Value, key: &str, new: Value) -> Value {
    value[key] = new;
    value
}

/// `body` with `value` added to the end of the array at JSON pointer
/// `pointer`.
fn pushed(body: &str, pointer: &str, value: Value) -> String {
    changed(body, |v| {
        v.pointer_mut(pointer)
            .unwrap()
            .as_array_mut()
            .unwrap()
            .push(value)
    })
}

/// `body` without the value at JSON pointer `pointer`.
fn without(body: &str, pointer: &str) -> String {
    let (parent, key) = pointer.rsplit_once('/').unwrap();
    changed(body, |v| {
        let parent = v.pointer_mut(parent).unwrap();
        match parent {
            Value::Object(map) => {
                map.remove(key).unwrap();
            }
            Value::Array(array) => {
                array.remove(key.parse().unwrap());
            }
            _ => panic!("{pointer}"),
        }
    })
}

/// The release key as `PIN`-encrypted PKCS#8 and its public key, both PEM.
fn release_key() -> &'static (String, String) {
    static KEY: OnceLock<(String, String)> = OnceLock::new();
    KEY.get_or_init(|| {
        let mut seed = [0u8; 32];
        getrandom::fill(&mut seed).unwrap();
        let key = SigningKey::from_bytes(&seed);
        let der = key.to_pkcs8_der().unwrap();
        let private = PrivateKeyInfoRef::try_from(der.as_bytes())
            .unwrap()
            .encrypt(PIN)
            .unwrap()
            .to_pem(EncryptedPrivateKeyInfoRef::PEM_LABEL, LineEnding::LF)
            .unwrap();
        let public = key
            .verifying_key()
            .to_public_key_pem(LineEnding::LF)
            .unwrap();
        (private.to_string(), public)
    })
}

fn public_key(_name: KeyName) -> VerifyingKey {
    VerifyingKey::from_public_key_pem(&release_key().1).unwrap()
}

/// Writes key `name`'s files into `keys/name`.
fn add_key(keys: &Path, name: KeyName) {
    let dir = keys.join(name.as_str());
    fs::create_dir_all(&dir).unwrap();
    fs::write(dir.join("key.pem"), &release_key().0).unwrap();
    fs::write(dir.join("public.pem"), &release_key().1).unwrap();
}

/// A server. Its keys are in `dir`.
struct Setup {
    _dir: TempDir,
    server: Server,
}

impl Setup {
    /// A server with the release key.
    fn new() -> Self {
        let dir = TempDir::new().unwrap();
        add_key(&dir.path().join("keys"), KeyName::Release);
        let server = Server::new(keys::load(&dir.path().join("keys")).unwrap());
        Self { _dir: dir, server }
    }

    async fn send(
        &self,
        method: Method,
        path: &str,
        authorization: Option<&str>,
        body: impl AsRef<[u8]>,
    ) -> (StatusCode, Vec<u8>) {
        let mut request = Request::builder().method(method).uri(path);
        if let Some(authorization) = authorization {
            request = request.header(AUTHORIZATION, authorization);
        }
        let request = request
            .body(Full::new(Bytes::from(body.as_ref().to_vec())))
            .unwrap();
        let response = self
            .server
            .handle(request, "127.0.0.1:1".parse().unwrap())
            .await;
        let status = response.status();
        let body = response.into_body().collect().await.unwrap().to_bytes();
        (status, body.to_vec())
    }

    /// Requests key `name`'s signature of manifest `body` with the correct
    /// PIN.
    async fn sign(&self, name: KeyName, body: &str) -> (StatusCode, Vec<u8>) {
        self.sign_file(name, "manifest", body.as_bytes()).await
    }

    /// Requests key `name`'s signature of `body`, a file of `kind`, with the
    /// correct PIN.
    async fn sign_file(&self, name: KeyName, kind: &str, body: &[u8]) -> (StatusCode, Vec<u8>) {
        self.send(
            Method::POST,
            &format!("/v1/{name}/sign-{kind}"),
            Some(&format!("Bearer {PIN}")),
            body,
        )
        .await
    }

    /// Signs manifest `body` and checks it succeeds.
    async fn sign_manifest(&self, body: &str) -> Vec<u8> {
        let (status, response) = self.sign(KeyName::Release, body).await;
        assert_eq!(
            status,
            StatusCode::OK,
            "{}",
            String::from_utf8_lossy(&response)
        );
        response
    }

    /// Checks each of `bodies` fails with 400.
    async fn check_bad(&self, good: &str, bodies: &[String]) {
        for body in bodies {
            assert_ne!(body, good);
            let (status, response) = self.sign(KeyName::Release, body).await;
            assert_eq!(
                status,
                StatusCode::BAD_REQUEST,
                "{body}: {}",
                String::from_utf8_lossy(&response)
            );
        }
    }
}

// ---------------------------------------------------------------------------
// Keys
// ---------------------------------------------------------------------------

/// The manifest key's directory, from before the release key signed
/// everything, fails like any other.
#[test]
fn a_directory_whose_name_isnt_a_key_is_refused() {
    for name in ["manifest", "extension", "other"] {
        let dir = TempDir::new().unwrap();
        add_key(dir.path(), KeyName::Release);
        fs::rename(dir.path().join("release"), dir.path().join(name)).unwrap();
        add_key(dir.path(), KeyName::Release);
        assert!(
            matches!(keys::load(dir.path()), Err(keys::Error::BadId { .. })),
            "{name}"
        );
    }
}

#[test]
fn the_release_key_must_exist() {
    let dir = TempDir::new().unwrap();
    assert!(matches!(
        keys::load(dir.path()),
        Err(keys::Error::NoKeys { .. })
    ));
}

// ---------------------------------------------------------------------------
// The HTTP interface
// ---------------------------------------------------------------------------

#[tokio::test]
async fn each_public_key_is_its_32_bytes() {
    let setup = Setup::new();
    for name in KeyName::ALL {
        let (status, body) = setup
            .send(Method::GET, &format!("/v1/{name}/public-key"), None, "")
            .await;
        assert_eq!(status, StatusCode::OK, "{name}");
        assert_eq!(body, public_key(name).as_bytes(), "{name}");
    }
}

#[tokio::test]
async fn an_unknown_key_or_path_is_not_found() {
    let setup = Setup::new();
    for path in [
        "/v1/other/public-key",
        "/v1/manifest/public-key",
        "/v1/manifest/sign",
        "/v1/Release/public-key",
        "/v1/1/public-key",
        "/v2/release/public-key",
        "/v1/release/other",
        "/v1/release/sign",
        "/v1/release/sign-",
        "/v1/release/sign-ui",
        "/v1/release/public-key/",
        "/release/public-key",
        "/",
    ] {
        let (status, _) = setup.send(Method::GET, path, None, "").await;
        assert_eq!(status, StatusCode::NOT_FOUND, "{path}");
    }
}

#[tokio::test]
async fn a_wrong_method_is_refused() {
    let setup = Setup::new();
    let (status, _) = setup
        .send(Method::POST, "/v1/release/public-key", None, "")
        .await;
    assert_eq!(status, StatusCode::METHOD_NOT_ALLOWED);
    for kind in ["manifest", "firmware", "extension"] {
        let path = format!("/v1/release/sign-{kind}");
        let (status, _) = setup.send(Method::GET, &path, None, "").await;
        assert_eq!(status, StatusCode::METHOD_NOT_ALLOWED, "{path}");
    }
}

/// The signature covers the body's exact bytes.
#[tokio::test]
async fn each_manifest_type_is_signed() {
    for body in [
        airfrog_manifest(),
        ui_manifest(),
        firmware_manifest(),
        support_firmware_manifest(),
        cli_manifest(),
        extensions_manifest(),
    ] {
        let setup = Setup::new();
        check_signature_file(&body, &setup.sign_manifest(&body).await);
    }
}

/// The server stores nothing, so the same manifest, or one with an older
/// release, is signed after another.
#[tokio::test]
async fn a_manifest_is_signed_again() {
    let setup = Setup::new();
    let good = firmware_manifest();
    for body in [
        good.clone(),
        good.clone(),
        without(&good, "/firmware/airfrog-mini/0"),
        good,
    ] {
        check_signature_file(&body, &setup.sign_manifest(&body).await);
    }
}

/// A manifest's version is its schema's.
#[tokio::test]
async fn a_version_other_than_the_schemas_is_refused() {
    let setup = Setup::new();
    for good in [
        airfrog_manifest(),
        ui_manifest(),
        firmware_manifest(),
        support_firmware_manifest(),
        cli_manifest(),
        extensions_manifest(),
    ] {
        for version in [0, 2] {
            let body = with(&good, "/version", json!(version));
            let (status, response) = setup.sign(KeyName::Release, &body).await;
            assert_eq!(status, StatusCode::BAD_REQUEST, "{body}");
            assert_eq!(String::from_utf8_lossy(&response), "version isn't 1\n");
        }
        setup.check_bad(&good, &[without(&good, "/version")]).await;
    }
}

#[tokio::test]
async fn a_missing_or_wrong_pin_is_refused() {
    let setup = Setup::new();
    for authorization in [
        None,
        Some("Bearer not the PIN".to_owned()),
        Some(format!("Basic {PIN}")),
        Some("Bearer ".to_owned()),
    ] {
        let (status, _) = setup
            .send(
                Method::POST,
                "/v1/release/sign-manifest",
                authorization.as_deref(),
                ui_manifest(),
            )
            .await;
        assert_eq!(status, StatusCode::UNAUTHORIZED, "{authorization:?}");
    }
}

#[tokio::test]
async fn a_manifest_without_a_known_type_is_refused() {
    let setup = Setup::new();
    let ui = ui_manifest();
    let firmware = firmware_manifest();
    let bodies = [
        "not JSON".to_owned(),
        without(&ui, "/type"),
        without(&firmware, "/type"),
        with(&ui, "/type", json!("app")),
        with(&ui, "/type", json!("UI")),
        with(&ui, "/type", json!(1)),
        ui.replace(r#""type": "ui","#, r#""type": "ui", "type": "ui","#),
        // Each type's fields under another type.
        with(&ui, "/type", json!("firmware")),
        with(&firmware, "/type", json!("ui")),
        with(&ui, "/type", json!("airfrog")),
        with(&airfrog_manifest(), "/type", json!("ui")),
        with(&ui, "/type", json!("extensions")),
        with(&extensions_manifest(), "/type", json!("firmware")),
        with(&cli_manifest(), "/type", json!("firmware")),
        with(&firmware, "/type", json!("support-firmware")),
        with(&support_firmware_manifest(), "/type", json!("firmware")),
        with(&ui, "/type", json!("support_firmware")),
    ];
    setup.check_bad(&ui, &bodies).await;
}

/// Each bad Airfrog manifest is the valid one with one change.
#[tokio::test]
async fn a_malformed_airfrog_manifest_is_refused() {
    let setup = Setup::new();
    let good = airfrog_manifest();
    let mut bodies = vec![
        with(&good, "/extra", json!(1)),
        with(&good, "/ui_manifest/extra", json!(1)),
        with(
            &good,
            "/ui_manifest/url",
            json!("http://example.com/ui/manifest.json"),
        ),
        with(
            &good,
            "/firmware_manifest/url",
            json!("example.com/firmware/manifest.json"),
        ),
        with(
            &good,
            "/support_firmware_manifest/url",
            json!("http://example.com/support-firmware/manifest.json"),
        ),
        with(
            &good,
            "/cli_manifest/url",
            json!("http://example.com/cli/manifest.json"),
        ),
        with(
            &good,
            "/extensions_manifest/url",
            json!("http://example.com/extensions/manifest.json"),
        ),
        with(
            &good,
            "/ui_manifest",
            json!("https://example.com/ui/manifest.json"),
        ),
        with(&good, "/firmware_manifest/key", json!(KEY.to_uppercase())),
        with(&good, "/cli_manifest/key", json!(&KEY[1..])),
        with(&good, "/cli_manifest/key", Value::Null),
        with(&good, "/js_library", json!("http://example.com/js/")),
        with(&good, "/js_library", json!("https://example.com/js")),
        with(&good, "/full_access_websites", json!("https://airfrog.org")),
    ];
    for website in [
        "https://airfrog.org/",
        "https://airfrog.org/ui",
        "https://Airfrog.org",
        "airfrog.org",
        "ftp://airfrog.org",
        "https://user@airfrog.org",
        "https://airfrog.org?x",
        "https://",
    ] {
        bodies.push(with(&good, "/full_access_websites/0", json!(website)));
    }
    bodies.push(pushed(
        &good,
        "/full_access_websites",
        json!("https://airfrog.org"),
    ));
    for field in [
        "version",
        "ui_manifest",
        "firmware_manifest",
        "support_firmware_manifest",
        "cli_manifest",
        "extensions_manifest",
        "js_library",
        "full_access_websites",
        "ui_manifest/url",
    ] {
        bodies.push(without(&good, &format!("/{field}")));
    }
    setup.check_bad(&good, &bodies).await;
}

/// Each bad UI manifest is the valid one with one change.
#[tokio::test]
async fn a_malformed_ui_manifest_is_refused() {
    let setup = Setup::new();
    let good = ui_manifest();
    let wasm = format!(r#"    "{WASM}": {{ "size": 2412345, "sha256": "{SHA256}" }}"#);
    let mut bodies = vec![
        good.replace(
            r#""ui_version": "0.3.0","#,
            r#""ui_version": "0.3.0", "extra": 1,"#,
        ),
        good.replace(
            r#""ui_version": "0.3.0","#,
            r#""ui_version": "0.3.0", "ui_version": "0.3.1","#,
        ),
        good.replace(r#""size": 81234, "#, r#""size": 81234, "mode": "x", "#),
        good.replace(r#""version": 1"#, r#""version": -1"#),
        good.replace(r#""version": 1"#, r#""version": 1.5"#),
        good.replace(r#""version": 1"#, r#""version": "1""#),
        good.replace(r#""ui_version": "0.3.0""#, r#""ui_version": """#),
        good.replace(r#""min_home_page": 1"#, r#""min_home_page": 0"#),
        good.replace(
            r#""entry": "https://example.com/ui/v0.3.0/ui.js""#,
            r#""entry": "https://example.com/other.js""#,
        ),
        good.replace(WASM, "http://wasm.example.com/app_bg.wasm"),
        good.replace(WASM, "https:///app_bg.wasm"),
        good.replace(WASM, "https://wasm.example .com/app_bg.wasm"),
        good.replace(WASM, "wasm.example.com/app_bg.wasm"),
        good.replace(WASM, "https://wasm.example.com:99999/app_bg.wasm"),
        good.replace(r#""size": 81234"#, r#""size": 0"#),
        good.replacen(SHA256, &SHA256.to_uppercase(), 1),
        good.replacen(SHA256, &SHA256[1..], 1),
        good.replacen(SHA256, &SHA256.replace('a', "g"), 1),
        with(&good, "/files", json!({})),
        good.replace(&wasm, &format!("{wasm},\n{wasm}")),
    ];
    for field in ["version", "ui_version", "min_home_page", "entry", "files"] {
        bodies.push(without(&good, &format!("/{field}")));
    }
    setup.check_bad(&good, &bodies).await;
}

/// Each bad firmware manifest is the valid one with one change.
#[tokio::test]
async fn a_malformed_firmware_manifest_is_refused() {
    let setup = Setup::new();
    let good = firmware_manifest();
    let mini = "/firmware/airfrog-mini";
    let release = "/firmware/airfrog-mini/0";
    let mini_list = serde_json::from_str::<Value>(&good)
        .unwrap()
        .pointer(mini)
        .unwrap()
        .clone();
    let bodies = [
        with(&good, "/extra", json!(1)),
        with(&good, "/firmware", json!({})),
        without(&good, "/firmware"),
        without(&good, "/version"),
        with(&good, "/releases", json!([])),
        // Firmware keys
        with(&good, "/firmware/mini", mini_list.clone()),
        with(&good, "/firmware/airfrog-other", mini_list.clone()),
        with(
            &good,
            "/firmware/onerom-airfrog-recovery",
            serde_json::from_str::<Value>(&support_firmware_manifest())
                .unwrap()
                .pointer("/firmware/onerom-airfrog-recovery")
                .unwrap()
                .clone(),
        ),
        good.replace(
            r#""airfrog-mini": ["#,
            r#""airfrog-mini": [], "airfrog-mini": ["#,
        ),
        // Each firmware's list
        with(&good, mini, json!([])),
        with(&good, mini, json!({})),
        // Release fields
        with(&good, &format!("{release}/extra"), json!(1)),
        with(&good, &format!("{release}/models"), json!({})),
        with(&good, &format!("{release}/onerom"), json!({})),
        without(&good, &format!("{release}/version")),
        without(&good, &format!("{release}/commit")),
        without(&good, &format!("{release}/image")),
        without(&good, &format!("{release}/setup")),
        without(&good, &format!("{release}/flash_size")),
        without(&good, &format!("{release}/files")),
        with(&good, "/firmware/airfrog-mini/1/version", json!("0.2.1")),
        with(&good, &format!("{release}/version"), json!("0.2")),
        with(&good, &format!("{release}/version"), json!("0.2.1.0")),
        with(&good, &format!("{release}/version"), json!("v0.2.1")),
        with(&good, &format!("{release}/version"), json!("0.02.1")),
        with(&good, &format!("{release}/version"), json!("0.2.1-rc1")),
        with(&good, &format!("{release}/commit"), json!("1A2B3C4D")),
        with(&good, &format!("{release}/commit"), json!("abc")),
        with(&good, &format!("{release}/commit"), json!("a".repeat(41))),
        with(&good, &format!("{release}/commit"), json!(null)),
        with(
            &good,
            &format!("{release}/notes"),
            json!("http://example.com/notes"),
        ),
        with(&good, &format!("{release}/notes"), json!(null)),
        with(
            &good,
            &format!("{release}/setup/url"),
            json!("http://example.com/setup.js"),
        ),
        with(&good, &format!("{release}/setup/size"), json!(0)),
        with(
            &good,
            &format!("{release}/setup/sha256"),
            json!(&SHA256[1..]),
        ),
        with(&good, &format!("{release}/setup/extra"), json!(1)),
        with(&good, &format!("{release}/setup"), json!(null)),
        with(&good, &format!("{release}/flash_size"), json!(0)),
        with(
            &good,
            &format!("{release}/image/url"),
            json!("http://example.com/airfrog.bin"),
        ),
        with(&good, &format!("{release}/image/extra"), json!(1)),
        // The image's size and SHA-256 aren't one of the files'.
        with(&good, &format!("{release}/image/size"), json!(1012346)),
        with(
            &good,
            &format!("{release}/image/sha256"),
            json!("0".repeat(64)),
        ),
        without(&good, &format!("{release}/files/2")),
        // Files
        with(&good, &format!("{release}/files"), json!([])),
        with(&good, &format!("{release}/files/0/offset"), json!(4095)),
        with(&good, &format!("{release}/files/0/offset"), json!(-4096)),
        with(&good, &format!("{release}/files/0/size"), json!(0)),
        with(
            &good,
            &format!("{release}/files/0/url"),
            json!("https:///bootloader.bin"),
        ),
        with(
            &good,
            &format!("{release}/files/0/sha256"),
            json!(SHA256.to_uppercase()),
        ),
        with(&good, &format!("{release}/files/0/extra"), json!(1)),
        without(&good, &format!("{release}/files/0/offset")),
        // Overlapping files
        with(&good, &format!("{release}/files/0/size"), json!(32769)),
        with(&good, &format!("{release}/files/1/offset"), json!(0)),
        with(
            &good,
            &format!("{release}/files/0/offset"),
            json!(65536 + 4096),
        ),
        // Beyond the flash
        with(
            &good,
            &format!("{release}/flash_size"),
            json!(65536 + 1012344),
        ),
        with(&good, &format!("{release}/files/0/offset"), json!(4194304)),
        // Latest
        without(&good, "/latest"),
        with(&good, "/latest", json!([])),
        with(&good, "/latest", json!({ "airfrog-mini": "0.1.0" })),
        with(&good, "/latest", json!({ "airfrog-mini": "v0.2.0" })),
        with(&good, "/latest", json!({ "airfrog-mini": null })),
        with(&good, "/latest", json!({ "airfrog-pro": "0.2.0" })),
        with(&good, "/latest", json!({ "other": "0.2.0" })),
        good.replace(r#""latest": {"#, r#""latest": { "airfrog-mini": "0.2.1","#),
    ];
    setup.check_bad(&good, &bodies).await;
}

/// Each bad support firmware manifest is the valid one with one change.
#[tokio::test]
async fn a_malformed_support_firmware_manifest_is_refused() {
    let setup = Setup::new();
    let good = support_firmware_manifest();
    let onerom = "/firmware/onerom-airfrog-recovery/0";
    let mini = serde_json::from_str::<Value>(&firmware_manifest())
        .unwrap()
        .pointer("/firmware/airfrog-mini")
        .unwrap()
        .clone();
    let bodies = [
        with(&good, "/extra", json!(1)),
        without(&good, "/latest"),
        without(&good, "/firmware"),
        with(&good, "/firmware", json!({})),
        with(&good, "/latest/onerom-airfrog-recovery", json!("0.2.0")),
        with(&good, "/latest/airfrog-mini", json!("0.2.1")),
        // Firmware keys
        with(&good, "/firmware/airfrog-mini", mini),
        with(&good, "/firmware/onerom-airfrog-serial", json!([])),
        with(&good, "/firmware/onerom-airfrog-serial-recovery", json!([])),
        good.replace(
            r#""onerom-airfrog-recovery": ["#,
            r#""onerom-airfrog-recovery": [], "onerom-airfrog-recovery": ["#,
        ),
        // Release fields
        with(&good, &format!("{onerom}/extra"), json!(1)),
        without(&good, &format!("{onerom}/version")),
        without(&good, &format!("{onerom}/commit")),
        without(&good, &format!("{onerom}/image")),
        with(&good, &format!("{onerom}/version"), json!("0.1")),
        with(&good, &format!("{onerom}/commit"), json!("9C0D1E2F")),
        with(
            &good,
            &format!("{onerom}/notes"),
            json!("http://example.com/notes"),
        ),
        with(
            &good,
            &format!("{onerom}/image/url"),
            json!("http://example.com/onerom-airfrog-recovery.bin"),
        ),
        with(&good, &format!("{onerom}/image/size"), json!(0)),
        with(
            &good,
            &format!("{onerom}/image/sha256"),
            json!(&SHA256[1..]),
        ),
        // An Airfrog firmware release's fields
        with(
            &good,
            &format!("{onerom}/setup"),
            json!({ "url": "https://example.com/setup.js", "size": 1, "sha256": SHA256 }),
        ),
        with(&good, &format!("{onerom}/flash_size"), json!(4194304)),
        with(&good, &format!("{onerom}/files"), json!([])),
        with(&good, &format!("{onerom}/setup"), json!(null)),
    ];
    setup.check_bad(&good, &bodies).await;
}

/// `latest` can leave out a firmware and can be empty.
#[tokio::test]
async fn latest_can_leave_firmware_out() {
    let setup = Setup::new();
    for good in [
        firmware_manifest(),
        support_firmware_manifest(),
        cli_manifest(),
    ] {
        setup
            .sign_manifest(&with(&good, "/latest", json!({})))
            .await;
    }
    for version in ["0.2.0", "0.2.1"] {
        let body = with(&firmware_manifest(), "/latest/airfrog-mini", json!(version));
        setup.sign_manifest(&body).await;
    }
}

/// Each bad CLI manifest is the valid one with one change.
#[tokio::test]
async fn a_malformed_cli_manifest_is_refused() {
    let setup = Setup::new();
    let good = cli_manifest();
    let release = "/releases/0";
    let platform = "/releases/0/platforms/0";
    let windows = "x86_64-pc-windows-msvc";
    let linux = "armv7-unknown-linux-gnueabihf";
    let repeated = serde_json::from_str::<Value>(&good)
        .unwrap()
        .pointer(platform)
        .unwrap()
        .clone();
    let bodies = [
        with(&good, "/extra", json!(1)),
        without(&good, "/latest"),
        without(&good, "/releases"),
        with(&good, "/releases", json!([])),
        // Latest
        with(&good, "/latest", json!([])),
        with(&good, &format!("/latest/{windows}"), json!("0.1.0")),
        with(&good, &format!("/latest/{windows}"), json!(null)),
        // 0.2.0 wasn't built for this target.
        with(&good, &format!("/latest/{linux}"), json!("0.2.0")),
        with(&good, "/latest/aarch64-pc-windows-msvc", json!("0.3.0")),
        good.replace(
            r#""latest": {"#,
            &format!(r#""latest": {{ "{windows}": "0.3.0","#),
        ),
        // Releases
        with(&good, &format!("{release}/extra"), json!(1)),
        without(&good, &format!("{release}/version")),
        without(&good, &format!("{release}/platforms")),
        with(&good, &format!("{release}/platforms"), json!([])),
        with(&good, &format!("{release}/version"), json!("0.3")),
        with(&good, &format!("{release}/version"), json!("0.3.0-rc1")),
        // Platforms
        with(&good, &format!("{platform}/extra"), json!(1)),
        without(&good, &format!("{platform}/target")),
        without(&good, &format!("{platform}/url")),
        without(&good, &format!("{platform}/size")),
        without(&good, &format!("{platform}/sha256")),
        with(
            &without(&good, &format!("/latest/{windows}")),
            &format!("{platform}/target"),
            json!(""),
        ),
        with(
            &without(&good, &format!("/latest/{windows}")),
            &format!("{platform}/target"),
            json!("Windows x86"),
        ),
        pushed(&good, &format!("{release}/platforms"), repeated),
        with(
            &good,
            &format!("{platform}/url"),
            json!("http://example.com/airfrog.zip"),
        ),
        with(&good, &format!("{platform}/size"), json!(0)),
        with(
            &good,
            &format!("{platform}/sha256"),
            json!(SHA256.to_uppercase()),
        ),
    ];
    setup.check_bad(&good, &bodies).await;
}

/// The manifests' errors identify the firmware or release and the field.
#[tokio::test]
async fn a_malformed_manifests_error_identifies_the_field() {
    let setup = Setup::new();
    let good = firmware_manifest();
    let support = support_firmware_manifest();
    let cli = cli_manifest();
    let mini = "/firmware/airfrog-mini/0";
    let onerom = "/firmware/onerom-airfrog-serial-recovery/0";
    for (body, error) in [
        (
            with(&good, "/firmware/airfrog-other", json!([])),
            "firmware.airfrog-other isn't a released model's Airfrog firmware\n",
        ),
        (
            with(&good, "/firmware/onerom-airfrog-recovery", json!([])),
            "firmware.onerom-airfrog-recovery isn't a released model's Airfrog firmware\n",
        ),
        (
            with(&support, "/firmware/airfrog-mini", json!([])),
            "firmware.airfrog-mini isn't support firmware\n",
        ),
        (
            with(&good, "/latest/airfrog-mini", json!("0.1.0")),
            "latest.airfrog-mini isn't a release in firmware.airfrog-mini\n",
        ),
        (
            with(
                &cli,
                "/latest/armv7-unknown-linux-gnueabihf",
                json!("0.2.0"),
            ),
            "latest.armv7-unknown-linux-gnueabihf isn't a release with that target\n",
        ),
        (
            with(&cli, "/releases/1/platforms/0/size", json!(0)),
            "releases[1].platforms[0].size is 0\n",
        ),
        (
            with(&cli, "/releases/1/version", json!("0.4.0")),
            "releases[1].version isn't lower than releases[0].version\n",
        ),
        (
            with(&cli, "/releases/1/version", json!("0.3.0")),
            "releases[1].version \"0.3.0\" is repeated\n",
        ),
        (
            with(&good, "/firmware/airfrog-mini", json!([])),
            "firmware.airfrog-mini is empty\n",
        ),
        (
            with(&good, &format!("{mini}/commit"), json!("abc")),
            "firmware.airfrog-mini[0].commit isn't 4 to 40 lowercase hex digits\n",
        ),
        (
            without(&good, &format!("{mini}/setup")),
            "firmware.airfrog-mini[0].setup is missing\n",
        ),
        (
            with(&support, &format!("{onerom}/flash_size"), json!(4194304)),
            "firmware.onerom-airfrog-serial-recovery[0].flash_size is only in Airfrog firmware releases\n",
        ),
    ] {
        let (status, response) = setup.sign(KeyName::Release, &body).await;
        assert_eq!(status, StatusCode::BAD_REQUEST, "{body}");
        assert_eq!(String::from_utf8_lossy(&response), error, "{body}");
    }
}

/// Each firmware's releases are in version order, highest first. Versions
/// are compared by number.
#[tokio::test]
async fn releases_must_be_in_version_order() {
    let setup = Setup::new();
    let good = with(&firmware_manifest(), "/latest", json!({}));
    let releases = |first: &str, second: &str| {
        let body = with(&good, "/firmware/airfrog-mini/0/version", json!(first));
        with(&body, "/firmware/airfrog-mini/1/version", json!(second))
    };
    let lower =
        "firmware.airfrog-mini[1].version isn't lower than firmware.airfrog-mini[0].version\n";
    for (body, error) in [
        (releases("0.2.0", "0.2.1"), lower),
        (releases("0.9.0", "0.10.0"), lower),
        (
            releases("0.2.1", "0.2.1"),
            "firmware.airfrog-mini[1].version \"0.2.1\" is repeated\n",
        ),
    ] {
        let (status, response) = setup.sign(KeyName::Release, &body).await;
        assert_eq!(status, StatusCode::BAD_REQUEST, "{body}");
        assert_eq!(String::from_utf8_lossy(&response), error, "{body}");
    }
    setup.sign_manifest(&good).await;
    setup.sign_manifest(&releases("0.10.0", "0.9.0")).await;
}

/// Each bad extensions manifest is the valid one with one change.
#[tokio::test]
async fn a_malformed_extensions_manifest_is_refused() {
    let setup = Setup::new();
    let good = extensions_manifest();
    let hello = "/extensions/hello";
    let first = "/extensions/hello/versions/0";
    let image = "/extensions/hello/versions/0/images/0";
    let module_image = json!({ "model": 1, "wamr": "2.4.5", "url": "https://example.com/1.bin",
                               "size": 1, "sha256": SHA256 });
    let mut bodies = vec![
        with(&good, "/extra", json!(1)),
        without(&good, "/extensions"),
        good.replace(r#""hello": {"#, r#""hello": {}, "hello": {"#),
        // Names
        good.replace(r#""hello": {"#, r#""Hello": {"#),
        good.replace(r#""hello": {"#, r#""-hello": {"#),
        good.replace(r#""hello": {"#, &format!(r#""{}": {{"#, "a".repeat(33))),
        // Extensions
        with(&good, &format!("{hello}/extra"), json!(1)),
        with(&good, &format!("{hello}/depublished"), json!("no")),
        without(&good, &format!("{hello}/depublished")),
        with(&good, &format!("{hello}/versions"), json!([])),
        // Versions
        with(&good, &format!("{first}/extra"), json!(1)),
        without(&good, &format!("{first}/metadata")),
        without(&good, &format!("{first}/images")),
        with(&good, &format!("{first}/images"), json!([])),
        with(&good, &format!("{first}/metadata/name"), json!("other")),
        without(&good, &format!("{first}/metadata/name")),
        without(&good, &format!("{first}/metadata/version")),
        with(&good, &format!("{first}/metadata/version"), json!("1.0")),
        with(&good, &format!("{first}/metadata/version"), json!("v1.0.0")),
        with(
            &good,
            &format!("{first}/metadata/ui"),
            json!("http://example.com/hello/"),
        ),
        with(&good, &format!("{first}/metadata/ui"), Value::Null),
        with(
            &good,
            &format!("{first}/metadata/ui"),
            json!("http://127.0.0.1:8000/hello/"),
        ),
        with(
            &good,
            &format!("{first}/metadata/build_output"),
            Value::Null,
        ),
        // Images
        with(&good, &format!("{image}/extra"), json!(1)),
        without(&good, &format!("{image}/model")),
        with(&good, &format!("{image}/model"), json!(65536)),
        with(&good, &format!("{image}/wamr"), json!("0.0")),
        with(&good, &format!("{image}/wamr"), json!("2.4.256")),
        with(
            &good,
            &format!("{image}/url"),
            json!("http://example.com/x.bin"),
        ),
        with(&good, &format!("{image}/size"), json!(0)),
        with(&good, &format!("{image}/sha256"), json!(&SHA256[1..])),
        // An extension without a module has one image, for model 0 and
        // WAMR 0.0.0.
        with(&good, &format!("{image}/model"), json!(1)),
        with(&good, &format!("{image}/wamr"), json!("2.4.5")),
        pushed(&good, &format!("{first}/images"), module_image.clone()),
        // An extension with a module has neither.
        with(
            &good,
            &format!("{first}/metadata/build_output"),
            json!("x.wasm"),
        ),
        with(
            &with(
                &good,
                &format!("{first}/metadata/build_output"),
                json!("x.wasm"),
            ),
            &format!("{image}/model"),
            json!(1),
        ),
    ];
    // Two images of a module for the same model and WAMR version.
    let module = with(
        &good,
        &format!("{first}/metadata/build_output"),
        json!("x.wasm"),
    );
    let module = with(&module, image, module_image.clone());
    bodies.push(pushed(&module, &format!("{first}/images"), module_image));
    setup.check_bad(&good, &bodies).await;
}

/// Versions are in version order, highest first, by semantic version
/// precedence.
#[tokio::test]
async fn extension_versions_must_be_in_version_order() {
    let setup = Setup::new();
    let good = extensions_manifest();
    let versions = |first: &str, second: &str| {
        let body = with(
            &good,
            "/extensions/hello/versions/0/metadata/version",
            json!(first),
        );
        with(
            &body,
            "/extensions/hello/versions/1/metadata/version",
            json!(second),
        )
    };
    let lower =
        "extensions.hello.versions[1].metadata.version isn't lower than the version before it\n";
    let repeated = "extensions.hello.versions[1].metadata.version is repeated\n";
    for (body, error) in [
        (versions("0.9.0", "1.0.0"), lower),
        (versions("0.9.0", "0.10.0"), lower),
        (versions("1.0.0-rc.1", "1.0.0"), lower),
        (versions("1.0.0", "1.0.0"), repeated),
        (versions("1.0.0+a", "1.0.0+b"), repeated),
    ] {
        let (status, response) = setup.sign(KeyName::Release, &body).await;
        assert_eq!(status, StatusCode::BAD_REQUEST, "{body}");
        assert_eq!(String::from_utf8_lossy(&response), error, "{body}");
    }
    setup.sign_manifest(&good).await;
    // A module built for two models.
    let first = "/extensions/hello/versions/0";
    let module = with(
        &good,
        &format!("{first}/metadata/build_output"),
        json!("x.wasm"),
    );
    let image = json!({ "model": 1, "wamr": "2.4.5", "url": "https://example.com/1.bin",
                        "size": 1, "sha256": SHA256 });
    let module = with(&module, &format!("{first}/images/0"), image.clone());
    let module = pushed(
        &module,
        &format!("{first}/images"),
        with_value(image, "model", json!(2)),
    );
    for body in [
        versions("0.10.0", "0.9.0"),
        versions("1.0.0", "1.0.0-rc.1"),
        with(&good, "/extensions", json!({})),
        with(&good, "/extensions/hello/depublished", json!(true)),
        // The author's other metadata fields aren't checked.
        with(
            &good,
            "/extensions/hello/versions/0/metadata/firmware",
            json!(["ONE_ROM"]),
        ),
        without(&good, "/extensions/hello/versions/0/metadata/ui"),
        module.clone(),
    ] {
        setup.sign_manifest(&body).await;
    }
}

#[tokio::test]
async fn optional_fields_and_one_firmware_are_accepted() {
    let setup = Setup::new();
    let good = firmware_manifest();
    let release = "/firmware/airfrog-mini/0";
    let bodies = [
        with(&good, &format!("{release}/commit"), json!("1a2b")),
        with(&good, &format!("{release}/commit"), json!("a".repeat(40))),
        with(
            &good,
            &format!("{release}/notes"),
            json!("https://example.com/releases/v0.2.1/"),
        ),
        // The update image at another address, with a file's size and SHA-256.
        with(
            &good,
            &format!("{release}/image/url"),
            json!("https://example.com/airfrog-mini/v0.2.1/other/airfrog-mini.bin"),
        ),
        // A file ending at the end of the flash.
        with(
            &good,
            &format!("{release}/flash_size"),
            json!(65536 + 1012345),
        ),
    ];
    for body in &bodies {
        setup.sign_manifest(body).await;
    }
    // Each support firmware alone, and release notes.
    let support = support_firmware_manifest();
    setup
        .sign_manifest(&with(
            &support,
            "/firmware/onerom-airfrog-recovery/0/notes",
            json!("https://example.com/releases/onerom/v0.1.0/"),
        ))
        .await;
    for name in [
        "onerom-airfrog-recovery",
        "onerom-airfrog-serial-recovery",
        "pico-airfrog-serial-adapter",
    ] {
        let body = changed(&support, |v| {
            v["latest"] = json!({});
            v["firmware"]
                .as_object_mut()
                .unwrap()
                .retain(|key, _| key == name);
        });
        setup.sign_manifest(&body).await;
    }
}

#[tokio::test]
async fn a_manifest_that_isnt_utf8_is_refused() {
    let setup = Setup::new();
    let mut body = ui_manifest().into_bytes();
    let at = body.iter().position(|b| *b == b'0').unwrap();
    body[at] = 0xff;
    let request = Request::builder()
        .method(Method::POST)
        .uri("/v1/release/sign-manifest")
        .header(AUTHORIZATION, format!("Bearer {PIN}"))
        .body(Full::new(Bytes::from(body)))
        .unwrap();
    let response = setup
        .server
        .handle(request, "127.0.0.1:1".parse().unwrap())
        .await;
    assert_eq!(response.status(), StatusCode::BAD_REQUEST);
}

#[tokio::test]
async fn a_body_over_1mb_is_too_large() {
    let setup = Setup::new();
    let body = ui_manifest().replace(
        r#""ui_version": "0.3.0""#,
        &format!(r#""ui_version": "{}""#, "x".repeat(1024 * 1024)),
    );
    let (status, _) = setup.sign(KeyName::Release, &body).await;
    assert_eq!(status, StatusCode::PAYLOAD_TOO_LARGE);
}

/// The server serves the public key over TLS.
#[tokio::test]
async fn the_server_answers_over_tls() {
    let Setup { _dir, server } = Setup::new();
    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let address = listener.local_addr().unwrap();
    let certified = rcgen::generate_simple_self_signed(["127.0.0.1".to_owned()]).unwrap();
    let files = TempDir::new().unwrap();
    let cert = files.path().join("cert.pem");
    let key = files.path().join("key.pem");
    fs::write(&cert, certified.cert.pem()).unwrap();
    fs::write(&key, certified.signing_key.serialize_pem()).unwrap();
    let acceptor = tls::acceptor(&cert, &key).unwrap();
    tokio::spawn(serve(listener, acceptor, Arc::new(server)));

    let mut roots = RootCertStore::empty();
    roots
        .add(CertificateDer::from_pem_file(&cert).unwrap())
        .unwrap();
    let config = ClientConfig::builder_with_provider(Arc::new(ring::default_provider()))
        .with_safe_default_protocol_versions()
        .unwrap()
        .with_root_certificates(roots)
        .with_no_client_auth();
    let stream = TcpStream::connect(address).await.unwrap();
    let mut stream = TlsConnector::from(Arc::new(config))
        .connect(ServerName::try_from("127.0.0.1").unwrap(), stream)
        .await
        .unwrap();
    stream
        .write_all(
            b"GET /v1/release/public-key HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n",
        )
        .await
        .unwrap();
    let mut response = Vec::new();
    stream.read_to_end(&mut response).await.unwrap();
    assert!(response.starts_with(b"HTTP/1.1 200 OK\r\n"));
    assert!(response.ends_with(public_key(KeyName::Release).as_bytes()));
}

// ---------------------------------------------------------------------------
// The Airfrog manifest's keys and full access websites
// ---------------------------------------------------------------------------

/// A manifest's key is optional, and the websites can be empty or
/// http with a port.
#[tokio::test]
async fn optional_keys_and_full_access_websites_are_accepted() {
    let setup = Setup::new();
    let good = airfrog_manifest();
    for body in [
        without(&good, "/ui_manifest/key"),
        without(
            &without(&good, "/cli_manifest/key"),
            "/extensions_manifest/key",
        ),
        with(&good, "/full_access_websites", json!([])),
        with(
            &good,
            "/full_access_websites",
            json!([
                "https://airfrog.org",
                "http://127.0.0.1:18091",
                "https://onerom.org:8443"
            ]),
        ),
    ] {
        check_signature_file(&body, &setup.sign_manifest(&body).await);
    }
}

// ---------------------------------------------------------------------------
// Firmware and extension images
// ---------------------------------------------------------------------------

/// An Airfrog firmware image for model 1, `len` bytes: one segment, the
/// checksum ending a 16-byte block, and an appended SHA-256 with `hash`.
fn firmware(len: usize, hash: bool) -> Vec<u8> {
    assert_eq!(len % 16, 0);
    let mut image = vec![0u8; len];
    image[0] = 0xE9;
    image[1] = 1;
    image[23] = u8::from(hash);
    let segment = len - 24 - 8 - 16 - if hash { 32 } else { 0 };
    image[28..32].copy_from_slice(&(segment as u32).to_le_bytes());
    image[32..36].copy_from_slice(&0xABCD_5432u32.to_le_bytes());
    image[80..87].copy_from_slice(b"airfrog");
    image[288..290].copy_from_slice(&1u16.to_le_bytes());
    image
}

/// An extension image named `name`, with a 4-byte module for model 1 and
/// WAMR 2.4.5 when `module`.
fn extension(name: &str, module: bool) -> Vec<u8> {
    let metadata = format!(r#"{{"name":"{name}"}}"#);
    let at = 28 + 2 + name.len();
    let (module_at, module_len) = if module {
        ((at + metadata.len()).next_multiple_of(4), 4)
    } else {
        (at + metadata.len(), 0)
    };
    let mut image = b"AFXI".to_vec();
    image.resize(28, 0);
    if module {
        image[4..6].copy_from_slice(&1u16.to_le_bytes());
        image[8..11].copy_from_slice(&[2, 4, 5]);
    }
    image[12..16].copy_from_slice(&(at as u32).to_le_bytes());
    image[16..20].copy_from_slice(&(metadata.len() as u32).to_le_bytes());
    image[20..24].copy_from_slice(&(module_at as u32).to_le_bytes());
    image[24..28].copy_from_slice(&(module_len as u32).to_le_bytes());
    image.extend_from_slice(&(name.len() as u16).to_le_bytes());
    image.extend_from_slice(name.as_bytes());
    image.extend_from_slice(metadata.as_bytes());
    if module {
        image.resize(module_at, 0);
        image.extend_from_slice(b"wasm");
    }
    image
}

/// `image` with `bytes` at `at`.
fn patched(image: &[u8], at: usize, bytes: &[u8]) -> Vec<u8> {
    let mut image = image.to_vec();
    image[at..at + bytes.len()].copy_from_slice(bytes);
    image
}

#[tokio::test]
async fn firmware_is_signed_with_file_firmware() {
    let setup = Setup::new();
    for image in [firmware(4096, true), firmware(1024, false)] {
        let (status, file) = setup.sign_file(KeyName::Release, "firmware", &image).await;
        assert_eq!(status, StatusCode::OK, "{}", String::from_utf8_lossy(&file));
        check_signature(&image, &file, "firmware");
    }
}

#[tokio::test]
async fn an_extension_is_signed_with_file_extension() {
    let setup = Setup::new();
    for image in [extension("hello", false), extension("watchdog", true)] {
        let (status, file) = setup.sign_file(KeyName::Release, "extension", &image).await;
        assert_eq!(status, StatusCode::OK, "{}", String::from_utf8_lossy(&file));
        check_signature(&image, &file, "extension");
    }
}

#[tokio::test]
async fn firmware_that_isnt_one_airfrog_image_for_a_known_model_is_refused() {
    let setup = Setup::new();
    let good = firmware(4096, true);
    let mut long = good.clone();
    long.push(0);
    let mut signed = good.clone();
    signed.extend_from_slice(b"AFSG");
    signed.extend_from_slice(&[0; 74]);
    let bodies = [
        patched(&good, 0, &[0xE8]),
        patched(&good, 1, &[3]),
        patched(&good, 23, &[0]),
        patched(&good, 32, &[0]),
        patched(&good, 80, b"onerom"),
        patched(&good, 87, b"x"),
        patched(&good, 288, &99u16.to_le_bytes()),
        patched(&good, 288, &0u16.to_le_bytes()),
        good[..good.len() - 1].to_vec(),
        long,
        signed,
        extension("hello", false),
        Vec::new(),
        short_firmware(),
    ];
    for (index, body) in bodies.iter().enumerate() {
        let (status, response) = setup.sign_file(KeyName::Release, "firmware", body).await;
        assert_eq!(
            status,
            StatusCode::BAD_REQUEST,
            "{index}: {}",
            String::from_utf8_lossy(&response)
        );
    }
}

#[tokio::test]
async fn an_extension_without_a_valid_afxi_header_is_refused() {
    let setup = Setup::new();
    let good = extension("watchdog", true);
    let bare = extension("hello", false);
    let mut long = good.clone();
    long.push(0);
    let len = good.len() as u32;
    let bodies = [
        patched(&good, 0, b"AFXJ"),
        patched(&good, 4, &0u16.to_le_bytes()),
        patched(&good, 4, &99u16.to_le_bytes()),
        patched(&good, 8, &[0, 0, 0]),
        patched(&bare, 4, &1u16.to_le_bytes()),
        patched(&bare, 8, &[2, 4, 5]),
        patched(&good, 16, &len.to_le_bytes()),
        patched(&good, 16, &2049u32.to_le_bytes()),
        patched(&good, 20, &len.to_le_bytes()),
        patched(&good, 24, &u32::MAX.to_le_bytes()),
        patched(&good, 28, &0u16.to_le_bytes()),
        patched(&good, 30, b"W"),
        patched(&good, 30, b"-"),
        good[..good.len() - 1].to_vec(),
        long,
        firmware(1024, false),
        Vec::new(),
    ];
    for (index, body) in bodies.iter().enumerate() {
        let (status, response) = setup.sign_file(KeyName::Release, "extension", body).await;
        assert_eq!(
            status,
            StatusCode::BAD_REQUEST,
            "{index}: {}",
            String::from_utf8_lossy(&response)
        );
    }
}

/// A manifest isn't signed as firmware or an extension, nor the reverse.
#[tokio::test]
async fn each_endpoint_signs_only_its_own_kind() {
    let setup = Setup::new();
    let manifest = airfrog_manifest().into_bytes();
    for (kind, body) in [
        ("firmware", &manifest),
        ("extension", &manifest),
        ("manifest", &firmware(1024, false)),
        ("manifest", &extension("hello", false)),
    ] {
        let (status, _) = setup.sign_file(KeyName::Release, kind, body).await;
        assert_eq!(status, StatusCode::BAD_REQUEST, "{kind}");
    }
}

#[tokio::test]
async fn an_image_up_to_4mb_is_read_and_over_it_is_too_large() {
    let setup = Setup::new();
    let image = firmware(4 * 1024 * 1024, true);
    let (status, file) = setup.sign_file(KeyName::Release, "firmware", &image).await;
    assert_eq!(status, StatusCode::OK, "{}", String::from_utf8_lossy(&file));
    let mut over = image;
    over.push(0);
    for kind in ["firmware", "extension"] {
        let (status, _) = setup.sign_file(KeyName::Release, kind, &over).await;
        assert_eq!(status, StatusCode::PAYLOAD_TOO_LARGE, "{kind}");
    }
}

/// A 48-byte ESP-IDF image with a 4-byte segment and an app description's
/// magic word, which ends before the app description's project.
fn short_firmware() -> Vec<u8> {
    let mut image = vec![0u8; 48];
    image[0] = 0xE9;
    image[1] = 1;
    image[28..32].copy_from_slice(&4u32.to_le_bytes());
    image[32..36].copy_from_slice(&0xABCD_5432u32.to_le_bytes());
    image
}

/// The body is checked before the PIN, so a short image with a wrong PIN
/// fails with 400 too.
#[tokio::test]
async fn a_short_firmware_image_is_refused_with_a_wrong_pin() {
    let setup = Setup::new();
    let (status, response) = setup
        .send(
            Method::POST,
            "/v1/release/sign-firmware",
            Some("Bearer not the PIN"),
            short_firmware(),
        )
        .await;
    assert_eq!(
        status,
        StatusCode::BAD_REQUEST,
        "{}",
        String::from_utf8_lossy(&response)
    );
}
