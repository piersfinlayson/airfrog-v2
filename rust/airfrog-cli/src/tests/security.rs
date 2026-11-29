// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! The check of Airfrog's manifest address and release keys, `password reset`, `ap-mode update`, the password rule and
//! the manifests' keys.

use airfrog_fake::awp::Interface;
use airfrog_fake::{Config, Device};

use super::{
    TestConsole, Web, config, flag, no_manifests, only_verbose, pbkdf2_sha256, run, run_with,
    test_public,
};
use crate::ManifestSource;
use crate::schema::text;

/// `config` with the firmware built for another manifest address.
fn other_manifest() -> Config {
    Config {
        device: Device {
            manifest_url: "https://example.org/manifest.json".to_string(),
            ..Device::default()
        },
        ..config()
    }
}

/// `config` with the firmware built with other release keys.
fn other_keys() -> Config {
    Config {
        device: Device {
            release_keys: vec![[1; 32], [2; 32]],
            ..Device::default()
        },
        ..config()
    }
}

/// Whether `failure` is `host_text`'s text with any host.  The fake's port
/// isn't known in advance.
fn without_host(failure: &str, host_text: impl Fn(&str) -> String) -> bool {
    let template = host_text("\0");
    let (head, tail) = template.split_once('\0').unwrap();
    failure.starts_with(head) && failure.ends_with(tail)
}

#[tokio::test]
async fn a_different_manifest_address_ends_the_connection() {
    let r = run("inspect", other_manifest()).await;
    let failure = r.failure();
    assert!(
        without_host(&failure, text::select::unsupported_firmware),
        "{failure}"
    );
    assert!(r.record.received.is_empty());
}

/// HELLO is checked before the password is prompted for or LOGIN is sent.
#[tokio::test]
async fn the_check_comes_before_the_password() {
    for cfg in [other_manifest(), other_keys()] {
        let cfg = Config {
            password: Some("Frogs123".into()),
            ..cfg
        };
        let console = TestConsole {
            hidden: [Some("Frogs123".to_string())].into(),
            interactive: true,
            ..TestConsole::default()
        };
        let r = run_with("inspect", cfg, console, no_manifests()).await;
        r.failure();
        assert!(r.lines.is_empty(), "{:?}", r.lines);
        assert!(r.record.received.is_empty());
    }
}

#[tokio::test]
async fn no_release_key_in_common_ends_the_connection() {
    let r = run("inspect", other_keys()).await;
    let failure = r.failure();
    assert!(
        without_host(&failure, text::select::unsupported_firmware),
        "{failure}"
    );
    assert!(r.record.received.is_empty());
}

/// Firmware asking for fewer than 100,000 PBKDF2 iterations is unsupported
/// firmware, and LOGIN isn't sent.
#[tokio::test]
async fn too_few_iterations_is_unsupported_firmware() {
    let cfg = Config {
        password: Some("Frogs123".into()),
        iterations: 99_999,
        connections: 2,
        ..config()
    };
    let console = TestConsole {
        hidden: [Some("Frogs123".to_string())].into(),
        interactive: true,
        ..TestConsole::default()
    };
    let r = run_with("inspect", cfg, console, no_manifests()).await;
    let failure = r.failure();
    assert!(
        without_host(&failure, text::select::unsupported_firmware),
        "{failure}"
    );
    assert!(r.record.received.is_empty());
}

#[tokio::test]
async fn one_release_key_in_common_is_enough() {
    let cfg = Config {
        device: Device {
            release_keys: vec![[1; 32], test_public()],
            ..Device::default()
        },
        ..config()
    };
    run("inspect", cfg).await.ok();
}

#[tokio::test]
async fn the_check_applies_to_the_connection_without_login() {
    let cfg = Config {
        interface: Interface::AP_BUTTON,
        ..other_keys()
    };
    let r = run("password reset --new-password Toads456", cfg).await;
    assert!(
        without_host(&r.failure(), text::select::unsupported_firmware),
        "{}",
        r.failure()
    );
    assert!(r.record.device.passwords.is_empty());
}

