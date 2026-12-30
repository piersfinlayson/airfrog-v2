// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! `extension` and `available-extension`.

use airfrog_fake::{Config, Device, FakeExtension};
use sha2::Digest;

use super::{TestConsole, Web, config, flag, only_verbose, run_with, signed_file};
use crate::schema::text;

fn metadata(name: &str, version: &str, firmware: &[&str], ui: Option<&str>) -> serde_json::Value {
    let mut m = serde_json::json!({
        "name": name, "display_name": name, "version": version,
        "description": format!("{name} description"), "author": "Ada Lovelace",
        "firmware": firmware,
    });
    if let Some(ui) = ui {
        m["ui"] = ui.into();
    }
    m
}

/// An extension image with `metadata`, for `model` and `wamr`.
pub(crate) fn ext_image(
    name: &str,
    metadata: &serde_json::Value,
    model: u16,
    wamr: [u8; 3],
) -> Vec<u8> {
    let meta = serde_json::to_vec(metadata).unwrap();
    let mut header = b"AFXI".to_vec();
    header.extend_from_slice(&model.to_le_bytes());
    header.extend_from_slice(&[0, 0]);
    header.extend_from_slice(&wamr);
    header.push(0);
    let name_len = 2 + name.len();
    let meta_at = 28 + name_len;
    header.extend_from_slice(&(meta_at as u32).to_le_bytes());
    header.extend_from_slice(&(meta.len() as u32).to_le_bytes());
    header.extend_from_slice(&((meta_at + meta.len()) as u32).to_le_bytes());
    header.extend_from_slice(&4u32.to_le_bytes());
    header.extend_from_slice(&(name.len() as u16).to_le_bytes());
    header.extend_from_slice(name.as_bytes());
    header.extend_from_slice(&meta);
    header.extend_from_slice(b"wasm");
    header
}

/// A repository on `web` with each (name, versions, depublished, firmware).
fn repository(web: &Web, extensions: &[(&str, &[&str], bool, &[&str])]) {
    web.airfrog_manifest();
    let mut list = serde_json::Map::new();
    for (name, versions, depublished, firmware) in extensions {
        let versions: Vec<serde_json::Value> = versions
            .iter()
            .map(|v| {
                let m = metadata(name, v, firmware, Some("https://example.com/ui/"));
                let image = signed_file(&ext_image(name, &m, 1, [2, 4, 5]));
                let path = format!("/ext/{name}-{v}.bin");
                web.put(&path, image.clone());
                serde_json::json!({
                    "metadata": m,
                    "images": [{
                        "model": 1, "wamr": "2.4.5", "url": web.url(&path),
                        "size": image.len(), "sha256": hex::encode(sha2::Sha256::digest(&image)),
                    }],
                })
            })
            .collect();
        list.insert(
            name.to_string(),
            serde_json::json!({ "depublished": depublished, "versions": versions }),
        );
    }
    web.signed(
        "/extensions.json",
        &serde_json::json!({ "type": "extensions", "version": 1, "extensions": list }),
    );
}

fn installed(name: &str, version: &str) -> FakeExtension {
    FakeExtension::new(name, &metadata(name, version, &[], None).to_string())
}

fn with(extensions: Vec<FakeExtension>) -> Config {
    Config {
        device: Device {
            extensions,
            ..Device::default()
        },
        ..config()
    }
}

#[tokio::test]
async fn list_displays_each_extension_with_its_note_and_state() {
    let web = Web::start();
    repository(
        &web,
        &[
            ("watchdog", &["1.3.0", "1.2.0"], false, &[]),
            ("notes", &["0.2.0"], true, &[]),
        ],
    );
    let mut logger = installed("logger", "0.1.0");
    logger.flags = airfrog_fake::awp::ExtensionFlag::UNSIGNED.0;
    logger.wasm_state = airfrog_fake::awp::WasmState::NOT_STARTED.0;
    logger.wasm_reason = airfrog_fake::awp::WasmReason::RECOVERY_BOOT.0;
    let mut notes = installed("notes", "0.2.0");
    notes.wasm_state = airfrog_fake::awp::WasmState::NO_MODULE.0;
    let cfg = with(vec![installed("watchdog", "1.2.0"), logger, notes]);
    let r = run_with("extension list", cfg, TestConsole::default(), web.source()).await;
    r.ok();
    assert_eq!(
        r.lines,
        [
            text::extension::line(
                "watchdog",
                "1.2.0",
                &text::extension::latest("1.3.0"),
                text::extension::RUNNING
            ),
            text::extension::line(
                "logger",
                "0.1.0",
                text::extension::UNSIGNED,
                text::extension::STOPPED
            ),
            text::extension::line(
                "notes",
                "0.2.0",
                text::extension::DEPUBLISHED,
                text::extension::UI_ONLY
            ),
        ]
    );
}

