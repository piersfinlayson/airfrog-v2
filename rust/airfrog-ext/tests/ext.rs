// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! Tests for the extension image layout, the extension metadata rules,
//! packaging and publishing.

use std::fs::{self, File};
use std::io::{Read, Write};
use std::path::Path;

use airfrog_ext::image::{Image, Wamr};
use airfrog_ext::meta::Metadata;
use airfrog_ext::package;
use airfrog_ext::repository::{LIST, Repository};
use airfrog_ext::repository_url;
use airfrog_ext::wamrc::Wamrc;
use serde_json::{Value, json};
use sha2::{Digest, Sha256};
use tempfile::TempDir;
use url::Url;
use zip::ZipArchive;

const BASE: &str = "https://extensions.example.com/";

/// Valid extension metadata, with its fields in an order serde_json wouldn't
/// sort them in.
fn metadata() -> Value {
    json!({
        "name": "hello",
        "display_name": "Hello",
        "version": "1.0.0",
        "description": "Says hello",
        "author": "Ada Lovelace",
        "contact": "https://github.com/ada",
        "source": "https://github.com/ada/hello",
        "homepage": "https://ada.github.io/hello/about/",
        "license": "MIT",
        "firmware": [],
        "ui": "https://ada.github.io/hello/"
    })
}

fn text(value: &Value) -> Vec<u8> {
    serde_json::to_vec_pretty(value).unwrap()
}

/// `value` with `field` set to `new`, or removed when `new` is null.
fn with(value: &Value, field: &str, new: Value) -> Value {
    let mut value = value.clone();
    let map = value.as_object_mut().unwrap();
    if new.is_null() {
        map.remove(field);
    } else {
        map.insert(field.into(), new);
    }
    value
}

fn parse(value: &Value) -> Result<Metadata, String> {
    Metadata::parse(text(value))
}

fn hex(bytes: &[u8]) -> String {
    Sha256::digest(bytes)
        .iter()
        .map(|b| format!("{b:02x}"))
        .collect()
}

/// A wamrc that doesn't exist. An extension without a module doesn't run it.
fn no_wamrc() -> Wamrc {
    Wamrc::new("/nonexistent/wamrc".into())
}

fn u32_at(bytes: &[u8], offset: usize) -> usize {
    u32::from_le_bytes(bytes[offset..offset + 4].try_into().unwrap()) as usize
}

// ---------------------------------------------------------------------------
// Extension images
// ---------------------------------------------------------------------------

#[test]
fn an_image_without_a_module_is_the_header_then_the_metadata() {
    let metadata = parse(&metadata()).unwrap();
    let image = Image::without_module(&metadata);
    assert_eq!((image.model, image.wamr), (0, Wamr::NONE));
    let b = &image.bytes;
    assert_eq!(&b[0..4], b"AFXI");
    assert_eq!(&b[4..6], &[0, 0], "model");
    assert_eq!(&b[6..8], &[0, 0], "reserved");
    assert_eq!(&b[8..11], &[0, 0, 0], "wamr");
    assert_eq!(b[11], 0, "reserved");
    assert_eq!(&b[28..30], &5u16.to_le_bytes(), "name length");
    assert_eq!(&b[30..35], b"hello");
    let (metadata_offset, metadata_len) = (u32_at(b, 12), u32_at(b, 16));
    assert_eq!(metadata_offset, 28 + 2 + 5);
    assert_eq!(
        &b[metadata_offset..metadata_offset + metadata_len],
        &metadata.bytes[..]
    );
    assert_eq!(u32_at(b, 20), b.len(), "module_offset");
    assert_eq!(u32_at(b, 24), 0, "module_len");
    assert_eq!(image.sha256(), hex(b));
}

#[test]
fn the_metadata_in_an_image_is_the_file_unchanged() {
    let bytes = b"{\"name\":\"a\",  \"display_name\":\"A\",\"version\":\"0.1.0\",\"description\":\"d\",\"author\":\"x\",\"contact\":\"x@example.com\",\"source\":\"https://example.com/a\",\"homepage\":\"https://example.com/a/about/\",\"license\":\"MIT\",\"firmware\":[\"ONE_ROM\"],\"ui\":\"https://example.com/a/\"}\n".to_vec();
    let metadata = Metadata::parse(bytes.clone()).unwrap();
    let image = Image::without_module(&metadata);
    assert!(image.bytes.ends_with(&bytes));
    assert_eq!(&image.bytes[28..31], &[1, 0, b'a']);
}

