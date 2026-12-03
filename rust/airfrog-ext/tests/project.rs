// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! Tests for `airfrog-ext new` and `airfrog-ext api`.

use std::fs;
use std::io::Write;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};

use airfrog_ext::meta::Metadata;
use airfrog_ext::module;
use airfrog_ext::package;
use airfrog_ext::project::{self, API_VERSION, HEADERS, Lang, RUST_TARGET};
use airfrog_ext::wamrc::{WAMR, Wamrc};
use tempfile::TempDir;

const V2: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/../..");

/// The headers in their folders in airfrog-v2.
fn headers_in_v2() -> [(&'static str, Vec<u8>); 3] {
    let read = |path: &str| fs::read(Path::new(V2).join(path)).unwrap();
    [
        (
            "airfrog_ext.h",
            read("components/extensions/include/airfrog_ext.h"),
        ),
        (
            "airfrog_ext_impl.h",
            read("components/extensions/include/airfrog_ext_impl.h"),
        ),
        ("airfrog_awp.h", read("components/protocol/airfrog_awp.h")),
    ]
}

fn files(dir: &Path) -> Vec<String> {
    let mut files = Vec::new();
    let mut dirs = vec![dir.to_owned()];
    while let Some(next) = dirs.pop() {
        for entry in fs::read_dir(next).unwrap() {
            let path = entry.unwrap().path();
            if path.is_dir() {
                dirs.push(path);
            } else {
                let relative = path.strip_prefix(dir).unwrap();
                files.push(relative.to_string_lossy().into_owned());
            }
        }
    }
    files.sort();
    files
}

/// A new project's directory.
fn new(parent: &Path, name: &str, lang: Lang) -> PathBuf {
    project::new(parent, name, lang).unwrap();
    parent.join(name)
}

fn metadata(dir: &Path) -> Metadata {
    Metadata::parse(fs::read(dir.join("extension-meta.json")).unwrap()).unwrap()
}

#[test]
fn a_c_project_contains_the_headers_from_their_folders() {
    let parent = TempDir::new().unwrap();
    let written = project::new(parent.path(), "watchdog", Lang::C).unwrap();
    assert_eq!(
        written,
        [
            "README.md",
            "extension-meta.json",
            "Makefile",
            "src/main.c",
            "include/airfrog_ext.h",
            "include/airfrog_ext_impl.h",
            "include/airfrog_awp.h",
        ]
    );
    let dir = parent.path().join("watchdog");
    assert_eq!(
        files(&dir),
        [
            "Makefile",
            "README.md",
            "extension-meta.json",
            "include/airfrog_awp.h",
            "include/airfrog_ext.h",
            "include/airfrog_ext_impl.h",
            "src/main.c",
        ]
    );
    for (file, bytes) in headers_in_v2() {
        assert_eq!(
            fs::read(dir.join("include").join(file)).unwrap(),
            bytes,
            "{file}"
        );
    }
    let metadata = metadata(&dir);
    assert_eq!(metadata.name, "watchdog");
    assert_eq!(
        metadata.build_output.as_deref(),
        Some("build/watchdog.wasm")
    );
    let makefile = fs::read_to_string(dir.join("Makefile")).unwrap();
    assert!(makefile.contains("\nOUT := build/watchdog.wasm\n"));
    assert!(makefile.contains("$(WASI_SDK)/bin/clang"));
    assert!(
        !fs::read_to_string(dir.join("src/main.c"))
            .unwrap()
            .contains("{{")
    );
}

#[test]
fn a_rust_project_depends_on_this_airfrog_ext_api() {
    let parent = TempDir::new().unwrap();
    let written = project::new(parent.path(), "my-watchdog", Lang::Rust).unwrap();
    assert_eq!(
        written,
        [
            "README.md",
            "extension-meta.json",
            "Cargo.toml",
            ".cargo/config.toml",
            "src/lib.rs"
        ]
    );
    let dir = parent.path().join("my-watchdog");
    assert_eq!(
        files(&dir),
        [
            ".cargo/config.toml",
            "Cargo.toml",
            "README.md",
            "extension-meta.json",
            "src/lib.rs"
        ]
    );
    let config: toml::Table = fs::read_to_string(dir.join(".cargo/config.toml"))
        .unwrap()
        .parse()
        .unwrap();
    assert_eq!(config["build"]["target"].as_str(), Some(RUST_TARGET));
    assert!(config["target"].get(RUST_TARGET).is_some());
    let cargo: toml::Table = fs::read_to_string(dir.join("Cargo.toml"))
        .unwrap()
        .parse()
        .unwrap();
    assert_eq!(cargo["package"]["name"].as_str(), Some("my-watchdog"));
    assert_eq!(
        cargo["dependencies"]["airfrog-ext-api"].as_str(),
        Some(API_VERSION)
    );
    let api: toml::Table =
        fs::read_to_string(Path::new(V2).join("rust/airfrog-ext-api/Cargo.toml"))
            .unwrap()
            .parse()
            .unwrap();
    assert_eq!(api["package"]["version"].as_str(), Some(API_VERSION));
    let metadata = metadata(&dir);
    assert_eq!(metadata.name, "my-watchdog");
    assert_eq!(
        metadata.build_output.as_deref(),
        Some("target/wasm32-unknown-unknown/release/my_watchdog.wasm")
    );
    let text = String::from_utf8(metadata.bytes).unwrap();
    assert!(text.contains("\"display_name\": \"My Watchdog\""));
}

#[test]
fn a_project_needs_a_valid_new_name() {
    let parent = TempDir::new().unwrap();
    assert_eq!(
        project::new(parent.path(), "My_Ext", Lang::C).unwrap_err(),
        "Extension name must be 1 to 32 lowercase letters, digits and hyphens, not starting or ending with a hyphen."
    );
    project::new(parent.path(), "hello", Lang::C).unwrap();
    assert_eq!(
        project::new(parent.path(), "hello", Lang::Rust).unwrap_err(),
        "hello already exists."
    );
    let error = project::new(&parent.path().join("missing"), "hello", Lang::C).unwrap_err();
    assert!(error.starts_with("Can't create hello: "), "{error}");
    assert!(!parent.path().join("My_Ext").exists());
    assert!(!parent.path().join("hello/Cargo.toml").exists());
}

#[test]
fn api_replaces_a_c_projects_headers() {
    let parent = TempDir::new().unwrap();
    let dir = new(parent.path(), "hello", Lang::C);
    for (file, _) in HEADERS {
        fs::write(dir.join("include").join(file), "old").unwrap();
    }
    assert_eq!(
        project::api(&dir).unwrap(),
        [
            "include/airfrog_ext.h",
            "include/airfrog_ext_impl.h",
            "include/airfrog_awp.h"
        ]
    );
    for (file, bytes) in headers_in_v2() {
        assert_eq!(
            fs::read(dir.join("include").join(file)).unwrap(),
            bytes,
            "{file}"
        );
    }
}

#[test]
fn api_fails_outside_a_c_project() {
    let parent = TempDir::new().unwrap();
    let dir = new(parent.path(), "hello", Lang::Rust);
    assert_eq!(
        project::api(&dir).unwrap_err(),
        format!("This is a Rust project. Update airfrog-ext-api in Cargo.toml to {API_VERSION}.")
    );
    assert_eq!(
        project::api(parent.path()).unwrap_err(),
        "This directory doesn't contain include/airfrog_ext.h. Use airfrog-ext api in a C project's directory."
    );
    assert!(!dir.join("include").exists());
}

/// `new`'s README, with the build section of each language.
#[test]
fn a_new_projects_readme() {
    let readme = |build: &str| {
        format!(
            "# watchdog

See https://github.com/piersfinlayson/airfrog-extensions/blob/main/DEVELOPING.md to develop the extension.

## Build

{build}
## Package

Requires wamrc. See https://github.com/piersfinlayson/airfrog-v2/blob/main/rust/airfrog-ext/README.md.

```
airfrog-ext package
```

This creates watchdog-0.1.0.afx.

## Install

```
airfrog extension install --file watchdog-0.1.0.afx
```

An .afx file can only be installed over serial or the Airfrog Access Point started with the recovery button.

## Publish

See https://github.com/piersfinlayson/airfrog-extensions/blob/main/CONTRIBUTIONS.md.
"
        )
    };
    for (lang, build) in [
        (
            Lang::C,
            "Requires wasi-sdk.

```
make WASI_SDK=DIR
```

DIR is the wasi-sdk directory.
",
        ),
        (
            Lang::Rust,
            "Requires the wasm32-unknown-unknown target.

```
rustup target add wasm32-unknown-unknown
cargo build --release
```
",
        ),
    ] {
        let parent = TempDir::new().unwrap();
        let dir = new(parent.path(), "watchdog", lang);
        assert_eq!(
            fs::read_to_string(dir.join("README.md")).unwrap(),
            readme(build),
            "{lang:?}"
        );
    }
}

/// `new`'s and `api`'s output.
#[test]
fn new_and_api_list_the_files() {
    let parent = TempDir::new().unwrap();
    let run = |dir: &Path, args: &[&str]| {
        let output = Command::new(env!("CARGO_BIN_EXE_airfrog-ext"))
            .current_dir(dir)
            .args(args)
            .output()
            .unwrap();
        assert!(output.status.success(), "{output:?}");
        String::from_utf8(output.stdout).unwrap()
    };
    assert_eq!(
        run(parent.path(), &["new", "watchdog", "--lang", "rust"]),
        "Created watchdog:\n  README.md\n  extension-meta.json\n  Cargo.toml\n  .cargo/config.toml\n  src/lib.rs\nSee watchdog/README.md.\n"
    );
    run(parent.path(), &["new", "hello", "--lang", "c"]);
    assert_eq!(
        run(&parent.path().join("hello"), &["api"]),
        "Updated:\n  include/airfrog_ext.h\n  include/airfrog_ext_impl.h\n  include/airfrog_awp.h\n"
    );
}

/// A wamrc that writes "aot" as the compiled module.
fn fake_wamrc(dir: &Path) -> Wamrc {
    let path = dir.join("wamrc");
    write_script(
        &path,
        &format!(
            "#!/bin/sh\ncase \"$1\" in\n--version) echo 'wamrc {WAMR}' ;;\n--help) echo '--enable-termination-checks' ;;\n\
             *) while [ \"$1\" != -o ]; do shift; done; printf aot > \"$2\" ;;\nesac\n"
        ),
    );
    Wamrc::new(path)
}

/// Writes the executable script at `path` from a `sh` child. Tests run in
/// parallel threads, and a process another test starts inherits any file this
/// process has open for writing until it execs. Linux won't run a file that is
/// open for writing ("Text file busy"), so this process never opens it.
fn write_script(path: &Path, script: &str) {
    let mut sh = Command::new("sh")
        .args(["-c", "cat > \"$0\" && chmod 755 \"$0\""])
        .arg(path)
        .stdin(Stdio::piped())
        .spawn()
        .unwrap();
    sh.stdin
        .take()
        .unwrap()
        .write_all(script.as_bytes())
        .unwrap();
    assert!(sh.wait().unwrap().success());
}

/// Runs `lang`'s build command in `dir`, with DIR replaced by `wasi_sdk`.
fn build(dir: &Path, lang: Lang, wasi_sdk: &str) {
    let command = lang.build_command().replace("DIR", wasi_sdk);
    let mut words = command.split(' ');
    let program = match words.next().unwrap() {
        "cargo" => std::env::var("CARGO").unwrap_or_else(|_| "cargo".into()),
        program => program.into(),
    };
    let status = Command::new(program)
        .current_dir(dir)
        .env_remove("RUSTFLAGS")
        .env_remove("CARGO_ENCODED_RUSTFLAGS")
        .env_remove("CARGO_BUILD_TARGET")
        .args(words)
        .status()
        .unwrap();
    assert!(status.success(), "{command}");
}

/// Builds a new Rust project with the command its README displays and
/// packages it. Cargo configuration in the directory above uses airfrog-ext-api from
/// this tree in place of crates.io's.
#[test]
fn a_new_rust_project_builds_and_packages() {
    let parent = TempDir::new().unwrap();
    let dir = new(parent.path(), "hello", Lang::Rust);
    let api = Path::new(V2).join("rust/airfrog-ext-api");
    fs::create_dir(parent.path().join(".cargo")).unwrap();
    fs::write(
        parent.path().join(".cargo/config.toml"),
        format!(
            "[net]\noffline = true\n\n[patch.crates-io]\nairfrog-ext-api = {{ path = {:?} }}\n",
            api.display().to_string()
        ),
    )
    .unwrap();
    build(&dir, Lang::Rust, "");
    let wasm = fs::read(dir.join(format!("target/{RUST_TARGET}/release/hello.wasm"))).unwrap();
    let module = module::check(&wasm).unwrap();
    assert!(module.ram > 8192 && module.ram < 16384, "{module:?}");
    let tools = TempDir::new().unwrap();
    let path = package::package(&dir, &fake_wamrc(tools.path())).unwrap();
    assert_eq!(package::read(&path).unwrap().1, Some(wasm));
}

/// Builds a new C project with the command its README displays, with the clang in
/// WASI_SDK/bin, and packages it.
#[test]
#[ignore = "requires WASI_SDK, a directory with bin/clang and bin/wasm-ld for wasm32"]
fn a_new_c_project_builds_and_packages() {
    let parent = TempDir::new().unwrap();
    let dir = new(parent.path(), "hello", Lang::C);
    build(&dir, Lang::C, &std::env::var("WASI_SDK").unwrap());
    let wasm = fs::read(dir.join("build/hello.wasm")).unwrap();
    module::check(&wasm).unwrap();
    let tools = TempDir::new().unwrap();
    package::package(&dir, &fake_wamrc(tools.path())).unwrap();
}
