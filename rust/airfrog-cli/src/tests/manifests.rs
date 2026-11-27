// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! The manifests' signature and type checks.

use super::{Web, minisig, test_key};
use crate::ManifestSource;
use crate::manifest::signed_by;
use crate::schema::text;

fn key() -> [u8; 32] {
    test_key().verifying_key().to_bytes()
}

#[test]
fn a_signature_verifies_only_its_own_body_and_key() {
    let body = b"{\"type\":\"airfrog\"}";
    let sig = minisig(body, &test_key());
    assert!(signed_by(&sig, body, &[key()]));
    assert!(!signed_by(&sig, b"{\"type\":\"firmware\"}", &[key()]));
    let other = ed25519_dalek::SigningKey::from_bytes(&[9; 32]);
    assert!(!signed_by(&minisig(body, &other), body, &[key()]));
    assert!(!signed_by(
        b"untrusted comment\nnot base64!\n",
        body,
        &[key()]
    ));
    assert!(!signed_by(b"", body, &[key()]));
}

/// minisign's prehashed signatures start "ED" and aren't accepted, as in the
/// Airfrog UI.
#[test]
fn a_prehashed_signature_is_rejected() {
    use base64::Engine;
    let body = b"x";
    let sig = String::from_utf8(minisig(body, &test_key())).unwrap();
    let line = sig.lines().nth(1).unwrap();
    let mut raw = base64::engine::general_purpose::STANDARD
        .decode(line)
        .unwrap();
    raw[1] = b'D';
    let line = base64::engine::general_purpose::STANDARD.encode(raw);
    let sig = format!("c\n{line}\n");
    assert!(!signed_by(sig.as_bytes(), body, &[key()]));
}

#[tokio::test]
async fn a_manifest_needs_its_signature_and_type() {
    let web = Web::start();
    web.airfrog_manifest();
    web.signed(
        "/firmware.json",
        &serde_json::json!({"type": "extensions", "version": 1, "extensions": {}}),
    );
    let e = web.source().firmware().await.err().unwrap();
    assert_eq!(
        e.to_string(),
        text::download::manifest_invalid(&web.url("/firmware.json"))
    );

    web.put(
        "/firmware.json",
        b"{\"type\":\"firmware\",\"version\":1,\"firmware\":{}}".to_vec(),
    );
    let e = web.source().firmware().await.err().unwrap();
    assert_eq!(
        e.to_string(),
        text::download::manifest_signature(&web.url("/firmware.json"))
    );

    let other = ManifestSource {
        keys: vec![[1; 32]],
        ..web.source()
    };
    let e = other.airfrog().await.err().unwrap();
    assert_eq!(
        e.to_string(),
        text::download::manifest_signature(&web.url("/manifest.json"))
    );
}

#[tokio::test]
async fn a_download_of_another_size_or_sha256_fails() {
    use sha2::{Digest, Sha256};
    let web = Web::start();
    web.put("/f.bin", vec![1, 2, 3]);
    let file = crate::manifest::File {
        url: web.url("/f.bin"),
        size: 4,
        sha256: "00".repeat(32),
    };
    let e = crate::manifest::download_file(&file).await.err().unwrap();
    assert_eq!(e.to_string(), text::download::size_mismatch("f.bin", 4, 3));
    assert!(
        e.to_string()
            .starts_with("Size mismatch for downloaded file 'f.bin':")
    );

    let file = crate::manifest::File { size: 3, ..file };
    let e = crate::manifest::download_file(&file).await.err().unwrap();
    let got = hex::encode(Sha256::digest([1, 2, 3]));
    assert_eq!(
        e.to_string(),
        text::download::sha256_mismatch("f.bin", &file.sha256, &got)
    );
}

/// A server that sends `response` to a request, then nothing.
fn stalled(response: &'static [u8]) -> String {
    use std::io::{Read, Write};
    let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
    let url = format!("http://{}/f", listener.local_addr().unwrap());
    std::thread::spawn(move || {
        let (mut stream, _) = listener.accept().unwrap();
        assert_ne!(stream.read(&mut [0; 1024]).unwrap(), 0);
        stream.write_all(response).unwrap();
        std::thread::sleep(std::time::Duration::from_secs(30));
    });
    url
}

#[tokio::test]
async fn a_download_that_receives_nothing_times_out() {
    for response in [
        &b""[..],
        b"HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\nabc",
    ] {
        let url = stalled(response);
        let limit = std::time::Duration::from_millis(300);
        let start = std::time::Instant::now();
        let e = crate::manifest::download_within(&url, limit, 1000)
            .await
            .err()
            .unwrap();
        assert_eq!(
            e.to_string(),
            format!("Download failed: {url}\n  timed out")
        );
        assert!(start.elapsed() < std::time::Duration::from_secs(5));
    }
}

/// `latest` is installed without a version, and a release that isn't in it
/// only with one.
#[tokio::test]
async fn a_firmware_without_a_latest_needs_a_version() {
    let web = Web::start();
    web.airfrog_manifest();
    let release = serde_json::json!({ "version": "0.1.0", "image": { "url": "http://x/", "size": 1, "sha256": "" } });
    web.signed(
        "/firmware.json",
        &serde_json::json!({ "type": "firmware", "version": 1, "latest": {},
            "firmware": { "airfrog-mini": [release] } }),
    );
    let m = web.source().firmware().await.unwrap();
    assert!(m.release("airfrog-mini", None).is_none());
    assert!(m.release("airfrog-mini", Some("0.1.0")).is_some());
}

/// A server that sends a 200 response without a length, then bytes until
/// the client closes the connection.
fn endless() -> String {
    use std::io::{Read, Write};
    let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
    let url = format!("http://{}/f.bin", listener.local_addr().unwrap());
    std::thread::spawn(move || {
        let (mut stream, _) = listener.accept().unwrap();
        assert_ne!(stream.read(&mut [0; 1024]).unwrap(), 0);
        stream
            .write_all(b"HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n")
            .unwrap();
        while stream.write_all(&[0; 4096]).is_ok() {}
    });
    url
}

/// A download stops one byte past the size the manifest lists.
#[tokio::test]
async fn a_download_longer_than_listed_stops_past_its_size() {
    let file = crate::manifest::File {
        url: endless(),
        size: 10,
        sha256: "00".repeat(32),
    };
    let e = tokio::time::timeout(
        std::time::Duration::from_secs(10),
        crate::manifest::download_file(&file),
    )
    .await
    .expect("the download stops")
    .err()
    .unwrap();
    assert_eq!(
        e.to_string(),
        text::download::size_mismatch("f.bin", 10, 11)
    );

    // With a declared length the mismatch displays it.
    let web = Web::start();
    web.put("/g.bin", vec![1; 5000]);
    let file = crate::manifest::File {
        url: web.url("/g.bin"),
        size: 10,
        sha256: "00".repeat(32),
    };
    let e = crate::manifest::download_file(&file).await.err().unwrap();
    assert_eq!(
        e.to_string(),
        text::download::size_mismatch("g.bin", 10, 5000)
    );
}

#[tokio::test]
async fn a_manifest_over_1mb_is_invalid() {
    let web = Web::start();
    web.airfrog_manifest();
    let padding = "x".repeat(1024 * 1024);
    web.signed(
        "/firmware.json",
        &serde_json::json!({ "type": "firmware", "version": 1, "firmware": {}, "padding": padding }),
    );
    let e = web.source().firmware().await.err().unwrap();
    assert_eq!(
        e.to_string(),
        text::download::manifest_invalid(&web.url("/firmware.json"))
    );
}
