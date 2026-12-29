// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! The commands on Airfrog itself.

use airfrog_fake::{Config, Device, FakeNetwork};

use super::{
    TestConsole, Web, config, flag, no_manifests, only_verbose, run, run_with, signed_file,
};
use crate::schema::{self, text};

/// A firmware image of the Airfrog project for `model` with `version`: one
/// segment, then the checksum at the end of a 16-byte block.
pub(crate) fn image(model: u16, version: &str) -> Vec<u8> {
    let mut image = vec![0u8; 4096];
    image[0] = 0xE9;
    image[1] = 1;
    image[28..32].copy_from_slice(&(4096u32 - 24 - 8 - 16).to_le_bytes());
    let chip: u16 = if model == 2 { 9 } else { 5 };
    image[12..14].copy_from_slice(&chip.to_le_bytes());
    image[32..36].copy_from_slice(&0xABCD_5432u32.to_le_bytes());
    image[48..48 + version.len()].copy_from_slice(version.as_bytes());
    image[80..80 + schema::PROJECT.len()].copy_from_slice(schema::PROJECT.as_bytes());
    let at = schema::IMAGE_MODEL_OFFSET;
    image[at..at + 2].copy_from_slice(&model.to_le_bytes());
    image
}

fn with_device(device: Device) -> Config {
    Config { device, ..config() }
}

#[tokio::test]
async fn inspect_displays_the_hardware_and_firmware() {
    let r = run("inspect", config()).await;
    r.ok();
    let d = Device::default();
    assert_eq!(r.lines[0], text::inspect::name("Mini"));
    let rows: Vec<(&str, &str)> = r.lines[1..]
        .iter()
        .map(|l| {
            let (label, value) = l.trim_start().split_once(':').unwrap();
            (label, value.trim())
        })
        .collect();
    assert_eq!(
        rows,
        [
            (
                text::inspect::FIRMWARE,
                text::inspect::version("0.3.0").as_str()
            ),
            (text::inspect::FACTORY, "v0.2.0 (5e6f7a8b)"),
            (text::inspect::BOOTLOADER, "v2 (9c0d1e2f)"),
            (text::inspect::HOSTNAME, "airfrog"),
            (text::inspect::SERIAL_NUMBER, d.serial.as_str()),
            (
                text::inspect::MCU,
                text::inspect::mcu_revision("ESP32-C3", 0, 4).as_str()
            ),
            (text::inspect::FLASH, text::inspect::mb(4).as_str()),
        ]
    );
    // Values after the colon are aligned within a block.
    let columns: Vec<usize> = r.lines[1..]
        .iter()
        .map(|l| l.len() - l.split_once(':').unwrap().1.trim_start().len())
        .collect();
    assert!(columns.windows(2).all(|w| w[0] == w[1]), "{:#?}", r.lines);
}

#[tokio::test]
async fn program_installs_a_signed_local_image_and_confirms_it() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("airfrog.bin");
    let fw = image(1, "0.4.0");
    std::fs::write(&path, signed_file(&fw)).unwrap();
    let cfg = Config {
        connections: 2,
        device: Device {
            ota_version: Some([0, 4, 0]),
            ..Device::default()
        },
        ..config()
    };
    let r = run(&format!("program --firmware {}", path.display()), cfg).await;
    r.ok();
    assert_eq!(
        r.lines,
        [
            text::program::updating("0.4.0"),
            text::program::VERIFYING.to_string(),
            text::program::restarting("0.4.0"),
            text::program::updated("0.4.0"),
        ]
    );
    // The fake checks the signature, so the image installed shows it was
    // sent, and the image went without its signature block.
    assert_eq!(r.record.device.ota_image.as_deref(), Some(&fw[..]));
    assert!(!r.record.device.ota_pending, "OTA_CONFIRM wasn't sent");
}