/// The check reads HELLO's address and keys as received over serial.
/// Commission's tests check its serial connection.
#[tokio::test]
async fn the_check_reads_the_serial_hello() {
    use airfrog_fake::SerialDevice;
    let mut device = SerialDevice::new(Device::default());
    device.device.release_keys = vec![[1; 32]];
    device.device.manifest_url = no_manifests().url;
    let airfrog = super::serial_airfrog(device).await;
    let e = no_manifests().check(&airfrog, "port").unwrap_err();
    assert_eq!(e.to_string(), text::select::unsupported_firmware("port"));

    let mut device = SerialDevice::new(Device::default());
    device.device.release_keys = vec![test_public()];
    device.device.manifest_url = "https://example.org/manifest.json".to_string();
    let airfrog = super::serial_airfrog(device).await;
    let e = no_manifests().check(&airfrog, "port").unwrap_err();
    assert_eq!(e.to_string(), text::select::unsupported_firmware("port"));
}

#[tokio::test]
async fn password_reset_sets_a_password_without_login_over_the_button_ap() {
    // The interface is checked on one connection, and the password sent on
    // a second.
    for verbose in [false, true] {
        let cfg = Config {
            password: Some("Frogs123".into()),
            interface: Interface::AP_BUTTON,
            connections: 2,
            ..config()
        };
        let line = format!("password reset --new-password Toads456{}", flag(verbose));
        let r = run(&line, cfg).await;
        r.ok();
        assert_eq!(r.lines, only_verbose(verbose, text::password::SET));
        let (salt, key) = r.record.device.passwords[0];
        let mut expected = [0; 32];
        pbkdf2_sha256(b"Toads456", &salt, &mut expected);
        assert_eq!(key, expected);
        assert_eq!(
            r.record.kinds(),
            [airfrog_fake::awp::MessageType::AIRFROG_CMD.0]
        );
    }
}

#[tokio::test]
async fn password_reset_elsewhere_fails_without_sending_or_prompting() {
    for interface in [Interface::STATION, Interface::AP, Interface::AP_FIRST_SETUP] {
        let cfg = Config {
            password: Some("Frogs123".into()),
            interface,
            ..config()
        };
        let console = TestConsole {
            hidden: [Some("Toads456".to_string()), Some("Toads456".to_string())].into(),
            interactive: true,
            ..TestConsole::default()
        };
        let r = run_with("password reset", cfg, console, no_manifests()).await;
        assert_eq!(r.failure(), text::password::RESET_NOT_PERMITTED);
        assert!(r.lines.is_empty(), "{:?}", r.lines);
        assert!(r.record.received.is_empty());
    }
}

/// Over the button AP the password is prompted for, with no connection
/// open, after the interface is checked.
#[tokio::test]
async fn password_reset_prompts_twice_after_the_rule() {
    let cfg = Config {
        interface: Interface::AP_BUTTON,
        password: Some("Frogs123".into()),
        connections: 2,
        ..config()
    };
    let console = TestConsole {
        hidden: [Some("Toads456".to_string()), Some("Toads456".to_string())].into(),
        interactive: true,
        ..TestConsole::default()
    };
    let r = run_with("password reset", cfg, console, no_manifests()).await;
    r.ok();
    let mut expected: Vec<&str> = text::password::RULE.lines().collect();
    expected.extend([text::password::NEW_PROMPT, text::password::CONFIRM_PROMPT]);
    assert_eq!(r.lines, expected);
}

#[tokio::test]
async fn a_password_that_doesnt_follow_the_rule_fails_before_sending() {
    for weak in ["Toads45", "toads456", "TOADS456", "Toadsabc"] {
        let r = run(&format!("password set --new-password {weak}"), config()).await;
        assert_eq!(r.failure(), weak_failure(), "{weak}");
        assert!(r.record.device.passwords.is_empty());
    }
    let console = TestConsole {
        hidden: [Some("toads456".to_string())].into(),
        interactive: true,
        ..TestConsole::default()
    };
    let r = run_with("password set", config(), console, no_manifests()).await;
    assert_eq!(r.failure(), weak_failure());
    assert!(r.record.device.passwords.is_empty());
}

#[test]
fn the_rule_counts_characters_and_any_case_and_number() {
    use crate::network::follows_rule;
    assert!(follows_rule("Toads456"));
    assert!(follows_rule("Ünïcödé1"));
    assert!(!follows_rule("Ünïcöd1"));
    assert!(!follows_rule("toads456"));
    assert!(!follows_rule("TOADS456"));
    assert!(!follows_rule("Toadsabc"));
}

