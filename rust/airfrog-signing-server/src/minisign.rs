// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! minisign signature files with legacy Ed25519 signatures. `README.md`
//! specifies them.

use base64ct::{Base64, Encoding};

/// minisign's signature algorithm for an Ed25519 signature of the file
/// itself.
pub const LEGACY: &[u8; 2] = b"Ed";

/// The untrusted comment of every signature file.
pub const UNTRUSTED_COMMENT: &str = "signature from the Airfrog signing server";

/// A key's 8-byte ID: the first 8 bytes of its public key.
pub fn key_id(public: &[u8; 32]) -> [u8; 8] {
    public[..8].try_into().unwrap()
}

/// The trusted comment of a file of kind `file`, `manifest`, `firmware` or
/// `extension`, signed at `timestamp`, in seconds since 1970.
pub fn trusted_comment(timestamp: u64, file: &str) -> String {
    format!("timestamp:{timestamp}\tfile:{file}")
}

/// What the global signature signs: the signature, then the trusted comment.
pub fn global_message(signature: &[u8; 64], trusted: &str) -> Vec<u8> {
    [signature.as_slice(), trusted.as_bytes()].concat()
}

/// The signature file of `signature`, made by key `public`, with its trusted
/// comment `trusted` and `global`, the signature of
/// [`global_message`].
pub fn file(public: &[u8; 32], signature: &[u8; 64], trusted: &str, global: &[u8; 64]) -> String {
    let signed = [LEGACY.as_slice(), &key_id(public), signature].concat();
    format!(
        "untrusted comment: {UNTRUSTED_COMMENT}\n{}\ntrusted comment: {trusted}\n{}\n",
        Base64::encode_string(&signed),
        Base64::encode_string(global)
    )
}
