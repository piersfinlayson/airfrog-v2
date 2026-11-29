// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! `airfrog led`.

use airfrog_client::AirfrogError;
use airfrog_fake::awp::{ErrorCode, SettingsFlag, StatusLedMode};
use airfrog_fake::{Config, Device, RGB_MAX_COUNT};
use clap::Parser;

use super::{TestCli, config, run};
use crate::args::parse_colour;
use crate::schema::text::{self, led as t};

fn with_device(device: Device) -> Config {
    Config { device, ..config() }
}

/// Each line after a title as its label and value.
fn rows(lines: &[String]) -> Vec<(&str, &str)> {
    lines
        .iter()
        .map(|l| {
            let (label, value) = l.trim_start().split_once(':').unwrap();
            (label, value.trim())
        })
        .collect()
}

#[tokio::test]
async fn inspect_displays_the_status_led_and_the_colours() {
    let r = run("led inspect", config()).await;
    r.ok();
    assert_eq!(r.lines.len(), 6, "{:#?}", r.lines);
    assert_eq!(r.lines[0], t::STATUS_TITLE);
    assert_eq!(
        rows(&r.lines[1..3]),
        [(t::SETTING, t::ENABLED), (t::OVERRIDE, t::AUTO)]
    );
    assert_eq!(r.lines[3], t::RGB_TITLE);
    assert_eq!(
        rows(&r.lines[4..]),
        [(t::CURRENT, "#000000"), (t::BOOT, "#000000")]
    );

    let device = Device {
        settings_flags: SettingsFlag::STATUS_LED_DISABLED.0,
        status_led: StatusLedMode::ON.0,
        rgb: vec![[0xFF, 0x60, 0x00], [0x01, 0x02, 0xAB]],
        rgb_boot: vec![[0xFF, 0, 0]],
        ..Device::default()
    };
    let r = run("led inspect", with_device(device)).await;
    r.ok();
    assert_eq!(
        rows(&r.lines[1..3]),
        [(t::SETTING, t::DISABLED), (t::OVERRIDE, t::ON)]
    );
    assert_eq!(
        rows(&r.lines[4..]),
        [(t::CURRENT, "#FF6000 #0102AB"), (t::BOOT, "#FF0000")]
    );

    let device = Device {
        status_led: StatusLedMode::OFF.0,
        ..Device::default()
    };
    let r = run("led inspect", with_device(device)).await;
    assert_eq!(rows(&r.ok().lines[2..3]), [(t::OVERRIDE, t::OFF)]);
}

#[tokio::test]
async fn update_changes_only_the_status_led_setting() {
    let device = Device {
        settings_flags: SettingsFlag::RECOVERY.0,
        ..Device::default()
    };
    let r = run("led update --status-led-disabled", with_device(device)).await;
    r.ok();
    assert!(r.lines.is_empty(), "{:?}", r.lines);
    assert_eq!(
        r.record.device.settings_flags,
        SettingsFlag::RECOVERY.0 | SettingsFlag::STATUS_LED_DISABLED.0
    );

    let device = Device {
        settings_flags: SettingsFlag::STATUS_LED_DISABLED.0,
        ..Device::default()
    };
    let r = run(
        "led update --status-led-disabled false --verbose",
        with_device(device),
    )
    .await;
    r.ok();
    assert_eq!(r.lines, [t::SAVED]);
    assert_eq!(r.record.device.settings_flags, 0);
}

#[tokio::test]
async fn status_sets_and_clears_the_override() {
    for (line, before, mode, done) in [
        (
            "led status on",
            StatusLedMode::OFF,
            StatusLedMode::ON,
            t::OVERRIDE_SET,
        ),
        (
            "led status off",
            StatusLedMode::ON,
            StatusLedMode::OFF,
            t::OVERRIDE_SET,
        ),
        (
            "led status auto",
            StatusLedMode::ON,
            StatusLedMode::AUTO,
            t::OVERRIDE_CLEARED,
        ),
    ] {
        for verbose in [false, true] {
            let device = Device {
                status_led: before.0,
                ..Device::default()
            };
            let line = if verbose {
                format!("{line} --verbose")
            } else {
                line.to_string()
            };
            let r = run(&line, with_device(device)).await;
            r.ok();
            let lines: &[&str] = if verbose { &[done] } else { &[] };
            assert_eq!(r.lines, lines, "{line}");
            assert_eq!(r.record.device.status_led, mode.0, "{line}");
        }
    }
}