#[tokio::test]
async fn program_installs_an_unsigned_image_only_over_the_recovery_button_ap() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("airfrog.bin");
    let fw = image(1, "0.4.0");
    std::fs::write(&path, &fw).unwrap();
    let line = format!("program --firmware {}", path.display());
    for interface in [
        airfrog_fake::awp::Interface::STATION,
        airfrog_fake::awp::Interface::AP,
        airfrog_fake::awp::Interface::AP_FIRST_SETUP,
    ] {
        let r = run(
            &line,
            Config {
                interface,
                ..config()
            },
        )
        .await;
        // It fails before anything is sent or displayed.
        assert_eq!(r.failure(), text::program::UNSIGNED_NOT_PERMITTED);
        assert!(r.lines.is_empty(), "{:?}", r.lines);
        let begin = airfrog_fake::awp::Command::OTA_BEGIN.0;
        assert!(r.record.received.iter().all(|m| m.command != begin));
    }
    let cfg = Config {
        connections: 2,
        interface: airfrog_fake::awp::Interface::AP_BUTTON,
        device: Device {
            ota_version: Some([0, 4, 0]),
            ..Device::default()
        },
        ..config()
    };
    let r = run(&line, cfg).await;
    r.ok();
    assert_eq!(r.lines[0], text::program::UNSIGNED);
    assert_eq!(r.record.device.ota_image.as_deref(), Some(&fw[..]));
}

#[tokio::test]
async fn program_installs_older_firmware_only_over_the_recovery_button_ap() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("airfrog.bin");
    let fw = image(1, "0.2.9");
    std::fs::write(&path, signed_file(&fw)).unwrap();
    let line = format!("program --firmware {}", path.display());
    let r = run(&line, config()).await;
    assert_eq!(r.failure(), text::program::older_not_permitted("v0.3.0"));
    assert!(r.lines.is_empty(), "{:?}", r.lines);
    let begin = airfrog_fake::awp::Command::OTA_BEGIN.0;
    assert!(r.record.received.iter().all(|m| m.command != begin));
    assert_eq!(r.record.device.ota_image, None);
    let cfg = Config {
        connections: 2,
        interface: airfrog_fake::awp::Interface::AP_BUTTON,
        device: Device {
            ota_version: Some([0, 2, 9]),
            ..Device::default()
        },
        ..config()
    };
    run(&line, cfg).await.ok();
}

#[tokio::test]
async fn program_fails_for_a_file_with_anything_else_after_the_image() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("airfrog.bin");
    let mut file = signed_file(&image(1, "0.4.0"));
    file.push(0);
    std::fs::write(&path, file).unwrap();
    let r = run(&format!("program --firmware {}", path.display()), config()).await;
    assert_eq!(
        r.failure(),
        text::program::invalid_file(&path.display().to_string())
    );
    assert_eq!(r.record.device.ota_image, None);
}

/// Serves `fw`, signed, as the only Airfrog Mini release, 0.4.0.
pub(super) fn mini_release(web: &Web, fw: &[u8]) {
    web.airfrog_manifest();
    let file = signed_file(fw);
    web.put("/fw/airfrog-mini.bin", file.clone());
    let sum = hex::encode(<sha2::Sha256 as sha2::Digest>::digest(&file));
    web.signed(
        "/firmware.json",
        &serde_json::json!({
            "type": "firmware",
            "version": 1,
            "firmware": { "airfrog-mini": [{
                "version": "0.4.0",
                "commit": "1a2b3c4d",
                "image": { "url": web.url("/fw/airfrog-mini.bin"), "size": file.len(), "sha256": sum },
            }] },
            "latest": { "airfrog-mini": "0.4.0" },
        }),
    );
}

#[tokio::test]
async fn program_from_a_release_downloads_it() {
    let web = Web::start();
    let fw = image(1, "0.4.0");
    mini_release(&web, &fw);
    for verbose in [false, true] {
        let cfg = Config {
            connections: 2,
            device: Device {
                ota_version: Some([0, 4, 0]),
                ..Device::default()
            },
            ..config()
        };
        let line = format!("program{}", flag(verbose));
        let r = run_with(&line, cfg, TestConsole::default(), web.source()).await;
        r.ok();
        let mut expected = only_verbose(verbose, text::program::downloading("0.4.0"));
        expected.extend([
            text::program::updating("0.4.0"),
            text::program::VERIFYING.to_string(),
            text::program::restarting("0.4.0"),
            text::program::updated("0.4.0"),
        ]);
        assert_eq!(r.lines, expected);
        assert_eq!(r.record.device.ota_image.as_deref(), Some(&fw[..]));
    }
}

#[tokio::test]
async fn program_fails_where_airfrog_reverts() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("airfrog.bin");
    std::fs::write(&path, signed_file(&image(1, "0.4.0"))).unwrap();
    let cfg = Config {
        connections: 2,
        device: Device {
            ota_version: Some([0, 4, 0]),
            ota_fails_to_boot: true,
            ..Device::default()
        },
        ..config()
    };
    let r = run(&format!("program --firmware {}", path.display()), cfg).await;
    assert_eq!(r.failure(), text::program::reverted("0.3.0"));
    let confirm = airfrog_fake::awp::Command::OTA_CONFIRM.0;
    assert!(r.record.received.iter().all(|m| m.command != confirm));
}