#[tokio::test]
async fn ap_mode_update_sets_the_ssid_and_password_over_the_ap() {
    for interface in [
        Interface::AP,
        Interface::AP_FIRST_SETUP,
        Interface::AP_BUTTON,
    ] {
        let cfg = Config {
            interface,
            ..config()
        };
        let r = run("ap-mode update --ssid frogs --password Lilypads", cfg).await;
        r.ok();
        assert_eq!(r.lines, [text::ap_mode::SAVED]);
        assert_eq!(r.record.device.ap_ssid, "frogs");
        assert_eq!(r.record.device.ap_password, "Lilypads");
    }
}

#[tokio::test]
async fn ap_mode_update_over_the_station_fails() {
    let r = run("ap-mode update --ssid frogs --password Lilypads", config()).await;
    assert_eq!(r.failure(), text::ap_mode::NOT_PERMITTED);
    assert_eq!(r.record.device.ap_ssid, Device::default().ap_ssid);
}

#[tokio::test]
async fn ap_mode_update_prompts_twice_and_checks_the_length() {
    // The interface is checked on one connection, and the settings sent on
    // a second once the password is entered.
    let cfg = Config {
        interface: Interface::AP,
        connections: 2,
        ..config()
    };
    let console = |answers: [&str; 2]| TestConsole {
        hidden: answers.map(|a| Some(a.to_string())).into(),
        interactive: true,
        ..TestConsole::default()
    };
    let r = run_with(
        "ap-mode update --ssid frogs",
        cfg.clone(),
        console(["Lilypads", "Lilypads"]),
        no_manifests(),
    )
    .await;
    r.ok();
    assert_eq!(r.record.device.ap_password, "Lilypads");

    // These fail after the interface's check, before the second connection.
    let unused = Config {
        connections: 1,
        ..cfg
    };
    let r = run_with(
        "ap-mode update --ssid frogs",
        unused.clone(),
        console(["Lilypads", "Lilypadz"]),
        no_manifests(),
    )
    .await;
    assert_eq!(r.failure(), text::password::NOT_MATCHING);

    let r = run_with(
        "ap-mode update --ssid frogs",
        unused,
        console(["short", "short"]),
        no_manifests(),
    )
    .await;
    assert_eq!(r.failure(), text::ap_mode::INVALID_PASSWORD);
}

/// A password outside 8 to 63 bytes fails before connecting, and an SSID
/// is required.
#[tokio::test]
async fn ap_mode_update_checks_the_password_and_requires_an_ssid() {
    use clap::Parser;
    for password in ["short", &"x".repeat(64)] {
        let cfg = Config {
            connections: 0,
            ..config()
        };
        let line = format!("ap-mode update --ssid frogs --password {password}");
        let r = run(&line, cfg).await;
        assert_eq!(r.failure(), text::ap_mode::INVALID_PASSWORD);
    }
    let line = "airfrog ap-mode update --password Lilypads";
    assert!(super::TestCli::try_parse_from(line.split_whitespace()).is_err());
}

#[test]
fn airfrog_keys_fails_on_an_invalid_key_or_a_repeated_key_id() {
    use crate::keys::parse_keys;
    let a = "11".repeat(32);
    let b = format!("{}{}", "11".repeat(8), "22".repeat(24));
    let c = "33".repeat(32);
    assert_eq!(
        parse_keys(&format!("{a}, {c}")).unwrap(),
        [[0x11; 32], [0x33; 32]]
    );
    assert!(parse_keys(&format!("{a},{b}")).is_err());
    assert!(parse_keys("").is_err());
    assert!(parse_keys(&"1".repeat(63)).is_err());
    assert!(parse_keys(&"zz".repeat(32)).is_err());
}

#[test]
fn the_default_keys_and_address_are_the_schemas() {
    let source = ManifestSource::default();
    if option_env!("AIRFROG_KEYS").is_none() {
        let keys: Vec<String> = source.keys.iter().map(hex::encode).collect();
        assert_eq!(keys, crate::schema::RELEASE_KEYS);
    }
    if option_env!("AIRFROG_MANIFEST").is_none() {
        assert_eq!(source.url, crate::schema::AIRFROG_MANIFEST);
    }
}