// ---------------------------------------------------------------------------
// Extension metadata
// ---------------------------------------------------------------------------

#[test]
fn valid_metadata_is_accepted() {
    let good = metadata();
    for value in [
        good.clone(),
        with(&good, "name", json!("a")),
        with(&good, "name", json!("a".repeat(32))),
        with(&good, "name", json!("one-rom-2")),
        with(&good, "version", json!("1.0.0-rc.1")),
        with(&good, "version", json!("1.0.0+build.5")),
        with(&good, "contact", json!("ada@example.com")),
        with(&good, "contact", json!("http://example.com/ada")),
        with(&good, "firmware", json!(["ONE_ROM", "ONE_ROM_LAB"])),
        with(&good, "ui", json!("https://example.com:8443/hello/?x=1")),
        with(&good, "ui", json!("http://127.0.0.1:8000/hello/")),
        with(&good, "ui", json!("http://127.0.0.1/")),
        with(&good, "ui", json!("http://localhost:5173/a/b/?x=1")),
    ] {
        parse(&value).unwrap_or_else(|e| panic!("{value}: {e}"));
    }
}

#[test]
fn invalid_metadata_is_refused() {
    let good = metadata();
    let mut values = vec![
        with(&good, "extra", json!(1)),
        with(&good, "ui", Value::Null),
        with(&good, "version", json!("1.0")),
        with(&good, "version", json!("v1.0.0")),
        with(&good, "version", json!("01.0.0")),
        with(&good, "display_name", json!(" ")),
        with(&good, "description", json!("")),
        with(&good, "description", json!("two\nlines")),
        with(&good, "author", json!("")),
        with(&good, "license", json!("")),
        with(&good, "source", json!("github.com/ada/hello")),
        with(&good, "homepage", json!("ada.github.io/hello/")),
        with(&good, "homepage", json!("http://ada.github.io/hello/")),
        with(&good, "homepage", json!("http://localhost:8000/hello/")),
        with(&good, "contact", json!("ada")),
        with(&good, "contact", json!("ada@localhost")),
        with(&good, "contact", json!("ada @example.com")),
        with(&good, "firmware", json!(["NONE"])),
        with(&good, "firmware", json!(["One ROM"])),
        with(&good, "firmware", json!(["ONE_ROM", "ONE_ROM"])),
        with(&good, "firmware", json!("ONE_ROM")),
        with(&good, "ui", json!("http://ada.github.io/hello/")),
        with(&good, "ui", json!("https:///hello/")),
        with(&good, "ui", json!("https://ada.github .io/hello/")),
        with(&good, "ui", json!("ada.github.io/hello/")),
        with(&good, "build_output", json!("")),
        with(&good, "ui", json!("http://127.0.0.2/hello/")),
        with(&good, "ui", json!("http://localhost.example.com/hello/")),
        with(&good, "ui", json!("http://127.0.0.1.example.com/hello/")),
        with(&good, "ui", json!("http://localhost@example.com/hello/")),
        with(&good, "ui", json!("http://[::1]/hello/")),
        with(&good, "ui", json!("ftp://127.0.0.1/hello/")),
        with(&good, "ui", json!("http://127.0.0.1 /hello/")),
    ];
    for name in ["", "-a", "a-", "Hello", "a_b", "a.b", "é", &"a".repeat(33)] {
        values.push(with(&good, "name", json!(name)));
    }
    for field in [
        "name",
        "display_name",
        "version",
        "description",
        "author",
        "contact",
        "source",
        "homepage",
        "license",
        "firmware",
    ] {
        values.push(with(&good, field, Value::Null));
    }
    for value in values {
        assert!(parse(&value).is_err(), "{value}");
    }
}