/// A previous image of the same version is a revert too, as the running
/// image's SHA-256 is compared, not its version.
#[tokio::test]
async fn program_fails_where_airfrog_reverts_to_the_same_version() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("airfrog.bin");
    std::fs::write(&path, signed_file(&image(1, "0.3.0"))).unwrap();
    let cfg = Config {
        connections: 2,
        device: Device {
            ota_fails_to_boot: true,
            ..Device::default()
        },
        ..config()
    };
    let r = run(&format!("program --firmware {}", path.display()), cfg).await;
    assert_eq!(r.failure(), text::program::reverted("0.3.0"));
    let confirm = airfrog_fake::awp::Command::OTA_CONFIRM.0;
    assert!(r.record.received.iter().all(|m| m.command != confirm));
}

/// The new image running is success whatever version it reports.
#[tokio::test]
async fn program_succeeds_where_the_new_image_runs() {
    use sha2::Digest;
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("airfrog.bin");
    let fw = image(1, "0.4.0");
    std::fs::write(&path, signed_file(&fw)).unwrap();
    let cfg = Config {
        connections: 2,
        ..config()
    };
    let r = run(&format!("program --firmware {}", path.display()), cfg).await;
    r.ok();
    assert_eq!(r.lines.last().unwrap(), &text::program::updated("0.4.0"));
    let d = &r.record.device;
    assert_eq!(d.sha256[..], sha2::Sha256::digest(&fw)[..]);
    assert!(!d.ota_pending, "OTA_CONFIRM wasn't sent");
}

#[tokio::test]
async fn program_fails_for_another_model_before_writing() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("airfrog.bin");
    std::fs::write(&path, image(2, "0.4.0")).unwrap();
    let r = run(&format!("program --firmware {}", path.display()), config()).await;
    assert_eq!(
        r.failure(),
        text::program::wrong_model(&path.display().to_string())
    );
    assert_eq!(r.record.device.ota_image, None);
}

/// An update the CLI's own file check accepts, because the device reports
/// the image's model, which the device's firmware doesn't accept: the device's
/// failure is displayed.
#[tokio::test]
async fn program_displays_the_firmwares_refusal_of_another_model() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("airfrog.bin");
    std::fs::write(&path, signed_file(&image(2, "0.4.0"))).unwrap();
    let cfg = with_device(Device {
        model: 2,
        ota_model: Some(1),
        ..Device::default()
    });
    let r = run(&format!("program --firmware {}", path.display()), cfg).await;
    // The failure's text with the host, which the test doesn't know, between.
    let template = text::select::failed(
        "\0",
        &airfrog_client::AirfrogError::ImageInvalid.to_string(),
    );
    let (head, tail) = template.split_once('\0').unwrap();
    let failure = r.failure();
    assert!(
        failure.starts_with(head) && failure.ends_with(tail),
        "{failure}"
    );
    assert_eq!(r.record.device.ota_image, None);
}

#[test]
fn the_fakes_image_head_ends_with_the_model_number() {
    assert_eq!(airfrog_fake::IMAGE_HEAD_LEN, schema::IMAGE_MODEL_OFFSET + 2);
}

#[tokio::test]
async fn reboot_restarts_without_waiting() {
    let r = run("reboot", config()).await;
    r.ok();
    assert_eq!(r.lines, [text::reboot::RESTARTING]);
    assert_eq!(r.record.device.restarts, 1);
}

#[tokio::test]
async fn wifi_inspect_hides_the_connection_rows_while_not_connected() {
    let connected = run("wifi inspect", config()).await;
    connected.ok();
    assert_eq!(connected.lines[0], text::wifi::state(text::wifi::CONNECTED));
    assert_eq!(connected.lines.len(), 13);

    let device = Device {
        sta_state: airfrog_fake::awp::StaState::FAILED.0,
        sta_reason: airfrog_fake::awp::StaReason::WRONG_PASSWORD.0,
        ..Device::default()
    };
    let r = run("wifi inspect", with_device(device)).await;
    r.ok();
    assert_eq!(r.lines[0], text::wifi::state(text::wifi::WRONG_PASSWORD));
    let labels: Vec<&str> = r.lines[1..]
        .iter()
        .map(|l| l.trim_start().split_once(':').unwrap().0)
        .collect();
    assert_eq!(
        labels,
        [
            text::wifi::NETWORK,
            text::wifi::IP_ASSIGNMENT,
            text::wifi::MAC_ADDRESS,
            text::wifi::POWER_SAVE,
            text::wifi::RESCAN_INTERVAL,
            text::wifi::RESCAN_THRESHOLD,
        ]
    );
}

