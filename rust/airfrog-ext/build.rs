// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! Writes `schema.rs`: the WAMR version from airfrog-v2's `wamr/version`, and
//! each Airfrog model's number and ESP-IDF target from airfrog-site's
//! `schema.toml`, which is in `SITE` or airfrog-site beside airfrog-v2. Sets
//! `AIRFROG_EXT_API_VERSION` to the version of `../airfrog-ext-api`.

use std::env;
use std::fmt::Write;
use std::fs;
use std::path::{Path, PathBuf};

fn read(path: &Path) -> String {
    println!("cargo:rerun-if-changed={}", path.display());
    fs::read_to_string(path).unwrap_or_else(|e| panic!("Can't read {}: {e}", path.display()))
}

fn main() {
    println!("cargo:rerun-if-env-changed=SITE");
    let v2 = PathBuf::from(env::var("CARGO_MANIFEST_DIR").unwrap()).join("../..");
    let site = env::var_os("SITE").map_or_else(|| v2.join("../airfrog-site"), PathBuf::from);

    let version = read(&v2.join("wamr/version"));
    let parts: Vec<u8> = version
        .trim()
        .split('.')
        .map(|part| part.parse().expect("wamr/version is MAJOR.MINOR.PATCH"))
        .collect();
    assert_eq!(parts.len(), 3, "wamr/version is MAJOR.MINOR.PATCH");

    let schema: toml::Table = read(&site.join("schema.toml"))
        .parse()
        .expect("schema.toml is TOML");
    let mut models = String::new();
    for model in schema["models"].as_array().expect("[[models]]") {
        let number = model["value"].as_integer().expect("a model's value");
        let chip = model["chip"].as_str().expect("a model's chip");
        let target = schema["chips"][chip]["target"]
            .as_str()
            .expect("a chip's target");
        writeln!(
            models,
            "    Model {{ number: {number}, target: {target:?} }},"
        )
        .unwrap();
    }

    let api: toml::Table = read(&v2.join("rust/airfrog-ext-api/Cargo.toml"))
        .parse()
        .expect("airfrog-ext-api's Cargo.toml is TOML");
    let api_version = api["package"]["version"]
        .as_str()
        .expect("airfrog-ext-api's version");
    println!("cargo:rustc-env=AIRFROG_EXT_API_VERSION={api_version}");

    let out = PathBuf::from(env::var("OUT_DIR").unwrap()).join("schema.rs");
    fs::write(
        out,
        format!(
            "pub const WAMR: Wamr = Wamr({parts:?});\n\
             pub const MODELS: &[Model] = &[\n{models}];\n"
        ),
    )
    .unwrap();
}