#[tokio::test]
async fn locate_starts_the_locate_pattern() {
    let r = run("led locate", config()).await;
    r.ok();
    assert!(r.lines.is_empty(), "{:?}", r.lines);
    assert_eq!(r.record.device.locates, 1);
    let r = run("led locate --verbose", config()).await;
    r.ok();
    assert_eq!(r.lines, [t::LOCATING]);
}

#[tokio::test]
async fn rgb_sets_the_current_colours_by_default() {
    let r = run("led rgb --colour red --colour 00ff00", config()).await;
    r.ok();
    assert!(r.lines.is_empty(), "{:?}", r.lines);
    let d = &r.record.device;
    assert_eq!(d.rgb, [[0xFF, 0, 0], [0, 0xFF, 0]]);
    assert_eq!(d.rgb_boot, [[0, 0, 0]]);

    let r = run("led rgb --colour blue --verbose", config()).await;
    r.ok();
    assert_eq!(r.lines, [t::CURRENT_SET]);

    let r = run("led rgb --colour blue --current --verbose", config()).await;
    r.ok();
    assert_eq!(r.lines, [t::CURRENT_SET]);
    assert_eq!(r.record.device.rgb, [[0, 0, 0xFF]]);
}

#[tokio::test]
async fn rgb_with_boot_stores_the_boot_colours() {
    let r = run("led rgb --colour red --colour off --boot", config()).await;
    r.ok();
    assert!(r.lines.is_empty(), "{:?}", r.lines);
    let d = &r.record.device;
    assert_eq!(d.rgb_boot, [[0xFF, 0, 0], [0, 0, 0]]);
    assert_eq!(d.rgb, [[0, 0, 0]]);

    let r = run("led rgb --colour red --boot --verbose", config()).await;
    r.ok();
    assert_eq!(r.lines, [t::BOOT_SAVED]);

    let r = run("led rgb --colour pink --boot --current", config()).await;
    r.ok();
    assert!(r.lines.is_empty(), "{:?}", r.lines);
    let r = run("led rgb --colour pink --boot --current --verbose", config()).await;
    r.ok();
    assert_eq!(r.lines, [t::CURRENT_SET, t::BOOT_SAVED]);
    let d = &r.record.device;
    assert_eq!(
        (d.rgb.as_slice(), d.rgb_boot.as_slice()),
        (&[[0xFF, 0x40, 0x60]][..], &[[0xFF, 0x40, 0x60]][..])
    );
}

#[tokio::test]
async fn rgb_with_more_colours_than_airfrog_supports_fails() {
    let colours = " --colour white".repeat(usize::from(RGB_MAX_COUNT) + 1);
    let r = run(&format!("led rgb{colours}"), config()).await;
    assert_eq!(r.failure(), t::too_many(RGB_MAX_COUNT));
    assert_eq!(r.record.device.rgb, [[0, 0, 0]]);

    let colours = " --colour white".repeat(usize::from(RGB_MAX_COUNT));
    let r = run(&format!("led rgb{colours}"), config()).await;
    r.ok();
    assert_eq!(r.record.device.rgb.len(), usize::from(RGB_MAX_COUNT));
}

#[tokio::test]
async fn rgb_fails_when_the_boot_colours_arent_stored() {
    let device = Device {
        rgb_boot_error: Some(ErrorCode::NO_SPACE),
        ..Device::default()
    };
    let r = run(
        "led rgb --colour red --boot --current --verbose",
        with_device(device),
    )
    .await;
    assert_eq!(r.failure(), t::NO_SPACE);
    assert!(r.lines.is_empty(), "{:?}", r.lines);
    assert_eq!(r.record.device.rgb, [[0, 0, 0]]);

    let device = Device {
        rgb_boot_error: Some(ErrorCode::INTERNAL_ERROR),
        ..Device::default()
    };
    let r = run("led rgb --colour red --boot", with_device(device)).await;
    let internal = AirfrogError::Code(ErrorCode::INTERNAL_ERROR.0).to_string();
    let failure = r.failure();
    assert!(
        failure.starts_with("Hit an error") && failure.ends_with(&internal),
        "{failure}"
    );
}