/// A manifest listed with a key must be signed with it, and one without a
/// key must be at an https address.
#[tokio::test]
async fn a_listed_manifest_is_checked_with_its_own_key() {
    let web = Web::start();
    let other = ed25519_dalek::SigningKey::from_bytes(&[5; 32]);
    let firmware = |key: Option<String>| {
        let mut at = serde_json::json!({ "url": web.url("/firmware.json") });
        if let Some(key) = key {
            at["key"] = key.into();
        }
        serde_json::json!({
            "type": "airfrog", "version": 1,
            "ui_manifest": at, "firmware_manifest": at,
            "support_firmware_manifest": at, "cli_manifest": at,
            "extensions_manifest": at, "js_library": web.url("/js/"),
            "full_access_websites": [],
        })
    };
    let body = serde_json::to_vec(
        &serde_json::json!({ "type": "firmware", "version": 1, "firmware": {} }),
    )
    .unwrap();
    web.put("/firmware.json", body.clone());
    web.put("/firmware.json.minisig", super::minisig(&body, &other));

    // Signed with the key listed for it, not a release key.
    let key = hex::encode(other.verifying_key().to_bytes());
    web.signed("/manifest.json", &firmware(Some(key)));
    web.source().firmware().await.unwrap();

    // A release key's signature doesn't do for a manifest listed with
    // another key.
    web.signed(
        "/manifest.json",
        &firmware(Some(hex::encode(test_public()))),
    );
    let e = web.source().firmware().await.err().unwrap();
    assert_eq!(
        e.to_string(),
        text::download::manifest_signature(&web.url("/firmware.json"))
    );

    // Without a key, an http address fails.
    web.signed("/manifest.json", &firmware(None));
    let e = web.source().firmware().await.err().unwrap();
    assert_eq!(
        e.to_string(),
        text::download::manifest_invalid(&web.url("/manifest.json"))
    );
}

#[tokio::test]
async fn the_airfrog_manifest_is_accepted_signed_by_any_release_key() {
    let web = Web::start();
    web.airfrog_manifest();
    let source = ManifestSource {
        keys: vec![[9; 32], test_public()],
        ..web.source()
    };
    source.airfrog().await.unwrap();
}

/// Signed firmware of the same version or newer installs over the station
/// and every access point.
#[tokio::test]
async fn signed_firmware_installs_over_the_station_and_every_ap() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("airfrog.bin");
    let fw = super::airfrog::image(1, "0.3.0");
    std::fs::write(&path, super::signed_file(&fw)).unwrap();
    for interface in [
        Interface::STATION,
        Interface::AP,
        Interface::AP_FIRST_SETUP,
        Interface::AP_BUTTON,
    ] {
        let cfg = Config {
            connections: 2,
            interface,
            ..config()
        };
        let r = run(&format!("program --firmware {}", path.display()), cfg).await;
        r.ok();
        assert_eq!(r.record.device.ota_image.as_deref(), Some(&fw[..]));
    }
}

/// Without a password, Airfrog saves a home network over the station and
/// serial but not over an access point.
#[tokio::test]
async fn wifi_join_without_a_password_fails_over_every_ap() {
    let line = "wifi join --wifi-ssid home --wifi-password password1";
    for interface in [
        Interface::AP,
        Interface::AP_FIRST_SETUP,
        Interface::AP_BUTTON,
    ] {
        let cfg = Config {
            interface,
            ..config()
        };
        let r = run(line, cfg).await;
        assert_eq!(r.failure(), text::wifi::airfrog_password_first("airfrog"));
        assert_eq!(r.record.device.ssid, Device::default().ssid);

        // The CLI connects again once the password is entered.
        let cfg = Config {
            interface,
            password: Some("Frogs123".into()),
            connections: 2,
            ..config()
        };
        let console = TestConsole {
            hidden: [Some("Frogs123".to_string())].into(),
            interactive: true,
            ..TestConsole::default()
        };
        let r = run_with(line, cfg, console, no_manifests()).await;
        r.ok();
        assert_eq!(r.record.device.ssid, "home");
    }
    let r = run(line, config()).await;
    r.ok();
    assert_eq!(r.record.device.ssid, "home");
}

/// A key Airfrog wasn't built with.
const OTHER_KEY: [u8; 32] = [8; 32];