#[tokio::test]
async fn wifi_update_changes_only_the_settings_given() {
    for verbose in [false, true] {
        let r = run(
            &format!(
                "wifi update --wifi-power-save --rescan-interval 600{}",
                flag(verbose)
            ),
            with_device(Device {
                settings_flags: airfrog_fake::awp::SettingsFlag::RECOVERY.0,
                ..Device::default()
            }),
        )
        .await;
        r.ok();
        assert_eq!(r.lines, only_verbose(verbose, text::wifi::SAVED));
        let d = &r.record.device;
        assert_eq!(d.wifi_rescan_s, 600);
        assert_eq!(d.wifi_rescan_db, Device::default().wifi_rescan_db);
        assert_ne!(
            d.settings_flags & airfrog_fake::awp::SettingsFlag::WIFI_POWER_SAVE.0,
            0
        );
        assert_ne!(
            d.settings_flags & airfrog_fake::awp::SettingsFlag::RECOVERY.0,
            0
        );
    }
}

/// Invalid option values fail when the command line is parsed, in clap's
/// form with a range as A-B.
#[test]
fn invalid_values_fail_as_the_command_line_is_parsed() {
    use clap::Parser;
    for (line, message) in [
        (
            "wifi update --rescan-interval 30",
            "30 is not 0 or in 60-4294967295",
        ),
        (
            "wifi update --rescan-interval abc",
            "invalid digit found in string",
        ),
        ("wifi update --rescan-threshold 150", "150 is not in 1-100"),
        (
            "target-settings update --check-interval 65536",
            "65536 is not in 0-65535",
        ),
        (
            "target-settings update --boot-window 10001",
            "10001 is not in 0-10000",
        ),
        (
            "target peek --address 0 --length 0",
            "0 is not in 1-4294967295",
        ),
        (
            "target peek --address 0 --length 4 --width 3",
            "[possible values: 1, 2, 4]",
        ),
        (
            "wifi join --wifi-ssid 123456789012345678901234567890123",
            "length 33 is not in 1-32",
        ),
        (
            "wifi join --wifi-ssid N --wifi-password abc",
            "length 3 is not 0 or in 8-63",
        ),
        (
            "wifi join --wifi-ssid N --ip-address 1.2.3",
            "not an IP address",
        ),
        (
            "wifi join --wifi-ssid N --ip-address 0.0.0.0",
            "not an IP address",
        ),
        (
            "wifi join --wifi-ssid N --ip-address 1.2.3.4 --subnet-mask 255.0.255.0",
            "not a subnet mask",
        ),
        (
            "wifi join --wifi-ssid N --ip-address 1.2.3.4",
            "the following required arguments were not provided:\n  --subnet-mask <MASK>",
        ),
        ("hostname update --hostname bad-", "not a hostname"),
        (
            "hostname update --hostname h012345678901234567890123456789ab",
            "not a hostname",
        ),
        ("host-alias add --host-alias bad_alias", "not a hostname"),
        ("program --version 0.3", "not a version"),
        (
            "password set --new-password=",
            "a value is required for '--new-password <PASSWORD>' but none was supplied",
        ),
    ] {
        let e = super::TestCli::try_parse_from(
            std::iter::once("airfrog").chain(line.split_whitespace()),
        )
        .err()
        .unwrap_or_else(|| panic!("{line} parsed"));
        assert!(e.to_string().contains(message), "{line}: {e}");
    }
}