#[tokio::test]
async fn install_downloads_checks_and_installs_with_the_tab_ticked() {
    let web = Web::start();
    repository(&web, &[("watchdog", &["1.3.0"], false, &[])]);
    for verbose in [false, true] {
        let r = run_with(
            &format!("extension install --extension watchdog{}", flag(verbose)),
            config(),
            TestConsole::default(),
            web.source(),
        )
        .await;
        r.ok();
        let mut expected = vec![text::extension::installing("watchdog", "1.3.0")];
        expected.extend(only_verbose(
            verbose,
            text::extension::installed("watchdog", "1.3.0"),
        ));
        assert_eq!(r.lines, expected);
        let ext = &r.record.device.extensions[0];
        assert_eq!(ext.name, "watchdog");
        // The fake checks the signature, so a set flag means it was sent.
        assert_eq!(ext.flags, airfrog_fake::awp::ExtensionFlag::TAB.0);
    }
}

#[tokio::test]
async fn install_fails_for_a_repository_image_with_a_bad_signature() {
    let web = Web::start();
    repository(&web, &[("watchdog", &["1.3.0"], false, &[])]);
    let mut config = config();
    // Airfrog's only key has the test key's ID and didn't sign the image.
    let mut other = [3; 32];
    other[..8].copy_from_slice(&super::test_public()[..8]);
    config.device.release_keys = vec![other];
    let mut source = web.source();
    source.keys.push(other);
    let r = run_with(
        "extension install --extension watchdog",
        config,
        TestConsole::default(),
        source,
    )
    .await;
    let invalid = airfrog_client::AirfrogError::SignatureInvalid.to_string();
    assert!(r.failure().contains(&invalid), "{}", r.failure());
    assert!(r.record.device.extensions.is_empty());
}

#[tokio::test]
async fn install_fails_for_an_installed_or_unknown_extension() {
    let web = Web::start();
    repository(
        &web,
        &[
            ("watchdog", &["1.3.0"], false, &[]),
            ("gone", &["1.0.0"], true, &[]),
        ],
    );
    let r = run_with(
        "extension install --extension watchdog",
        with(vec![installed("watchdog", "1.2.0")]),
        TestConsole::default(),
        web.source(),
    )
    .await;
    assert_eq!(r.failure(), text::extension::already_installed("watchdog"));
    for name in ["missing", "gone"] {
        let r = run_with(
            &format!("extension install --extension {name}"),
            config(),
            TestConsole::default(),
            web.source(),
        )
        .await;
        assert_eq!(r.failure(), text::extension::not_found(name));
    }
}

#[tokio::test]
async fn install_from_a_package_installs_the_image_for_this_airfrog_unsigned() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("hello-0.3.0.afx");
    let m = metadata("hello", "0.3.0", &[], None);
    {
        let file = std::fs::File::create(&path).unwrap();
        let mut zip = zip::ZipWriter::new(file);
        let options = zip::write::SimpleFileOptions::default();
        zip.start_file("extension-meta.json", options).unwrap();
        std::io::Write::write_all(&mut zip, &serde_json::to_vec(&m).unwrap()).unwrap();
        zip.start_file("images/model-2.bin", options).unwrap();
        std::io::Write::write_all(&mut zip, &ext_image("hello", &m, 2, [2, 4, 5])).unwrap();
        zip.start_file("images/model-1.bin", options).unwrap();
        std::io::Write::write_all(&mut zip, &ext_image("hello", &m, 1, [2, 4, 5])).unwrap();
        zip.finish().unwrap();
    }
    let r = run_with(
        &format!("extension install --file {} --verbose", path.display()),
        button(config()),
        TestConsole::default(),
        super::no_manifests(),
    )
    .await;
    r.ok();
    assert_eq!(
        r.lines.last().unwrap(),
        &text::extension::installed("hello", "0.3.0")
    );
    let ext = &r.record.device.extensions[0];
    assert_eq!(ext.flags, airfrog_fake::awp::ExtensionFlag::UNSIGNED.0);

    // Over the station a package isn't permitted.
    let r = run_with(
        &format!("extension install --file {}", path.display()),
        config(),
        TestConsole::default(),
        super::no_manifests(),
    )
    .await;
    assert_eq!(r.failure(), text::extension::UNSIGNED_NOT_PERMITTED);
    assert!(r.lines.is_empty(), "{:?}", r.lines);
    assert!(r.record.device.extensions.is_empty());

    // A package of an installed extension replaces it, as Install from file
    // does.
    let r = run_with(
        &format!("extension install --file {} --verbose", path.display()),
        button(with(vec![installed("hello", "0.2.0")])),
        TestConsole::default(),
        super::no_manifests(),
    )
    .await;
    r.ok();
    assert_eq!(
        r.lines.last().unwrap(),
        &text::extension::updated("hello", "0.3.0")
    );
    let ext = &r.record.device.extensions[0];
    assert_eq!(
        ext.flags & airfrog_fake::awp::ExtensionFlag::UNSIGNED.0,
        airfrog_fake::awp::ExtensionFlag::UNSIGNED.0
    );
}

