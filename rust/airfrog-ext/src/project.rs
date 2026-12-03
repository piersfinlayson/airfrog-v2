// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! Extension projects in C and Rust, made from `templates/`, and the WASM API
//! headers of a C project.

use std::fs;
use std::io;
use std::path::Path;

use crate::meta;

/// A project's language.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Lang {
    C,
    Rust,
}

impl Lang {
    /// The command that builds a new project's WASM module, in its
    /// directory. For C, DIR is wasi-sdk's directory.
    pub fn build_command(self) -> &'static str {
        match self {
            Lang::C => "make WASI_SDK=DIR",
            Lang::Rust => "cargo build --release",
        }
    }
}

/// The Rust target a Rust project builds for.
pub const RUST_TARGET: &str = "wasm32-unknown-unknown";

macro_rules! from_v2 {
    ($path:literal) => {
        include_str!(concat!(env!("CARGO_MANIFEST_DIR"), "/../../", $path))
    };
}

macro_rules! template {
    ($path:literal) => {
        include_str!(concat!(env!("CARGO_MANIFEST_DIR"), "/templates/", $path))
    };
}

/// The WASM API headers, by file name.
pub const HEADERS: [(&str, &str); 3] = [
    (
        "airfrog_ext.h",
        from_v2!("components/extensions/include/airfrog_ext.h"),
    ),
    (
        "airfrog_ext_impl.h",
        from_v2!("components/extensions/include/airfrog_ext_impl.h"),
    ),
    (
        "airfrog_awp.h",
        from_v2!("components/protocol/airfrog_awp.h"),
    ),
];

/// The airfrog-ext-api version a new Rust project depends on.
pub const API_VERSION: &str = env!("AIRFROG_EXT_API_VERSION");

/// A new project's README.
pub const README: &str = "README.md";

/// A C project's header directory.
pub const INCLUDE: &str = "include";

/// Makes the project of extension `name` in `parent/name`. Returns its
/// files' paths in the project.
pub fn new(parent: &Path, name: &str, lang: Lang) -> Result<Vec<String>, String> {
    meta::check_name(name)?;
    let build_output = match lang {
        Lang::C => format!("build/{name}.wasm"),
        Lang::Rust => format!(
            "target/{RUST_TARGET}/release/{}.wasm",
            name.replace('-', "_")
        ),
    };
    let display_name = name
        .split('-')
        .map(|word| {
            let mut chars = word.chars();
            chars.next().map_or_else(String::new, |first| {
                first.to_ascii_uppercase().to_string() + chars.as_str()
            })
        })
        .collect::<Vec<_>>()
        .join(" ");
    let fill = |text: &str| {
        text.replace("{{name}}", name)
            .replace("{{display_name}}", &display_name)
            .replace("{{build_output}}", &build_output)
            .replace("{{api_version}}", API_VERSION)
            .replace("{{target}}", RUST_TARGET)
    };
    let metadata = fill(template!("extension-meta.json"));
    let version = serde_json::from_str::<serde_json::Value>(&metadata)
        .ok()
        .and_then(|fields| fields["version"].as_str().map(str::to_owned))
        .expect("the template's extension metadata has a version");
    let build = match lang {
        Lang::C => template!("c/build.md"),
        Lang::Rust => template!("rust/build.md"),
    };
    let readme = fill(&template!("README.md").replace("{{build}}", build))
        .replace("{{build_command}}", lang.build_command())
        .replace("{{version}}", &version);
    let mut files = vec![
        (README.to_owned(), readme),
        (meta::FILE.to_owned(), metadata),
    ];
    match lang {
        Lang::C => {
            files.push(("Makefile".into(), fill(template!("c/Makefile"))));
            files.push(("src/main.c".into(), fill(template!("c/main.c"))));
            for (file, text) in HEADERS {
                files.push((format!("{INCLUDE}/{file}"), text.into()));
            }
        }
        Lang::Rust => {
            // A template named Cargo.toml would be a package in this crate.
            files.push(("Cargo.toml".into(), fill(template!("rust/Cargo.toml.in"))));
            files.push((
                ".cargo/config.toml".into(),
                fill(template!("rust/config.toml")),
            ));
            files.push(("src/lib.rs".into(), fill(template!("rust/lib.rs"))));
        }
    }

    let dir = parent.join(name);
    fs::create_dir(&dir).map_err(|error| match error.kind() {
        io::ErrorKind::AlreadyExists => format!("{name} already exists."),
        _ => format!("Can't create {name}: {error}."),
    })?;
    let mut written = Vec::new();
    for (file, text) in files {
        write(&dir.join(&file), text.as_bytes())?;
        written.push(file);
    }
    Ok(written)
}

/// Updates the WASM API headers of the C project in `dir`. Returns their
/// paths in the project.
pub fn api(dir: &Path) -> Result<Vec<String>, String> {
    let include = dir.join(INCLUDE);
    if !include.join(HEADERS[0].0).is_file() {
        return Err(if dir.join("Cargo.toml").is_file() {
            format!(
                "This is a Rust project. Update airfrog-ext-api in Cargo.toml to {API_VERSION}."
            )
        } else {
            format!(
                "This directory doesn't contain {INCLUDE}/{}. Use airfrog-ext api in a C project's directory.",
                HEADERS[0].0
            )
        });
    }
    let mut written = Vec::new();
    for (file, text) in HEADERS {
        write(&include.join(file), text.as_bytes())?;
        written.push(format!("{INCLUDE}/{file}"));
    }
    Ok(written)
}

fn write(path: &Path, bytes: &[u8]) -> Result<(), String> {
    path.parent()
        .map_or(Ok(()), fs::create_dir_all)
        .and_then(|()| fs::write(path, bytes))
        .map_err(|error| format!("Can't write {}: {error}.", path.display()))
}
