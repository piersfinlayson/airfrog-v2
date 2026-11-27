// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Release keys in hex, as `AIRFROG_KEYS` contains them.  build.rs includes
// this file, so it doesn't use other crates.

/// The keys in `text`: Ed25519 public keys of 64 hex digits separated by
/// commas.  Fails on an invalid key, on no keys, and on two keys with the
/// same key ID, the key's first 8 bytes.
#[allow(dead_code)]
pub(crate) fn parse_keys(text: &str) -> Result<Vec<[u8; 32]>, String> {
    let mut keys: Vec<[u8; 32]> = Vec::new();
    for hex in text.split(',').map(str::trim) {
        let digit = |b: u8| (b as char).to_digit(16);
        let invalid = || format!("{hex} isn't 64 hex digits");
        if hex.len() != 64 {
            return Err(invalid());
        }
        let mut key = [0u8; 32];
        for (byte, pair) in key.iter_mut().zip(hex.as_bytes().chunks(2)) {
            let (high, low) = (digit(pair[0]), digit(pair[1]));
            *byte = (high.ok_or_else(invalid)? * 16 + low.ok_or_else(invalid)?) as u8;
        }
        if keys.iter().any(|k| k[..8] == key[..8]) {
            return Err(format!("two keys have the key ID {}", &hex[..16]));
        }
        keys.push(key);
    }
    Ok(keys)
}