#[tokio::test]
async fn wifi_scan_lists_networks_with_their_security() {
    let device = Device {
        networks: Some(vec![
            FakeNetwork {
                rssi: -52,
                security: 0,
                ssid: "MyNetwork".into(),
            },
            FakeNetwork {
                rssi: -70,
                security: 1,
                ssid: "Neighbour".into(),
            },
            FakeNetwork {
                rssi: -81,
                security: 2,
                ssid: "Office".into(),
            },
        ]),
        scan_polls: 2,
        ..Device::default()
    };
    let r = run("wifi scan", with_device(device)).await;
    r.ok();
    assert_eq!(
        r.lines,
        [
            text::wifi::SCANNING.to_string(),
            text::wifi::found(3),
            text::wifi::network_row("MyNetwork", &text::wifi::dbm(-52)),
            text::wifi::network_row_note(
                "Neighbour",
                &text::wifi::dbm(-70),
                text::wifi::PASSWORD_PROTECTED
            ),
            text::wifi::network_row_note(
                "Office",
                &text::wifi::dbm(-81),
                text::wifi::NOT_SUPPORTED
            ),
        ]
    );
}

#[tokio::test]
async fn wifi_scan_fails_when_the_scan_fails() {
    let r = run(
        "wifi scan",
        with_device(Device {
            networks: None,
            ..Device::default()
        }),
    )
    .await;
    assert_eq!(r.failure(), text::wifi::SCAN_FAILED);
}

#[tokio::test]
async fn wifi_join_prompts_for_the_password() {
    let console = TestConsole {
        hidden: [Some("secret123".to_string())].into(),
        interactive: true,
        ..TestConsole::default()
    };
    let r = run_with(
        "wifi join --wifi-ssid Office",
        config(),
        console,
        no_manifests(),
    )
    .await;
    r.ok();
    assert_eq!(
        r.lines,
        [
            text::wifi::password_prompt("Office"),
            text::wifi::joining("Office")
        ]
    );
    assert_eq!(r.record.device.ssid, "Office");
    assert_eq!(r.record.device.wifi_password.as_deref(), Some("secret123"));
}

#[tokio::test]
async fn wifi_join_without_a_terminal_requires_the_password() {
    let r = run(
        "wifi join --wifi-ssid Office",
        Config {
            connections: 0,
            ..config()
        },
    )
    .await;
    assert_eq!(r.failure(), text::wifi::PASSWORD_REQUIRED);
}

#[tokio::test]
async fn wifi_join_retains_the_password_and_sets_a_static_address() {
    let r = run(
        "wifi join --wifi-ssid Office --retain-wifi-password --ip-address 192.168.1.50 \
         --subnet-mask 255.255.255.0 --gateway 192.168.1.1",
        config(),
    )
    .await;
    r.ok();
    let d = &r.record.device;
    assert_eq!(d.wifi_password.as_deref(), Some("password1"));
    assert!(d.static_ip);
    assert_eq!(d.ipv4.to_string(), "192.168.1.50");
    assert_eq!(d.dns.to_string(), "0.0.0.0");
}

#[tokio::test]
async fn ap_mode_off_fails_until_airfrog_joins_a_network() {
    let device = Device {
        ap_on: true,
        sta_state: airfrog_fake::awp::StaState::CONNECTING.0,
        ..Device::default()
    };
    let r = run("ap-mode off", with_device(device)).await;
    assert_eq!(r.failure(), text::ap_mode::NOT_JOINED);

    for verbose in [false, true] {
        let r = super::run(
            &format!("ap-mode off{}", flag(verbose)),
            with_device(Device {
                ap_on: true,
                ..Device::default()
            }),
        )
        .await;
        r.ok();
        assert_eq!(r.lines, only_verbose(verbose, text::ap_mode::STOPPED));
        assert!(!r.record.device.ap_on);
    }

    let r = super::run("ap-mode off", config()).await;
    r.ok();
    assert_eq!(r.lines, [text::ap_mode::state(text::wifi::OFF)]);
}

#[tokio::test]
async fn ap_mode_inspect_displays_the_access_point() {
    let device = Device {
        ap_on: true,
        ap_stations: 1,
        ..Device::default()
    };
    let r = run("ap-mode inspect", with_device(device)).await;
    r.ok();
    assert_eq!(r.lines[0], text::ap_mode::state(text::wifi::ON));
    assert!(r.lines[1].ends_with("airfrog-1A2B"));
    assert!(r.lines[2].ends_with("192.168.4.1"));
    assert!(r.lines[3].ends_with(" 1"));
}

#[tokio::test]
async fn hostname_update_changes_it() {
    let r = run("hostname update --hostname airfrog-2", config()).await;
    r.ok();
    assert_eq!(r.record.device.hostname, "airfrog-2");
    assert_eq!(r.lines.join("\n"), text::hostname::changed("airfrog-2"));
}