/// `config` over the AP started with the recovery button.
fn button(config: Config) -> Config {
    Config {
        interface: airfrog_fake::awp::Interface::AP_BUTTON,
        ..config
    }
}

#[tokio::test]
async fn install_from_a_signed_image_file_installs_over_the_station() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("hello.bin");
    let m = metadata("hello", "0.3.0", &[], Some("https://example.com/ui/"));
    std::fs::write(&path, signed_file(&ext_image("hello", &m, 1, [2, 4, 5]))).unwrap();
    for verbose in [false, true] {
        let r = run_with(
            &format!(
                "extension install --file {}{}",
                path.display(),
                flag(verbose)
            ),
            config(),
            TestConsole::default(),
            super::no_manifests(),
        )
        .await;
        r.ok();
        let mut expected = vec![text::extension::installing("hello", "0.3.0")];
        expected.extend(only_verbose(
            verbose,
            text::extension::installed("hello", "0.3.0"),
        ));
        assert_eq!(r.lines, expected);
        let ext = &r.record.device.extensions[0];
        assert_eq!(ext.flags, airfrog_fake::awp::ExtensionFlag::TAB.0);
    }
}

#[tokio::test]
async fn install_from_an_unsigned_image_file_installs_only_over_serial_or_the_button_ap() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("hello.bin");
    let m = metadata("hello", "0.3.0", &[], None);
    std::fs::write(&path, ext_image("hello", &m, 1, [2, 4, 5])).unwrap();
    let line = format!("extension install --file {}", path.display());
    for interface in [
        airfrog_fake::awp::Interface::STATION,
        airfrog_fake::awp::Interface::AP,
        airfrog_fake::awp::Interface::AP_FIRST_SETUP,
    ] {
        let cfg = Config {
            interface,
            ..config()
        };
        let r = run_with(&line, cfg, TestConsole::default(), super::no_manifests()).await;
        // It fails before anything is sent or displayed.
        assert_eq!(r.failure(), text::extension::UNSIGNED_NOT_PERMITTED);
        assert!(r.lines.is_empty(), "{:?}", r.lines);
        let begin = airfrog_fake::awp::Command::EXT_BEGIN.0;
        assert!(r.record.received.iter().all(|m| m.command != begin));
    }
    let r = run_with(
        &line,
        button(config()),
        TestConsole::default(),
        super::no_manifests(),
    )
    .await;
    r.ok();
    let ext = &r.record.device.extensions[0];
    assert_eq!(ext.flags, airfrog_fake::awp::ExtensionFlag::UNSIGNED.0);
}

#[tokio::test]
async fn install_from_an_image_file_with_anything_else_after_it_fails() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("hello.bin");
    let m = metadata("hello", "0.3.0", &[], None);
    let mut file = signed_file(&ext_image("hello", &m, 1, [2, 4, 5]));
    file.push(0);
    std::fs::write(&path, file).unwrap();
    let r = run_with(
        &format!("extension install --file {}", path.display()),
        button(config()),
        TestConsole::default(),
        super::no_manifests(),
    )
    .await;
    assert_eq!(
        r.failure(),
        text::extension::invalid_file(&path.display().to_string())
    );
    let begin = airfrog_fake::awp::Command::EXT_BEGIN.0;
    assert!(r.record.received.iter().all(|m| m.command != begin));
}