#[test]
fn a_metadata_failure_states_the_field() {
    let good = metadata();
    for (value, failure) in [
        (
            with(&good, "author", json!("")),
            "The author field in extension-meta.json is empty.",
        ),
        (
            with(&good, "build_output", json!("")),
            "The build_output field in extension-meta.json is empty.",
        ),
        (
            with(&good, "firmware", json!(["ONE_ROM", "ONE_ROM"])),
            "extension-meta.json lists target firmware ONE_ROM twice.",
        ),
        (
            with(&good, "source", json!("github.com/ada/hello")),
            "The source field in extension-meta.json must be an https:// address.",
        ),
        (
            with(&good, "homepage", json!("github.com/ada/hello")),
            "The homepage field in extension-meta.json must be an https:// address.",
        ),
        (
            with(&good, "homepage", Value::Null),
            "extension-meta.json isn't valid: missing field `homepage`.",
        ),
        (
            with(&good, "ui", json!("http://example.org")),
            "The ui field in extension-meta.json must be an https:// address, http://127.0.0.1 or http://localhost.",
        ),
        (
            with(&good, "name", json!("My Ext")),
            "Extension name must be 1 to 32 lowercase letters, digits and hyphens, not starting or ending with a hyphen.",
        ),
        (
            with(&good, "version", json!("1.0")),
            "The version field in extension-meta.json must be a semantic version, for example 1.0.0.",
        ),
        (
            with(&good, "description", json!("two\nlines")),
            "The description field in extension-meta.json must be a single line.",
        ),
        (
            with(&good, "firmware", json!(["onerom"])),
            "extension-meta.json lists unknown target firmware onerom. It must be ONE_ROM or ONE_ROM_LAB.",
        ),
        (
            with(&good, "contact", json!("x")),
            "The contact field in extension-meta.json must be an email address or URL.",
        ),
    ] {
        assert_eq!(parse(&value).unwrap_err(), failure, "{value}");
    }
    // `with` removes a field set to null.
    let neither = with(&good, "ui", Value::Null);
    assert_eq!(
        parse(&neither).unwrap_err(),
        "extension-meta.json must have either a ui or build_output field."
    );
}

#[test]
fn a_list_that_isnt_valid_isnt_opened() {
    let dir = repository();
    fs::write(dir.path().join("manifest.json"), "{").unwrap();
    let error = Repository::open(dir.path()).map(|_| ()).unwrap_err();
    assert!(
        error.starts_with("Invalid extensions manifest (") && error.ends_with(")."),
        "{error}"
    );
}

#[test]
fn published_metadata_is_accepted_without_a_homepage() {
    let good = metadata();
    Metadata::parse_published(text(&with(&good, "homepage", Value::Null))).unwrap();
    let bad = with(&good, "homepage", json!("http://example.com/"));
    assert!(Metadata::parse_published(text(&bad)).is_err());
}

/// `build_output` and `ui` are absent or text. Null fails.
#[test]
fn a_null_build_output_or_ui_is_refused() {
    let good = String::from_utf8(text(&metadata())).unwrap();
    for field in ["\"build_output\": null", "\"ui\": null"] {
        let bytes = good.replacen("\"name\"", &format!("{field}, \"name\""), 1);
        let error = Metadata::parse(bytes.into_bytes()).unwrap_err();
        assert!(
            error.starts_with("extension-meta.json isn't valid: invalid type: null"),
            "{error}"
        );
    }
}

#[test]
fn a_repeated_field_or_text_that_isnt_utf8_is_refused() {
    let good = String::from_utf8(text(&metadata())).unwrap();
    let repeated = good.replacen(
        "\"name\": \"hello\",",
        "\"name\": \"hello\", \"name\": \"hi\",",
        1,
    );
    assert_ne!(repeated, good);
    assert!(Metadata::parse(repeated.into_bytes()).is_err());
    let mut bytes = good.into_bytes();
    let at = bytes.iter().position(|b| *b == b'H').unwrap();
    bytes[at] = 0xff;
    assert!(Metadata::parse(bytes).is_err());
}