#[tokio::test]
async fn hostname_update_to_a_name_in_use_requires_force() {
    let device = || Device {
        other_hostnames: vec![("bench".to_string(), "192.168.0.145".parse().unwrap())],
        ..Device::default()
    };
    let r = run("hostname update --hostname Bench", with_device(device())).await;
    assert_eq!(
        r.failure(),
        text::hostname::in_use("Bench", "192.168.0.145")
    );
    assert_eq!(r.record.device.hostname, "airfrog");

    let r = run(
        "hostname update --hostname bench --force",
        with_device(device()),
    )
    .await;
    r.ok();
    assert_eq!(r.record.device.hostname, "bench");
    assert_eq!(
        r.lines.join("\n"),
        text::hostname::changed_in_use("bench", "192.168.0.145")
    );
}

/// The values of `inspect`'s factory app and bootloader rows.
async fn factory_and_bootloader(device: Device) -> [String; 2] {
    let r = run("inspect", with_device(device)).await;
    r.ok();
    [text::inspect::FACTORY, text::inspect::BOOTLOADER].map(|label| {
        let row = r
            .lines
            .iter()
            .find_map(|l| l.trim_start().strip_prefix(label)?.strip_prefix(':'));
        row.unwrap().trim().to_string()
    })
}

#[tokio::test]
async fn inspect_displays_unknown_for_a_factory_app_it_cant_read() {
    let device = Device {
        factory_version: [0; 3],
        factory_commit: String::new(),
        bootloader: 0,
        ..Device::default()
    };
    let unknown = text::inspect::UNKNOWN;
    assert_eq!(factory_and_bootloader(device).await, [unknown, unknown]);

    let device = Device {
        factory_commit: String::new(),
        bootloader_commit: String::new(),
        ..Device::default()
    };
    assert_eq!(factory_and_bootloader(device).await, ["v0.2.0", "v2"]);
}

#[tokio::test]
async fn inspect_warns_of_a_clash() {
    let device = Device {
        hostname_in_use: Some("airfrog-2".to_string()),
        ..Device::default()
    };
    let r = run("inspect", with_device(device)).await;
    r.ok();
    let in_use = r
        .lines
        .iter()
        .position(|l| l.trim_start().starts_with(text::inspect::HOSTNAME_IN_USE))
        .unwrap();
    assert!(r.lines[in_use].ends_with(" airfrog-2"));
    let configured = r.lines[in_use - 1].trim_start();
    assert!(configured.starts_with(text::inspect::HOSTNAME) && configured.ends_with(" airfrog"));
    assert_eq!(
        r.lines.last().unwrap(),
        &text::inspect::clash("airfrog", "airfrog-2")
    );
}

#[test]
fn scan_finds_a_clash_from_the_configured_hostname() {
    let found = |hostname: &str, configured: Option<&str>| airfrog_client::FoundAirfrog {
        hostname: hostname.to_string(),
        configured_hostname: configured.map(str::to_string),
        address: "192.168.0.146".parse().unwrap(),
    };
    let clash = |f| crate::select::clash(&f).map(str::to_string);
    assert_eq!(
        clash(found("airfrog-2.local", Some("airfrog"))).as_deref(),
        Some("airfrog")
    );
    assert_eq!(clash(found("Airfrog.local", Some("airfrog"))), None);
    assert_eq!(clash(found("airfrog-2.local", None)), None);
}

/// R3: `scan --verbose` adds a line under a clash row when the configured
/// hostname answers, and leaves the row as it is.
#[test]
fn scan_verbose_adds_the_device_using_the_configured_hostname() {
    let found = |hostname: &str, configured: &str, address: &str| airfrog_client::FoundAirfrog {
        hostname: hostname.to_string(),
        configured_hostname: Some(configured.to_string()),
        address: address.parse().unwrap(),
    };
    let found = [
        found("airfrog-1a2b.local", "airfrog-1a2b", "192.168.0.145"),
        found("airfrog2-2.local", "airfrog2", "192.168.0.179"),
    ];
    let rows = vec![
        text::scan::found(2),
        text::scan::row("airfrog-1a2b.local", "192.168.0.145"),
        text::scan::clash_row("airfrog2-2.local", "192.168.0.179", "airfrog2"),
    ];
    let user: std::net::Ipv4Addr = "192.168.0.239".parse().unwrap();
    let mut asked = Vec::new();
    let lines = crate::select::scan_lines(&found, true, |name| {
        asked.push(name.to_string());
        Ok(Some(user))
    })
    .unwrap();
    assert_eq!(
        asked,
        ["airfrog2"],
        "only the clashing Airfrog is looked up"
    );
    let mut answered = rows.clone();
    answered.push(text::scan::clash_user("airfrog2", "192.168.0.239"));
    assert_eq!(lines, answered);

    let lines = crate::select::scan_lines(&found, true, |_| Ok(None)).unwrap();
    assert_eq!(lines, rows, "no line when nothing answers");

    let lines = crate::select::scan_lines(&found, false, |_| panic!("looked up without --verbose"))
        .unwrap();
    assert_eq!(lines, rows);

    let lines = crate::select::scan_lines(&[], true, |_| Ok(None)).unwrap();
    assert_eq!(lines, [text::scan::NONE]);
}