#[tokio::test]
async fn update_installs_a_newer_version_and_reports_the_others() {
    let web = Web::start();
    repository(
        &web,
        &[
            ("watchdog", &["1.3.0", "1.2.0"], false, &[]),
            ("notes", &["0.2.0"], true, &[]),
            ("clock", &["1.0.0"], false, &[]),
        ],
    );
    for verbose in [false, true] {
        let mut side = installed("hello", "0.3.0");
        side.flags = airfrog_fake::awp::ExtensionFlag::UNSIGNED.0;
        let cfg = with(vec![
            installed("watchdog", "1.2.0"),
            installed("notes", "0.2.0"),
            installed("clock", "1.0.0"),
            side,
        ]);
        let r = run_with(
            &format!("extension update --all{}", flag(verbose)),
            cfg,
            TestConsole::default(),
            web.source(),
        )
        .await;
        r.ok();
        let mut expected = vec![text::extension::updating("watchdog", "1.3.0")];
        expected.extend(only_verbose(
            verbose,
            text::extension::updated("watchdog", "1.3.0"),
        ));
        expected.extend([
            text::extension::is_depublished("notes"),
            text::extension::up_to_date("clock"),
            text::extension::is_unsigned("hello"),
        ]);
        assert_eq!(r.lines, expected);
        let m: serde_json::Value =
            serde_json::from_slice(&r.record.device.extensions[0].metadata).unwrap();
        assert_eq!(m["version"], "1.3.0");
    }
}

#[tokio::test]
async fn update_reinstalls_a_module_built_for_another_wamr_version() {
    let web = Web::start();
    repository(&web, &[("watchdog", &["1.2.0"], false, &[])]);
    let mut old = installed("watchdog", "1.2.0");
    old.wasm_state = airfrog_fake::awp::WasmState::NOT_STARTED.0;
    old.wasm_reason = airfrog_fake::awp::WasmReason::OTHER_WAMR_VERSION.0;
    let r = run_with(
        "extension update --extension watchdog --verbose",
        with(vec![old]),
        TestConsole::default(),
        web.source(),
    )
    .await;
    r.ok();
    assert_eq!(r.lines[1], text::extension::updated("watchdog", "1.2.0"));
    assert_eq!(r.record.device.extensions[0].wasm_reason, 0);
}

/// NO_SPACE from EXT_FINISH with every extension slot used, and from
/// EXT_BEGIN without a free region large enough.
#[tokio::test]
async fn install_and_update_fail_when_airfrog_doesnt_have_space() {
    let web = Web::start();
    repository(&web, &[("watchdog", &["1.3.0"], false, &[])]);
    let full = (0..airfrog_fake::awp::EXTENSIONS_MAX)
        .map(|i| installed(&format!("ext{i}"), "1.0.0"))
        .collect();
    let r = run_with(
        "extension install --extension watchdog",
        with(full),
        TestConsole::default(),
        web.source(),
    )
    .await;
    assert_eq!(r.failure(), text::extension::NO_SPACE);

    let mut cfg = with(vec![installed("watchdog", "1.2.0")]);
    cfg.device.ext_free = Some(1);
    let r = run_with(
        "extension update --extension watchdog",
        cfg,
        TestConsole::default(),
        web.source(),
    )
    .await;
    assert_eq!(r.failure(), text::extension::NO_SPACE);
    let m: serde_json::Value =
        serde_json::from_slice(&r.record.device.extensions[0].metadata).unwrap();
    assert_eq!(m["version"], "1.2.0");
}

#[tokio::test]
async fn update_and_remove_fail_for_an_extension_not_installed() {
    let web = Web::start();
    repository(&web, &[]);
    let r = run_with(
        "extension update --extension watchdog",
        config(),
        TestConsole::default(),
        web.source(),
    )
    .await;
    assert_eq!(r.failure(), text::extension::not_installed("watchdog"));
    let r = run_with(
        "extension remove --extension watchdog",
        config(),
        TestConsole::default(),
        web.source(),
    )
    .await;
    assert_eq!(r.failure(), text::extension::not_installed("watchdog"));
}

#[tokio::test]
async fn remove_removes_without_a_prompt() {
    for verbose in [false, true] {
        let r = run_with(
            &format!("extension remove --extension watchdog{}", flag(verbose)),
            with(vec![installed("watchdog", "1.2.0")]),
            TestConsole::default(),
            super::no_manifests(),
        )
        .await;
        r.ok();
        let removed = text::extension::removed("watchdog");
        assert_eq!(r.lines, only_verbose(verbose, removed));
        assert!(r.record.device.extensions.is_empty());
    }
}

