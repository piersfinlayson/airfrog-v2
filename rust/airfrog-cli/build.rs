// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// Fails the build when `AIRFROG_KEYS` isn't a valid list of release keys.

include!("src/keys.rs");

fn main() {
    println!("cargo:rerun-if-env-changed=AIRFROG_KEYS");
    println!("cargo:rerun-if-changed=src/keys.rs");
    if let Ok(keys) = std::env::var("AIRFROG_KEYS")
        && let Err(e) = parse_keys(&keys)
    {
        eprintln!("AIRFROG_KEYS: {e}");
        std::process::exit(1);
    }
}