#[tokio::test]
async fn password_set_sets_a_key_and_fails_where_one_is_set() {
    for verbose in [false, true] {
        let line = format!("password set --new-password Secret12{}", flag(verbose));
        let r = super::run(&line, config()).await;
        r.ok();
        assert_eq!(r.lines, only_verbose(verbose, text::password::SET));
        assert_eq!(r.record.device.passwords.len(), 1);
        assert_ne!(r.record.device.passwords[0].1, [0; 32]);
    }

    let cfg = Config {
        password: Some("old".into()),
        connections: 2,
        ..config()
    };
    let console = TestConsole {
        hidden: [Some("old".to_string())].into(),
        interactive: true,
        ..TestConsole::default()
    };
    let r = run_with(
        "password set --new-password Secret12",
        cfg,
        console,
        no_manifests(),
    )
    .await;
    assert_eq!(r.failure(), text::password::already_set("airfrog"));
}

#[tokio::test]
async fn password_update_replaces_the_password() {
    for verbose in [false, true] {
        let cfg = Config {
            password: Some("old".into()),
            connections: 2,
            ..config()
        };
        let console = TestConsole {
            hidden: [Some("old".to_string())].into(),
            interactive: true,
            ..TestConsole::default()
        };
        let line = format!("password update --new-password Secret12{}", flag(verbose));
        let r = run_with(&line, cfg, console, no_manifests()).await;
        r.ok();
        assert_eq!(r.lines.iter().any(|l| l == text::password::SET), verbose);
        assert_eq!(r.record.device.passwords.len(), 1);
    }
}

#[tokio::test]
async fn password_update_requires_a_password_and_matching_prompts() {
    let r = run("password update --new-password Secret12", config()).await;
    assert_eq!(r.failure(), text::password::not_set("airfrog"));

    let console = TestConsole {
        hidden: [
            Some("old".to_string()),
            Some("Secret12".to_string()),
            Some("Secret13".to_string()),
        ]
        .into(),
        interactive: true,
        ..TestConsole::default()
    };
    let cfg = Config {
        password: Some("old".into()),
        connections: 2,
        ..config()
    };
    let r = run_with("password update", cfg, console, no_manifests()).await;
    assert_eq!(r.failure(), text::password::NOT_MATCHING);
    assert!(r.record.device.passwords.is_empty());
}

#[tokio::test]
async fn password_remove_prompts_and_sends_a_zero_key() {
    let cfg = || Config {
        password: Some("old".into()),
        connections: 2,
        ..config()
    };
    let console = |answer| TestConsole {
        hidden: [Some("old".to_string())].into(),
        confirms: [answer].into(),
        interactive: true,
        ..TestConsole::default()
    };
    for (verbose, last) in [
        (false, text::password::CONFIRM_REMOVE),
        (true, text::password::REMOVED),
    ] {
        let line = format!("password remove{}", flag(verbose));
        let r = run_with(&line, cfg(), console(true), no_manifests()).await;
        r.ok();
        assert_eq!(r.lines.last().unwrap(), last);
        assert_eq!(r.record.device.passwords, [([0; 16], [0; 32])]);
    }

    let r = run_with("password remove", cfg(), console(false), no_manifests()).await;
    r.ok();
    assert_eq!(r.lines.last().unwrap(), text::prompt::ABORTED);
    assert!(r.record.device.passwords.is_empty());
}