#[tokio::test]
async fn available_lists_extensions_for_any_target_and_the_one_found() {
    let web = Web::start();
    repository(
        &web,
        &[
            ("gpio-monitor", &["0.4.0"], false, &[]),
            ("watchdog", &["1.3.0"], false, &["ONE_ROM", "ONE_ROM_LAB"]),
            ("bibble", &["0.6.4"], false, &["SOMETHING"]),
            ("lab-only", &["1.0.0"], false, &["ONE_ROM_LAB"]),
            ("installed", &["1.0.0"], false, &[]),
        ],
    );
    let cfg = || Config {
        target: airfrog_fake::Target::one_rom_running(),
        ..with(vec![installed("installed", "1.0.0")])
    };
    let r = run_with(
        "available-extension list",
        cfg(),
        TestConsole::default(),
        web.source(),
    )
    .await;
    r.ok();
    use text::extension as t;
    assert_eq!(
        r.lines,
        [
            t::available("gpio-monitor", "0.4.0", &t::targets(t::ALL_TARGETS)),
            t::available("watchdog", "1.3.0", &t::targets("One ROM, One ROM Lab")),
        ]
    );
    let r = run_with(
        "available-extension list --all --filter LAB",
        cfg(),
        TestConsole::default(),
        web.source(),
    )
    .await;
    r.ok();
    assert_eq!(
        r.lines,
        [t::available("lab-only", "1.0.0", &t::target("One ROM Lab"))]
    );

    let r = run_with(
        "available-extension list --all --verbose --filter bibble",
        cfg(),
        TestConsole::default(),
        web.source(),
    )
    .await;
    r.ok();
    assert_eq!(r.lines[0], "bibble 0.6.4");
    assert!(r.lines[1].trim_start().starts_with(t::TARGET_ROW));
    assert!(r.lines[1].ends_with("SOMETHING"));
    assert!(r.lines[3].ends_with("Ada Lovelace"));
}

/// `zip` with the uncompressed size of entry `name` in its local and central
/// headers set to `size`.
fn declare_size(zip: &mut [u8], name: &[u8], size: u32) {
    let mut patched = 0;
    for at in 0..zip.len().saturating_sub(46) {
        // A local header's name is at 30 and its size at 22, a central
        // header's at 46 and 24.
        let (name_at, size_at) = match &zip[at..at + 4] {
            b"PK\x03\x04" => (30, 22),
            b"PK\x01\x02" => (46, 24),
            _ => continue,
        };
        if zip.get(at + name_at..at + name_at + name.len()) == Some(name) {
            zip[at + size_at..at + size_at + 4].copy_from_slice(&size.to_le_bytes());
            patched += 1;
        }
    }
    assert_eq!(patched, 2);
}

/// A package entry whose declared size is smaller than its data is limited
/// by the data read.
#[tokio::test]
async fn a_package_entry_larger_than_it_declares_fails() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("hello-0.3.0.afx");
    let m = metadata("hello", "0.3.0", &[], None);
    let mut bytes = std::io::Cursor::new(Vec::new());
    {
        let mut zip = zip::ZipWriter::new(&mut bytes);
        let options = zip::write::SimpleFileOptions::default()
            .compression_method(zip::CompressionMethod::Deflated);
        zip.start_file("extension-meta.json", options).unwrap();
        std::io::Write::write_all(&mut zip, &serde_json::to_vec(&m).unwrap()).unwrap();
        zip.start_file("images/model-1.bin", options).unwrap();
        std::io::Write::write_all(&mut zip, &ext_image("hello", &m, 1, [2, 4, 5])).unwrap();
        zip.start_file("images/padding.bin", options).unwrap();
        std::io::Write::write_all(&mut zip, &vec![0; 2 * 1024 * 1024]).unwrap();
        zip.finish().unwrap();
    }
    let mut bytes = bytes.into_inner();
    declare_size(&mut bytes, b"images/padding.bin", 1);
    std::fs::write(&path, bytes).unwrap();
    let r = run_with(
        &format!("extension install --file {}", path.display()),
        button(config()),
        TestConsole::default(),
        super::no_manifests(),
    )
    .await;
    assert_eq!(
        r.failure(),
        text::extension::invalid_file(&path.display().to_string())
    );
    assert!(r.record.device.extensions.is_empty());
}

/// The repository isn't read when every installed extension is unsigned.
#[tokio::test]
async fn update_of_unsigned_extensions_only_doesnt_read_the_repository() {
    let mut hello = installed("hello", "0.3.0");
    hello.flags = airfrog_fake::awp::ExtensionFlag::UNSIGNED.0;
    let r = run_with(
        "extension update --all",
        with(vec![hello]),
        TestConsole::default(),
        super::no_manifests(),
    )
    .await;
    r.ok();
    assert_eq!(r.lines, [text::extension::is_unsigned("hello")]);
}