#[test]
fn metadata_is_at_most_2048_bytes() {
    let mut bytes = text(&metadata());
    bytes.resize(2048, b' ');
    Metadata::parse(bytes.clone()).unwrap();
    bytes.push(b' ');
    assert_eq!(
        Metadata::parse(bytes).unwrap_err(),
        "extension-meta.json is 2049 bytes. The limit is 2048."
    );
}

// ---------------------------------------------------------------------------
// Extension packages
// ---------------------------------------------------------------------------

/// Writes `value` as `dir`'s extension metadata and packages it.
fn package_in(dir: &Path, value: &Value) -> Result<std::path::PathBuf, String> {
    fs::write(dir.join("extension-meta.json"), text(value)).unwrap();
    package::package(dir, &no_wamrc())
}

#[test]
fn a_package_contains_the_metadata_and_the_image() {
    let dir = TempDir::new().unwrap();
    let path = package_in(dir.path(), &metadata()).unwrap();
    assert_eq!(path, dir.path().join("hello-1.0.0.afx"));
    let mut zip = ZipArchive::new(File::open(&path).unwrap()).unwrap();
    let mut names: Vec<_> = zip.file_names().map(|n| n.unwrap().into_owned()).collect();
    names.sort();
    assert_eq!(
        names,
        ["extension-meta.json", "images/model-0-wamr-0.0.0.bin"]
    );
    let mut read = |name: &str| {
        let mut bytes = Vec::new();
        zip.by_name(name).unwrap().read_to_end(&mut bytes).unwrap();
        bytes
    };
    let metadata = text(&metadata());
    assert_eq!(read("extension-meta.json"), metadata);
    let image = Image::without_module(&Metadata::parse(metadata).unwrap());
    assert_eq!(read("images/model-0-wamr-0.0.0.bin"), image.bytes);
    assert_eq!(package::read(&path).unwrap().0.name, "hello");
}

#[test]
fn an_extension_with_a_module_isnt_packaged_without_its_wasm_file() {
    let dir = TempDir::new().unwrap();
    let value = with(&metadata(), "build_output", json!("build/hello.wasm"));
    let error = package_in(dir.path(), &value).unwrap_err();
    assert!(error.starts_with("Can't read "), "{error}");
    let value = with(&value, "ui", Value::Null);
    assert!(package_in(dir.path(), &value).is_err());
    assert!(!dir.path().join("hello-1.0.0.afx").exists());
}

#[test]
fn a_package_with_a_wasm_file_and_no_build_output_isnt_read() {
    let dir = TempDir::new().unwrap();
    let path = dir.path().join("hello-1.0.0.afx");
    let mut zip = zip::ZipWriter::new(File::create(&path).unwrap());
    let options = zip::write::SimpleFileOptions::default();
    zip.start_file("extension-meta.json", options).unwrap();
    zip.write_all(&text(&metadata())).unwrap();
    zip.start_file("extension.wasm", options).unwrap();
    zip.write_all(b"\0asm").unwrap();
    zip.finish().unwrap();
    assert_eq!(
        package::read(&path).unwrap_err(),
        format!(
            "{} contains extension.wasm but its extension-meta.json doesn't have build_output.",
            path.display()
        )
    );
}

// ---------------------------------------------------------------------------
// Publishing
// ---------------------------------------------------------------------------

/// A repository with an empty signed list and a signature file.
fn repository() -> TempDir {
    let dir = TempDir::new().unwrap();
    fs::write(
        dir.path().join(LIST),
        r#"{"type": "extensions", "version": 1, "extensions": {}}"#,
    )
    .unwrap();
    fs::write(dir.path().join("manifest.json.minisig"), "old").unwrap();
    dir
}

fn list(dir: &Path) -> Value {
    serde_json::from_slice(&fs::read(dir.join(LIST)).unwrap()).unwrap()
}

/// Publishes `value` in the repository in `dir`.
fn publish(dir: &Path, value: &Value) -> Result<(), String> {
    let mut repository = Repository::open(dir)?;
    repository.publish(
        &parse(value)?,
        None,
        &Url::parse(BASE).unwrap(),
        &no_wamrc(),
    )?;
    repository.save()
}