#[tokio::test]
async fn a_password_required_without_a_terminal_fails() {
    let cfg = Config {
        password: Some("old".into()),
        connections: 1,
        ..config()
    };
    let r = run("inspect", cfg).await;
    assert!(matches!(r.result, Err(crate::Error::PasswordRequired(_))));
}

#[tokio::test]
async fn host_aliases_are_added_listed_and_removed() {
    for verbose in [false, true] {
        let line = format!("host-alias add --host-alias printer.lan{}", flag(verbose));
        let r = super::run(&line, config()).await;
        r.ok();
        let added = text::host_alias::added("printer.lan");
        assert_eq!(r.lines, only_verbose(verbose, added));
        assert_eq!(r.record.device.host_aliases, ["printer.lan"]);
    }

    let device = Device {
        host_aliases: vec!["printer.lan".into()],
        ..Device::default()
    };
    let r = super::run(
        "host-alias add --host-alias PRINTER.lan",
        with_device(device.clone()),
    )
    .await;
    assert_eq!(r.failure(), text::host_alias::exists("PRINTER.lan"));
    let r = super::run("host-alias list", with_device(device.clone())).await;
    assert_eq!(r.lines, ["printer.lan"]);
    for verbose in [false, true] {
        let line = format!(
            "host-alias remove --host-alias printer.lan{}",
            flag(verbose)
        );
        let r = super::run(&line, with_device(device.clone())).await;
        r.ok();
        let removed = text::host_alias::removed("printer.lan");
        assert_eq!(r.lines, only_verbose(verbose, removed));
        assert!(r.record.device.host_aliases.is_empty());
    }
    let r = super::run("host-alias remove --host-alias printer.lan", config()).await;
    assert_eq!(r.failure(), text::host_alias::not_present("printer.lan"));

    let full = Device {
        host_aliases: (0..4).map(|i| format!("a{i}.lan")).collect(),
        ..Device::default()
    };
    let r = super::run("host-alias add --host-alias new.lan", with_device(full)).await;
    assert_eq!(r.failure(), text::host_alias::TOO_MANY);
}

#[tokio::test]
async fn authorised_websites_are_added_as_a_browser_reports_them() {
    for verbose in [false, true] {
        let line = format!(
            "authorised-website add --website OneROM.org{}",
            flag(verbose)
        );
        let r = super::run(&line, config()).await;
        r.ok();
        assert_eq!(r.record.device.websites, ["https://onerom.org"]);
        let added = text::website::added("onerom.org");
        assert_eq!(r.lines, only_verbose(verbose, added));
    }

    let device = Device {
        websites: vec!["https://onerom.org".into(), "http://127.0.0.1:18091".into()],
        ..Device::default()
    };
    let r = super::run("authorised-website list", with_device(device.clone())).await;
    assert_eq!(r.lines, ["onerom.org", "http://127.0.0.1:18091"]);
    let r = super::run(
        "authorised-website add --website onerom.org",
        with_device(device.clone()),
    )
    .await;
    assert_eq!(r.failure(), text::website::exists("onerom.org"));
    for verbose in [false, true] {
        let line = format!(
            "authorised-website remove --website http://127.0.0.1:18091/{}",
            flag(verbose)
        );
        let r = super::run(&line, with_device(device.clone())).await;
        r.ok();
        assert_eq!(r.record.device.websites, ["https://onerom.org"]);
        let removed = text::website::removed("http://127.0.0.1:18091");
        assert_eq!(r.lines, only_verbose(verbose, removed));
    }
    let r = super::run("authorised-website remove --website onerom.org", config()).await;
    assert_eq!(r.failure(), text::website::not_authorised("onerom.org"));
    let r = super::run(
        "authorised-website add --website https://onerom.org/path",
        Config {
            connections: 0,
            ..config()
        },
    )
    .await;
    assert_eq!(
        r.failure(),
        text::website::invalid("https://onerom.org/path")
    );
}

#[test]
fn a_website_drops_the_default_port_and_lower_cases_the_host() {
    use crate::network::website;
    assert_eq!(
        website("Example.COM:443").as_deref(),
        Some("https://example.com")
    );
    assert_eq!(
        website("http://example.com:80").as_deref(),
        Some("http://example.com")
    );
    assert_eq!(
        website("http://example.com:8080").as_deref(),
        Some("http://example.com:8080")
    );
    assert_eq!(website("ftp://example.com"), None);
    assert_eq!(website("https://user@example.com"), None);
    assert_eq!(website("example.com?"), None);
}