/// The repository isn't read when every installed extension is unsigned.
#[tokio::test]
async fn list_of_unsigned_extensions_only_doesnt_read_the_repository() {
    let mut hello = installed("hello", "0.3.0");
    hello.flags = airfrog_fake::awp::ExtensionFlag::UNSIGNED.0;
    let r = run_with(
        "extension list",
        with(vec![hello]),
        TestConsole::default(),
        super::no_manifests(),
    )
    .await;
    r.ok();
    assert_eq!(
        r.lines,
        [text::extension::line(
            "hello",
            "0.3.0",
            text::extension::UNSIGNED,
            text::extension::RUNNING
        )]
    );
}

/// A module without the memory to run, which Airfrog reports after responses
/// with it not started yet.
fn no_memory(extensions: Vec<FakeExtension>) -> Config {
    let mut cfg = with(extensions);
    cfg.device.ext_start = (
        airfrog_fake::awp::WasmState::NOT_STARTED.0,
        airfrog_fake::awp::WasmReason::NOT_ENOUGH_MEMORY.0,
    );
    cfg.device.ext_start_reads = 2;
    cfg
}

/// An installed extension whose display name is `name` capitalised.
fn named(name: &str, state: airfrog_fake::awp::WasmState) -> FakeExtension {
    let mut m = metadata(name, "1.0.0", &[], None);
    m["display_name"] = format!("{}{}", name[..1].to_uppercase(), &name[1..]).into();
    let mut ext = FakeExtension::new(name, &m.to_string());
    ext.wasm_state = state.0;
    ext
}

#[tokio::test]
async fn install_warns_where_there_isnt_the_memory_to_run_the_module() {
    use airfrog_fake::awp::WasmState;
    let web = Web::start();
    repository(&web, &[("hello", &["1.0.0"], false, &[])]);
    let first = "hello v1.0.0 is installed, but not enough memory to run it.";
    let running = ["rgb", "watchdog", "clock"];
    let removals = [
        "",
        " Remove Rgb, then restart Airfrog.",
        " Remove Rgb or Watchdog, then restart Airfrog.",
        " Remove Rgb, Watchdog or Clock, then restart Airfrog.",
    ];
    for (count, removal) in removals.iter().enumerate() {
        // Neither of these uses memory on Airfrog.
        let mut others = vec![
            named("notes", WasmState::NO_MODULE),
            named("logger", WasmState::STOPPED),
        ];
        others.extend(
            running[..count]
                .iter()
                .map(|n| named(n, WasmState::RUNNING)),
        );
        let r = run_with(
            "extension install --extension hello",
            no_memory(others),
            TestConsole::default(),
            web.source(),
        )
        .await;
        r.ok();
        assert_eq!(
            r.lines,
            [
                text::extension::installing("hello", "1.0.0"),
                format!("{first}{removal}"),
            ]
        );
    }
}

#[tokio::test]
async fn update_warns_where_there_isnt_the_memory_to_run_the_module() {
    use airfrog_fake::awp::WasmState;
    let web = Web::start();
    repository(&web, &[("hello", &["1.1.0"], false, &[])]);
    let r = run_with(
        "extension update --extension hello",
        no_memory(vec![
            named("hello", WasmState::RUNNING),
            named("rgb", WasmState::RUNNING),
        ]),
        TestConsole::default(),
        web.source(),
    )
    .await;
    r.ok();
    assert_eq!(
        r.lines,
        [
            text::extension::updating("hello", "1.1.0"),
            "hello v1.1.0 is installed, but not enough memory to run it. \
             Remove Rgb, then restart Airfrog."
                .to_string(),
        ]
    );
}

#[tokio::test]
async fn install_doesnt_warn_for_an_extension_without_a_module() {
    let web = Web::start();
    repository(&web, &[("hello", &["1.0.0"], false, &[])]);
    let mut cfg = with(vec![installed("rgb", "1.0.0")]);
    cfg.device.ext_start = (airfrog_fake::awp::WasmState::NO_MODULE.0, 0);
    let r = run_with(
        "extension install --extension hello --verbose",
        cfg,
        TestConsole::default(),
        web.source(),
    )
    .await;
    r.ok();
    assert_eq!(r.lines[1], text::extension::installed("hello", "1.0.0"));
}