#[test]
fn publish_writes_the_files_and_the_list() {
    let dir = repository();
    let value = metadata();
    publish(dir.path(), &value).unwrap();
    let path = "hello/1.0.0/wamr-0.0.0/model-0.bin";
    let image = fs::read(dir.path().join(path)).unwrap();
    assert_eq!(image, Image::without_module(&parse(&value).unwrap()).bytes);
    assert_eq!(
        fs::read(dir.path().join("hello/1.0.0/extension-meta.json")).unwrap(),
        text(&value)
    );
    assert!(!dir.path().join("manifest.json.minisig").exists());
    let expected = json!({
        "type": "extensions",
        "version": 1,
        "extensions": {
            "hello": {
                "depublished": false,
                "versions": [{
                    "metadata": value,
                    "images": [{
                        "model": 0,
                        "wamr": "0.0.0",
                        "url": format!("{BASE}{path}"),
                        "size": image.len(),
                        "sha256": hex(&image),
                    }]
                }]
            }
        }
    });
    assert_eq!(list(dir.path()), expected);
    // The metadata keeps its field order.
    let written = fs::read_to_string(dir.path().join(LIST)).unwrap();
    assert!(written.find("\"name\"").unwrap() < written.find("\"display_name\"").unwrap());
}

#[test]
fn versions_are_highest_first() {
    let dir = repository();
    for version in ["0.2.0", "0.10.0", "0.1.0", "1.0.0-rc.1", "1.0.0"] {
        publish(dir.path(), &with(&metadata(), "version", json!(version))).unwrap();
    }
    let list = list(dir.path());
    let versions: Vec<&str> = list["extensions"]["hello"]["versions"]
        .as_array()
        .unwrap()
        .iter()
        .map(|v| v["metadata"]["version"].as_str().unwrap())
        .collect();
    assert_eq!(
        versions,
        ["1.0.0", "1.0.0-rc.1", "0.10.0", "0.2.0", "0.1.0"]
    );
    assert_eq!(list["version"], 1);
}

#[test]
fn a_published_version_isnt_published_again() {
    let dir = repository();
    publish(dir.path(), &with(&metadata(), "version", json!("1.0.0+a"))).unwrap();
    let before = list(dir.path());
    for version in ["1.0.0+a", "1.0.0+b", "1.0.0"] {
        let error = publish(dir.path(), &with(&metadata(), "version", json!(version))).unwrap_err();
        assert_eq!(error, format!("hello {version} is already published."));
    }
    assert_eq!(list(dir.path()), before);
}

#[test]
fn a_version_differing_only_in_case_isnt_published() {
    let dir = repository();
    publish(
        dir.path(),
        &with(&metadata(), "version", json!("1.0.0-rc.1")),
    )
    .unwrap();
    let before = list(dir.path());
    assert_eq!(
        publish(
            dir.path(),
            &with(&metadata(), "version", json!("1.0.0-RC.1"))
        )
        .unwrap_err(),
        "hello 1.0.0-rc.1 is published. 1.0.0-RC.1 differs from it only in case."
    );
    assert_eq!(list(dir.path()), before);
}

/// A local UI address is published only in a repository at a local address.
#[test]
fn a_local_ui_is_published_only_in_a_local_repository() {
    let dir = repository();
    let value = with(&metadata(), "ui", json!("http://localhost:8000/hello/"));
    let mut repo = Repository::open(dir.path()).unwrap();
    let metadata = parse(&value).unwrap();
    assert_eq!(
        repo.publish(&metadata, None, &Url::parse(BASE).unwrap(), &no_wamrc())
            .unwrap_err(),
        format!(
            "hello's ui http://localhost:8000/hello/ is a local address. The repository at {BASE} publishes only https:// UIs."
        )
    );
    assert!(
        repo.publish(
            &metadata,
            None,
            &Url::parse("https://127.0.0.1/").unwrap(),
            &no_wamrc()
        )
        .is_err()
    );
    for local in ["http://127.0.0.1:18093/extensions/", "http://localhost/"] {
        let dir = repository();
        let mut repo = Repository::open(dir.path()).unwrap();
        repo.publish(&metadata, None, &Url::parse(local).unwrap(), &no_wamrc())
            .unwrap();
    }
}