#[test]
fn colours_have_one_roms_forms_and_off() {
    for (s, rgb) in [
        ("red", [0xFF, 0x00, 0x00]),
        ("green", [0x00, 0xFF, 0x00]),
        ("blue", [0x00, 0x00, 0xFF]),
        ("white", [0xFF, 0xFF, 0xFF]),
        ("yellow", [0xFF, 0xFF, 0x00]),
        ("cyan", [0x00, 0xFF, 0xFF]),
        ("magenta", [0xFF, 0x00, 0xFF]),
        ("orange", [0xFF, 0x60, 0x00]),
        ("purple", [0x80, 0x00, 0xFF]),
        ("pink", [0xFF, 0x40, 0x60]),
        ("off", [0x00, 0x00, 0x00]),
        ("Red", [0xFF, 0x00, 0x00]),
        ("OFF", [0x00, 0x00, 0x00]),
        ("#FF8000", [0xFF, 0x80, 0x00]),
        ("#ff8000", [0xFF, 0x80, 0x00]),
        ("0x123456", [0x12, 0x34, 0x56]),
        ("0XabCDef", [0xAB, 0xCD, 0xEF]),
        ("a0b1c2", [0xA0, 0xB1, 0xC2]),
    ] {
        assert_eq!(parse_colour(s), Ok(rgb), "{s}");
    }
    for s in [
        "",
        "chartreuse",
        "#FFF",
        "FF80000",
        "#GG0000",
        "+12345",
        "0x+12345",
        "##FF8000",
        "#0xFF8000",
        "ff 800",
    ] {
        assert_eq!(
            parse_colour(s),
            Err(text::args::NOT_COLOUR.to_string()),
            "{s}"
        );
    }
}

fn parse(line: &str) -> Result<TestCli, clap::Error> {
    TestCli::try_parse_from(std::iter::once("airfrog").chain(line.split_whitespace()))
}

#[test]
fn invalid_led_command_lines_fail_as_they_are_parsed() {
    for (line, message) in [
        (
            "led rgb --colour chartreuse",
            "invalid value 'chartreuse' for '--colour <COLOUR>': not a colour",
        ),
        (
            "led rgb",
            "the following required arguments were not provided:\n  --colour <COLOUR>",
        ),
        (
            "led rgb --current",
            "the following required arguments were not provided:\n  --colour <COLOUR>",
        ),
        (
            "led rgb --boot",
            "the following required arguments were not provided:\n  --colour <COLOUR>",
        ),
        (
            "led rgb --current --boot",
            "the following required arguments were not provided:\n  --colour <COLOUR>",
        ),
        (
            "led update",
            "the following required arguments were not provided:\n  <--status-led-disabled [<BOOL>]>",
        ),
        (
            "led update --status-led-disabled maybe",
            "invalid value 'maybe'",
        ),
        ("led status", "Usage: airfrog led status [OPTIONS] <MODE>"),
        ("led status flash", "unrecognized subcommand 'flash'"),
    ] {
        let e = parse(line).err().unwrap_or_else(|| panic!("{line} parsed"));
        assert!(e.to_string().contains(message), "{line}: {e}");
    }
}

#[test]
fn every_led_command_works_over_serial() {
    for line in [
        "led inspect --serial-adapter PORT",
        "led update --status-led-disabled --serial-adapter PORT",
        "led status on --serial-adapter PORT",
        "led --serial-adapter PORT status auto",
        "led rgb --colour red --serial-adapter PORT",
        "led locate --serial-adapter PORT",
    ] {
        let cli = parse(line).unwrap_or_else(|e| panic!("{line}: {e}"));
        assert_eq!(cli.command.serial_adapter(), Some("PORT"), "{line}");
    }
}