/// An image signed with a key Airfrog doesn't have is sent with 74 zero
/// bytes, so it installs unsigned over the button AP and fails elsewhere.
#[tokio::test]
async fn firmware_signed_with_another_key_is_sent_unsigned() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("airfrog.bin");
    let fw = super::airfrog::image(1, "0.3.0");
    std::fs::write(&path, super::signed_file_by(&OTHER_KEY, &fw)).unwrap();
    let line = format!("program --firmware {}", path.display());

    let r = run(&line, config()).await;
    assert_eq!(r.failure(), text::program::UNSIGNED_NOT_PERMITTED);
    let begin = airfrog_fake::awp::Command::OTA_BEGIN.0;
    assert!(r.record.received.iter().all(|m| m.command != begin));

    let cfg = Config {
        connections: 2,
        interface: Interface::AP_BUTTON,
        ..config()
    };
    let r = run(&line, cfg).await;
    r.ok();
    assert_eq!(r.lines[0], text::program::UNSIGNED);
    assert_eq!(r.record.device.ota_image.as_deref(), Some(&fw[..]));
    let sent = r
        .record
        .received
        .iter()
        .find(|m| m.command == begin)
        .unwrap();
    assert_eq!(sent.fields[36..], [0; 74]);
}

#[tokio::test]
async fn an_extension_signed_with_another_key_is_sent_unsigned() {
    use airfrog_fake::awp::ExtensionFlag;
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("hello.bin");
    let image = super::extensions::ext_image(
        "hello",
        &serde_json::json!({ "name": "hello", "version": "0.1.0" }),
        1,
        [2, 4, 5],
    );
    std::fs::write(&path, super::signed_file_by(&OTHER_KEY, &image)).unwrap();
    let line = format!("extension install --file {}", path.display());

    let r = run(&line, config()).await;
    assert_eq!(r.failure(), text::extension::UNSIGNED_NOT_PERMITTED);

    let cfg = Config {
        interface: Interface::AP_BUTTON,
        ..config()
    };
    let r = run(&line, cfg).await;
    r.ok();
    assert_eq!(
        r.record.device.extensions[0].flags,
        ExtensionFlag::UNSIGNED.0
    );
}

/// The reconnect that confirms an update isn't checked, so released firmware
/// put back over the button AP on an Airfrog with only a test key is
/// confirmed by the test key's CLI, not reverted.
#[tokio::test]
async fn released_firmware_put_back_over_the_button_ap_is_confirmed() {
    let release_key = [8; 32];
    let released = "https://example.org/manifest.json";
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("airfrog-mini.bin");
    let fw = super::airfrog::image(1, "0.4.0");
    std::fs::write(&path, super::signed_file_by(&release_key, &fw)).unwrap();
    let cfg = Config {
        connections: 2,
        interface: Interface::AP_BUTTON,
        device: Device {
            ota_version: Some([0, 4, 0]),
            ota_release: Some((
                vec![airfrog_fake::public_key(&release_key)],
                released.to_string(),
            )),
            ..Device::default()
        },
        ..config()
    };
    let r = run(&format!("program --firmware {}", path.display()), cfg).await;
    r.ok();
    assert_eq!(r.lines.last().unwrap(), &text::program::updated("0.4.0"));
    let d = &r.record.device;
    assert_eq!(d.ota_image.as_deref(), Some(&fw[..]));
    assert!(!d.ota_pending, "OTA_CONFIRM wasn't sent");
    assert_eq!(d.manifest_url, released);
}

/// The failure of a password that doesn't follow the rule.
fn weak_failure() -> String {
    text::password::WEAK.to_string()
}

/// Over the network the command fails before the password is prompted for.
#[tokio::test]
async fn ap_mode_update_over_the_station_fails_before_prompting() {
    let console = TestConsole {
        hidden: [Some("Lilypads".to_string()), Some("Lilypads".to_string())].into(),
        interactive: true,
        ..TestConsole::default()
    };
    let r = run_with(
        "ap-mode update --ssid frogs",
        config(),
        console,
        no_manifests(),
    )
    .await;
    assert_eq!(r.failure(), text::ap_mode::NOT_PERMITTED);
    assert!(r.lines.is_empty(), "{:?}", r.lines);
    assert!(r.record.received.is_empty());
}