#[test]
fn a_depublished_extension_isnt_published() {
    let dir = repository();
    publish(dir.path(), &metadata()).unwrap();
    let mut repository = Repository::open(dir.path()).unwrap();
    repository.depublish("hello").unwrap();
    repository.save().unwrap();
    let value = with(&metadata(), "version", json!("2.0.0"));
    assert_eq!(
        publish(dir.path(), &value).unwrap_err(),
        "hello is depublished."
    );
}

/// Another extension's UI on the same host must have the same author and
/// contact. Host names are compared without the port or case.
#[test]
fn a_ui_host_has_one_author_and_contact() {
    let dir = repository();
    publish(dir.path(), &metadata()).unwrap();
    let other = with(&metadata(), "name", json!("other"));
    let failure = "hello has its UI on ada.github.io with a different author or contact.";
    for value in [
        with(&other, "author", json!("Charles Babbage")),
        with(&other, "contact", json!("ada@example.com")),
        with(
            &with(&other, "author", json!("Charles Babbage")),
            "ui",
            json!("https://ADA.github.io:8443/other/"),
        ),
    ] {
        assert_eq!(publish(dir.path(), &value).unwrap_err(), failure, "{value}");
    }
    // The same author and contact, and another host.
    publish(
        dir.path(),
        &with(&other, "ui", json!("https://ada.github.io/other/")),
    )
    .unwrap();
    let third = with(&metadata(), "name", json!("third"));
    let third = with(&third, "author", json!("Charles Babbage"));
    publish(
        dir.path(),
        &with(&third, "ui", json!("https://babbage.example.com/")),
    )
    .unwrap();
}

/// A new version of an extension isn't checked against its earlier versions.
/// Another extension is checked against every version.
#[test]
fn every_version_of_another_extension_is_checked() {
    let dir = repository();
    publish(dir.path(), &metadata()).unwrap();
    let hello = with(&metadata(), "version", json!("2.0.0"));
    publish(dir.path(), &with(&hello, "author", json!("Ada King"))).unwrap();
    let other = with(&metadata(), "name", json!("other"));
    for author in ["Ada Lovelace", "Ada King"] {
        assert_eq!(
            publish(dir.path(), &with(&other, "author", json!(author))).unwrap_err(),
            "hello has its UI on ada.github.io with a different author or contact.",
            "{author}"
        );
    }
}

#[test]
fn depublish_marks_the_extension() {
    let dir = repository();
    publish(dir.path(), &metadata()).unwrap();
    let mut repository = Repository::open(dir.path()).unwrap();
    assert_eq!(
        repository.depublish("other").unwrap_err(),
        "other isn't in the extensions manifest."
    );
    repository.depublish("hello").unwrap();
    assert_eq!(
        repository.depublish("hello").unwrap_err(),
        "hello is already depublished."
    );
    repository.save().unwrap();
    let list = list(dir.path());
    assert_eq!(list["extensions"]["hello"]["depublished"], true);
    assert_eq!(list["version"], 1);
}

#[test]
fn a_list_of_another_type_isnt_opened() {
    let dir = repository();
    fs::write(
        dir.path().join(LIST),
        r#"{"type": "ui", "version": 1, "extensions": {}}"#,
    )
    .unwrap();
    assert!(Repository::open(dir.path()).is_err());
    fs::remove_file(dir.path().join(LIST)).unwrap();
    assert!(Repository::open(dir.path()).is_err());
}

#[test]
fn the_repository_address_is_from_urls_toml() {
    let site = TempDir::new().unwrap();
    let write = |path: &str| {
        fs::write(
            site.path().join("urls.toml"),
            format!(
                "[EXT]\nurl = \"https://extensions.example.com/\"\ncomment = \"x\"\n\n\
                 [EXTENSIONS_MANIFEST]\nhost = \"EXT\"\npath = \"{path}\"\ncomment = \"x\"\n"
            ),
        )
        .unwrap();
    };
    write("manifest.json");
    assert_eq!(repository_url(site.path()).unwrap().as_str(), BASE);
    write("list/manifest.json");
    assert_eq!(
        repository_url(site.path()).unwrap().as_str(),
        "https://extensions.example.com/list/"
    );
}
