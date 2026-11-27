// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! `airfrog-ext`, which makes, packages and publishes Airfrog extensions.

use std::fs;
use std::path::Path;

use url::Url;

pub mod image;
pub mod meta;
pub mod module;
pub mod package;
pub mod project;
pub mod repository;
pub mod wamrc;

use image::Image;
use meta::Metadata;
use wamrc::{MODELS, WAMR, Wamrc};

/// The extension images of `metadata`'s extension, whose WASM module is
/// `wasm`. Checks the module and compiles it for every model.
pub fn images(
    metadata: &Metadata,
    wasm: Option<&[u8]>,
    wamrc: &Wamrc,
) -> Result<Vec<Image>, String> {
    let Some(wasm) = wasm else {
        return Ok(vec![Image::without_module(metadata)]);
    };
    module::check(wasm)?;
    compile(metadata, wasm, wamrc)
}

/// The extension images of `metadata`'s extension, with WASM module `wasm`
/// compiled for every model. The module isn't checked.
pub fn compile(metadata: &Metadata, wasm: &[u8], wamrc: &Wamrc) -> Result<Vec<Image>, String> {
    MODELS
        .iter()
        .map(|&model| {
            let module = wamrc.compile(wasm, model)?;
            Ok(Image::new(model.number, WAMR, metadata, &module))
        })
        .collect()
}

/// The repository's address: the directory of `EXTENSIONS_MANIFEST` in
/// `site`'s `urls.toml`.
pub fn repository_url(site: &Path) -> Result<Url, String> {
    let path = site.join("urls.toml");
    let fail = |error: &dyn std::fmt::Display| format!("Can't read {}: {error}.", path.display());
    let text = fs::read_to_string(&path).map_err(|e| fail(&e))?;
    let table: toml::Table = text.parse().map_err(|e| fail(&e))?;
    let entry = |name: &str, field: &str| {
        table
            .get(name)
            .and_then(|entry| entry.get(field))
            .and_then(toml::Value::as_str)
            .ok_or_else(|| fail(&format!("{name} doesn't have {field}")))
    };
    let host = entry(entry("EXTENSIONS_MANIFEST", "host")?, "url")?;
    let list = entry("EXTENSIONS_MANIFEST", "path")?;
    Url::parse(host)
        .and_then(|host| host.join(list))
        .and_then(|list| list.join("./"))
        .map_err(|e| fail(&e))
}
