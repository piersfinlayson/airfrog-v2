// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! `target`, `target-settings` and `target-board`.

use std::collections::BTreeSet;
use std::sync::Arc;
use std::time::{Duration, Instant};

use airfrog_client::{Airfrog, AirfrogError};
use airfrog_fake::awp::{ErrorCode, MessageType, Operation, Service};
use airfrog_fake::{Config, Device, Fake, Fault, Record, SerialDevice, Target};
use clap::Parser;

use super::{
    TestConsole, built_for, config, flag, no_manifests, only_verbose, run, run_on, serial_airfrog,
};
use crate::Context;
use crate::args::TargetProgramArgs;
use crate::schema::text;
use crate::select::Session;
use crate::target::{parse_uf2, program_claimed, sector_runs};

/// A target with RESET's operations `reset` only.
fn with_reset(ops: &[Operation]) -> Config {
    let mut target = Target::one_rom_running();
    target.services.retain(|s| s.0 != Service::RESET.0);
    target
        .services
        .extend(ops.iter().map(|op| (Service::RESET.0, op.0)));
    target.services.sort();
    Config { target, ..config() }
}

#[tokio::test]
async fn reset_needs_the_reset_pin_and_for_the_bootloader_the_boot_pin() {
    let r = run("target reset", with_reset(&[Operation::RESET_RESET_PINS])).await;
    assert_eq!(r.failure(), text::target::NO_RESET);
    assert!(r.lines.is_empty());

    let only_reset = || with_reset(&[Operation::RESET_RESET, Operation::RESET_RESET_PINS]);
    let r = super::run("target reset --bootloader", only_reset()).await;
    assert_eq!(r.failure(), text::target::NO_BOOT);
    assert!(r.lines.is_empty());

    let r = super::run("target reset", only_reset()).await;
    r.ok();
    assert_eq!(r.lines, [text::target::RESETTING, text::target::RESET]);

    let r = super::run("target reset --bootloader", config()).await;
    r.ok();
    assert_eq!(
        r.lines,
        [text::target::RESETTING, text::target::RESET_BOOTLOADER]
    );
}

#[tokio::test]
async fn peek_reads_in_parts_at_the_widest_width_allowed() {
    let cfg = Config {
        target: Target::one_rom_running(),
        ..config()
    };
    let r = run("target peek --address 0x20000002 --length 0x1002", cfg).await;
    r.ok();
    let reads: Vec<_> = r
        .record
        .received
        .iter()
        .filter(|r| r.service == Service::SWD_MEMORY.0)
        .map(|r| {
            let f = &r.fields;
            (
                u32::from_le_bytes(f[0..4].try_into().unwrap()),
                u32::from_le_bytes(f[4..8].try_into().unwrap()),
                u16::from_le_bytes(f[8..10].try_into().unwrap()),
            )
        })
        .collect();
    assert_eq!(reads, [(0x2000_0002, 4096, 2), (0x2000_1002, 2, 2)]);
    // The fake's memory reads as the low byte of its address.
    assert!(
        r.lines[0].starts_with("0x20000002  02 03 04 05  06 07"),
        "{}",
        r.lines[0]
    );
    assert_eq!(r.lines.len(), 0x1002usize.div_ceil(16));
}

#[tokio::test]
async fn peek_failures() {
    let mut nothing = Target::nothing();
    nothing.services.retain(|s| s.0 != Service::SWD_MEMORY.0);
    let r = run(
        "target peek --address 0 --length 4",
        Config {
            target: nothing,
            ..config()
        },
    )
    .await;
    assert_eq!(r.failure(), text::target::NOT_READABLE);

    let cfg = Config {
        target: Target::one_rom_running(),
        memory_fault_from: Some(0x3000_0000),
        ..config()
    };
    let r = super::run("target peek --address 0x2FFFFFFC --length 8", cfg).await;
    assert_eq!(r.failure(), text::target::NOT_READABLE_AT);

    let r = super::run(
        "target peek --address 1 --length 4 --width 4",
        Config {
            connections: 0,
            ..config()
        },
    )
    .await;
    assert_eq!(r.failure(), text::target::invalid_width(4));

    let r = super::run(
        "target peek --address 0xFFFFFF00 --length 0x200",
        Config {
            connections: 0,
            ..config()
        },
    )
    .await;
    assert_eq!(r.failure(), text::target::RANGE);
}

/// SWD_MEMORY's WRITEs the fake received: address, width and data.
fn writes(r: &super::Run) -> Vec<(u32, u16, Vec<u8>)> {
    r.record
        .received
        .iter()
        .filter(|r| {
            r.service == Service::SWD_MEMORY.0 && r.operation == Operation::SWD_MEMORY_WRITE.0
        })
        .map(|r| {
            let f = &r.fields;
            (
                u32::from_le_bytes(f[0..4].try_into().unwrap()),
                u16::from_le_bytes(f[4..6].try_into().unwrap()),
                f[8..].to_vec(),
            )
        })
        .collect()
}

#[tokio::test]
async fn poke_writes_the_data_in_parts_at_the_widest_width_allowed() {
    let cfg = || Config {
        target: Target::one_rom_running(),
        ..config()
    };
    for verbose in [false, true] {
        let line = format!(
            "target poke --address 0x20000000 --data deadbeef{}",
            flag(verbose)
        );
        let r = run(&line, cfg()).await;
        r.ok();
        assert_eq!(writes(&r), [(0x2000_0000, 4, vec![0xde, 0xad, 0xbe, 0xef])]);
        let wrote = "Wrote 4 bytes at 0x20000000.";
        assert_eq!(r.lines, only_verbose(verbose, wrote));
        assert_eq!(r.record.flash(0x2000_0000, 4), [0xde, 0xad, 0xbe, 0xef]);
    }

    let r = run("target poke -a 0x20000000 --data 05 --verbose", cfg()).await;
    r.ok();
    assert_eq!(writes(&r), [(0x2000_0000, 1, vec![5])]);
    assert_eq!(r.lines, ["Wrote 1 byte at 0x20000000."]);

    let r = run("target poke -a 0x20000002 --data 0102 --verbose", cfg()).await;
    r.ok();
    assert_eq!(writes(&r), [(0x2000_0002, 2, vec![1, 2])]);
    assert_eq!(r.lines, ["Wrote 2 bytes at 0x20000002."]);

    let r = run("target poke -a 0x20000001 --data 010203", cfg()).await;
    r.ok();
    assert_eq!(writes(&r), [(0x2000_0001, 1, vec![1, 2, 3])]);

    let r = run("target poke -a 0x20000000 --data 01020304 --width 1", cfg()).await;
    r.ok();
    assert_eq!(writes(&r), [(0x2000_0000, 1, vec![1, 2, 3, 4])]);

    let file = std::env::temp_dir().join(format!("poke-{}.bin", std::process::id()));
    let bytes: Vec<u8> = (0..0x1002u32).map(|i| (i * 3) as u8).collect();
    std::fs::write(&file, &bytes).unwrap();
    let r = run(
        &format!(
            "target poke --addr 0x20000002 --file {} --verbose",
            file.display()
        ),
        cfg(),
    )
    .await;
    std::fs::remove_file(&file).unwrap();
    r.ok();
    let w = writes(&r);
    assert_eq!(
        w.iter().map(|w| (w.0, w.1, w.2.len())).collect::<Vec<_>>(),
        [(0x2000_0002, 2, 4096), (0x2000_1002, 2, 2)]
    );
    assert_eq!(r.record.flash(0x2000_0002, 0x1002), bytes);
    assert_eq!(r.lines, ["Wrote 4098 bytes at 0x20000002."]);
}

#[tokio::test]
async fn poke_failures() {
    let mut nothing = Target::nothing();
    nothing.services.retain(|s| s.0 != Service::SWD_MEMORY.0);
    let r = run(
        "target poke --address 0 --data 00",
        Config {
            target: nothing,
            ..config()
        },
    )
    .await;
    assert_eq!(r.failure(), text::target::NOT_WRITABLE);

    let cfg = Config {
        target: Target::one_rom_running(),
        memory_fault_from: Some(0x3000_0000),
        ..config()
    };
    let r = run(
        "target poke --address 0x2FFFFFFC --data 0102030405060708",
        cfg,
    )
    .await;
    assert_eq!(r.failure(), text::target::NOT_WRITABLE_AT);
    assert_eq!(r.record.flash(0x2FFF_FFFC, 4), [1, 2, 3, 4]);

    let none = || Config {
        connections: 0,
        ..config()
    };
    let r = run("target poke --address 1 --data 01020304 --width 4", none()).await;
    assert_eq!(r.failure(), text::target::invalid_width(4));
    let r = run("target poke --address 0xFFFFFFFE --data 01020304", none()).await;
    assert_eq!(r.failure(), text::target::RANGE);
    for (line, message) in [
        (
            "target poke --address 0 --data 012",
            text::target::INVALID_HEX,
        ),
        (
            "target poke --address 0 --data zz",
            text::target::INVALID_HEX,
        ),
        ("target poke --address 0 --data", "a value is required"),
        ("target poke --address 0", "--data <HEX>"),
        (
            "target poke --address 0 --data 01 --file x",
            "cannot be used with",
        ),
    ] {
        let e = super::TestCli::try_parse_from(
            std::iter::once("airfrog").chain(line.split_whitespace()),
        )
        .err()
        .unwrap_or_else(|| panic!("{line} parsed"));
        assert!(e.to_string().contains(message), "{line}: {e}");
    }
    let r = run(
        "target poke --address 0 --file /nonexistent/poke.bin",
        none(),
    )
    .await;
    assert!(
        r.failure().contains("/nonexistent/poke.bin"),
        "{}",
        r.failure()
    );
}

const FAMILY_ID_PRESENT: u32 = 0x2000;
const RP2040_FAMILY: u32 = 0xE48B_FF56;
const ABSOLUTE_FAMILY: u32 = 0xE48B_FF57;
const DATA_FAMILY: u32 = 0xE48B_FF58;
const RP2350_ARM_S_FAMILY: u32 = 0xE48B_FF59;
const RP2350_RISCV_FAMILY: u32 = 0xE48B_FF5A;
const RP2350_ARM_NS_FAMILY: u32 = 0xE48B_FF5B;

/// A UF2 file with `data` at each address, 256 bytes a block.
fn uf2(blocks: &[(u32, &[u8])], flags: u32) -> Vec<u8> {
    let mut out = Vec::new();
    for (i, (addr, data)) in blocks.iter().enumerate() {
        let mut b = vec![0u8; 512];
        let words = [
            0x0A32_4655,
            0x9E5D_5157,
            flags,
            *addr,
            data.len() as u32,
            i as u32,
            blocks.len() as u32,
            0xE48B_FF59,
        ];
        for (j, w) in words.iter().enumerate() {
            b[j * 4..j * 4 + 4].copy_from_slice(&w.to_le_bytes());
        }
        b[32..32 + data.len()].copy_from_slice(data);
        b[508..].copy_from_slice(&0x0AB1_6F30u32.to_le_bytes());
        out.extend(b);
    }
    out
}

/// A UF2 file whose blocks have `family`.
fn uf2_family(blocks: &[(u32, &[u8])], family: u32) -> Vec<u8> {
    let mut file = uf2(blocks, FAMILY_ID_PRESENT);
    for block in file.chunks_mut(512) {
        block[28..32].copy_from_slice(&family.to_le_bytes());
    }
    file
}

#[test]
fn a_uf2_file_becomes_runs_of_whole_sectors() {
    let file = uf2(
        &[
            (0x1000_0000, &[1; 256]),
            (0x1000_0100, &[2; 256]),
            (0x1000_2000, &[3; 16]),
        ],
        0,
    );
    let runs = sector_runs(&parse_uf2(&file, None).unwrap().bytes, 4096);
    assert_eq!(runs.len(), 2);
    assert_eq!(runs[0].0, 0x1000_0000);
    assert_eq!(&runs[0].1[..256], &[1; 256]);
    assert_eq!(&runs[0].1[256..512], &[2; 256]);
    assert!(runs[0].1[512..].iter().all(|&b| b == 0xFF));
    assert_eq!(runs[1].0, 0x1000_2000);
    // Blocks not for main flash are left out.
    assert!(parse_uf2(&uf2(&[(0x1000_0000, &[1; 256])], 1), None).is_none());
    // So is a block of the absolute family, as picotool adds for the
    // RP2350's erratum E10. uf2() sets RP2350's family in every block.
    let mut e10 = uf2(
        &[(0x10FF_FF00, &[0xEF; 256]), (0x1000_0000, &[1; 256])],
        0x2000,
    );
    e10[28..32].copy_from_slice(&0xE48B_FF57u32.to_le_bytes());
    let uf2 = parse_uf2(&e10, None).unwrap();
    assert_eq!(uf2.bytes.keys().next(), Some(&0x1000_0000));
    assert_eq!(uf2.bytes.len(), 256);
    // The absolute block's family isn't one the file is for.
    assert_eq!(uf2.families, BTreeSet::from([RP2350_ARM_S_FAMILY]));
    assert!(parse_uf2(&[0; 100], None).is_none());
}

#[tokio::test]
async fn program_writes_the_uf2_verifies_and_reboots() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("blink.uf2");
    let data: Vec<u8> = (0..=255).collect();
    std::fs::write(&path, uf2(&[(0x1000_1000, &data)], 0)).unwrap();
    let cfg = Config {
        target: Target::rp2350_boot_rom(),
        ..config()
    };
    let r = run(
        &format!("target program --firmware {} --verify", path.display()),
        cfg,
    )
    .await;
    r.ok();
    assert_eq!(
        r.lines,
        [
            text::target::PROGRAMMING,
            text::target::VERIFIED,
            text::target::PROGRAMMED
        ]
    );
    assert_eq!(r.record.flash(0x1000_1000, 256), data);
    // REBOOT2 into the new firmware.
    assert_eq!(r.record.target, Some(Target::one_rom_running()));
}

/// The failure of `target program` of `file` to `target`, or the flash at
/// 0x1000_0000 if it succeeded.
async fn program_family(file: Vec<u8>, target: Target) -> Result<Vec<u8>, String> {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("blink.uf2");
    std::fs::write(&path, file).unwrap();
    let r = run(
        &format!("target program --firmware {} --no-reboot", path.display()),
        Config { target, ..config() },
    )
    .await;
    match r.result {
        Ok(()) => Ok(r.record.flash(0x1000_0000, 256)),
        Err(_) => {
            assert_eq!(
                r.record.flash(0x1000_0000, 256),
                [0xFF; 256],
                "nothing is written"
            );
            Err(r.failure())
        }
    }
}

#[tokio::test]
async fn program_checks_the_uf2_family_against_the_target() {
    let data: &[(u32, &[u8])] = &[(0x1000_0000, &[7; 256])];
    // An RP2040 UF2 isn't written to an RP2350, and the reverse.
    for family in [RP2040_FAMILY] {
        assert_eq!(
            program_family(uf2_family(data, family), Target::rp2350_boot_rom()).await,
            Err(text::target::uf2_wrong_chip("RP2040", "RP2350"))
        );
    }
    for family in [
        RP2350_ARM_S_FAMILY,
        RP2350_RISCV_FAMILY,
        RP2350_ARM_NS_FAMILY,
    ] {
        assert_eq!(
            program_family(uf2_family(data, family), Target::rp2040_boot_rom()).await,
            Err(text::target::uf2_wrong_chip("RP2350", "RP2040"))
        );
        assert_eq!(
            program_family(uf2_family(data, family), Target::rp2350_boot_rom()).await,
            Ok(vec![7; 256])
        );
    }
    assert_eq!(
        program_family(uf2_family(data, RP2040_FAMILY), Target::rp2040_boot_rom()).await,
        Ok(vec![7; 256])
    );
    // No family ID, or the data family, is for either chip.
    for target in [Target::rp2040_boot_rom(), Target::rp2350_boot_rom()] {
        assert_eq!(
            program_family(uf2(data, 0), target.clone()).await,
            Ok(vec![7; 256])
        );
        assert_eq!(
            program_family(uf2_family(data, DATA_FAMILY), target).await,
            Ok(vec![7; 256])
        );
    }
    // Data outside the target's flash isn't written.
    for (address, target) in [
        (0x2000_0000, Target::rp2350_boot_rom()),
        (0x1100_0000, Target::rp2040_boot_rom()),
    ] {
        let file = uf2(&[(0x1000_0000, &[7; 256]), (address, &[7; 256])], 0);
        let (chip, outside) = if address == 0x2000_0000 {
            ("RP2350", "0x20000000")
        } else {
            ("RP2040", "0x11000000")
        };
        assert_eq!(
            program_family(file, target).await,
            Err(text::target::uf2_outside_flash(outside, chip))
        );
    }
    assert_eq!(
        program_family(
            uf2(&[(0x1000_0000, &[7; 256]), (0x11FF_FF00, &[7; 256])], 0),
            Target::rp2350_boot_rom()
        )
        .await,
        Ok(vec![7; 256])
    );
    // A block of the absolute family isn't written and isn't checked.
    let mut file = uf2_family(
        &[(0x10FF_FF00, &[0xEF; 256]), (0x1000_0000, &[7; 256])],
        ABSOLUTE_FAMILY,
    );
    file[512 + 8..512 + 12].copy_from_slice(&0u32.to_le_bytes());
    assert_eq!(
        program_family(file, Target::rp2040_boot_rom()).await,
        Ok(vec![7; 256])
    );
}

#[tokio::test]
async fn program_from_running_firmware_reboots_into_the_bootloader_first() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("blink.uf2");
    std::fs::write(&path, uf2(&[(0x1000_0000, &[7; 256])], 0)).unwrap();
    let cfg = Config {
        target: Target::one_rom_running(),
        ..config()
    };
    let r = run(
        &format!("target program --firmware {} --no-reboot", path.display()),
        cfg,
    )
    .await;
    r.ok();
    assert_eq!(r.record.flash(0x1000_0000, 256), [7; 256]);
    assert_eq!(r.record.target, Some(Target::rp2350_boot_rom()));
}

#[tokio::test]
async fn program_fails_without_a_picoboot_service() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("blink.uf2");
    std::fs::write(&path, uf2(&[(0x1000_0000, &[7; 256])], 0)).unwrap();
    let r = run(
        &format!("target program --firmware {}", path.display()),
        Config {
            target: Target::nothing(),
            ..config()
        },
    )
    .await;
    assert_eq!(r.failure(), text::target::NOT_PROGRAMMABLE);
    assert!(r.record.received.is_empty(), "{:?}", r.record.kinds());
}

/// Over serial a CLAIM fails, so NOT_PROGRAMMABLE also shows that none was
/// tried.
#[tokio::test]
async fn program_over_serial_fails_without_a_picoboot_service() {
    let mut device = SerialDevice::new(Device::default());
    device.target = Target::nothing();
    let s = Session {
        host: "port".to_string(),
        airfrog: serial_airfrog(device).await,
    };
    let args = TargetProgramArgs {
        firmware: "blink.uf2".into(),
        verify: false,
        no_reboot: false,
        bootloader: false,
    };
    let uf2 = parse_uf2(&uf2(&[(0x1000_0000, &[7; 256])], 0), None).unwrap();
    let mut console = TestConsole::default();
    let mut ctx = Context {
        cli: "airfrog",
        airfrog: None,
        airfrog_password: None,
        serial_adapter: None,
        verbose: false,
        console: &mut console,
        manifests: no_manifests(),
    };
    let e = program_claimed(&mut ctx, &s, &args, &uf2)
        .await
        .unwrap_err();
    assert_eq!(e.to_string(), text::target::NOT_PROGRAMMABLE);
}

#[tokio::test]
async fn settings_inspect_displays_the_automatic_values_found() {
    let r = run("target-settings inspect", config()).await;
    r.ok();
    use text::target_settings as t;
    assert_eq!(r.lines[0], t::TITLE);
    let values: Vec<&str> = r.lines[1..]
        .iter()
        .map(|l| l.split_once(':').unwrap().1.trim())
        .collect();
    assert_eq!(
        values,
        [
            t::automatic_with("One ROM fire-24-f").as_str(),
            t::automatic_with(&t::ms(2000)).as_str(),
            t::ms(1000).as_str(),
            t::DISABLED,
        ]
    );
}

#[tokio::test]
async fn settings_update_sets_a_board_by_name_and_the_others() {
    for verbose in [false, true] {
        let mut recovery_on = config();
        recovery_on.device.settings_flags = airfrog_fake::awp::SettingsFlag::RECOVERY.0;
        let line = format!(
            "target-settings update --board-type FIRE-24-F --boot-window automatic --check-interval 0 --airfrog-recovery false{}",
            flag(verbose)
        );
        let r = run(&line, recovery_on).await;
        r.ok();
        let saved = text::target_settings::SAVED;
        assert_eq!(r.lines, only_verbose(verbose, saved));
        let d = &r.record.device;
        assert_eq!(d.board, 0x104);
        assert_eq!(d.boot_window_ms, airfrog_fake::awp::BOOT_WINDOW_AUTO);
        assert_eq!(d.change_check_ms, 0);
        assert_eq!(
            d.settings_flags & airfrog_fake::awp::SettingsFlag::RECOVERY.0,
            0
        );
    }

    let r = super::run("target-settings update --board-type pico", config()).await;
    r.ok();
    assert_eq!(r.record.device.board, 1);
    let r = super::run("target-settings update --board-type automatic", config()).await;
    r.ok();
    assert_eq!(r.record.device.board, 0);
    let r = super::run("target-settings update --board-type nonesuch", config()).await;
    assert_eq!(
        r.failure(),
        text::target_settings::board_not_found("airfrog", "nonesuch")
    );
}

/// Two targets with a board of the same name select neither.
#[test]
fn a_board_name_two_targets_have_is_ambiguous() {
    use airfrog_client::Board;
    let board = |id, target: &str, name: &str| Board {
        id,
        target: target.into(),
        name: name.into(),
    };
    let boards = [
        board(1, "One ROM", "fire-24-e"),
        board(2, "One ROM Lab", "fire-24-e"),
    ];
    let e = crate::target::board_id(&boards, "fire-24-e", "airfrog").unwrap_err();
    assert_eq!(
        e.to_string(),
        text::target_settings::ambiguous_board(
            "fire-24-e",
            "One ROM fire-24-e, One ROM Lab fire-24-e"
        )
    );
    assert_eq!(
        crate::target::board_id(&boards, "one rom lab fire-24-e", "airfrog").unwrap(),
        2
    );
}

#[tokio::test]
async fn board_list_groups_boards_by_target() {
    let device = Device::default();
    let r = run("target-board list", Config { device, ..config() }).await;
    r.ok();
    assert_eq!(
        r.lines,
        ["One ROM", "  fire-24-c, fire-24-f", "Pico", "Blue Pill"]
    );
}

/// A target whose bootloader's PICOBOOT service isn't listed, and which RESET
/// can't reset into its bootloader, is rebooted into it with REBOOT2 on the
/// PICOBOOT service it lists.
#[tokio::test]
async fn program_reboots_with_reboot2_where_reset_cant() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("blink.uf2");
    std::fs::write(&path, uf2(&[(0x1000_0000, &[7; 256])], 0)).unwrap();
    let mut target = Target::one_rom_running();
    target.services.retain(|s| s.0 != Service::RESET.0);
    target
        .services
        .push((Service::RESET.0, Operation::RESET_RESET_PINS.0));
    target.services.sort();
    let r = run(
        &format!("target program --firmware {} --no-reboot", path.display()),
        Config { target, ..config() },
    )
    .await;
    r.ok();
    assert_eq!(r.record.flash(0x1000_0000, 256), [7; 256]);
    let reboot2 = r
        .record
        .received
        .iter()
        .any(|x| x.picoboot.map(|p| p.0) == Some(0x0A));
    assert!(reboot2, "REBOOT2 wasn't sent");
}

/// A UF2 file with the Pico's and the Pico 2's blocks, as
/// `ci/build-pico.sh` joins them.
#[test]
fn a_joined_uf2_writes_only_the_chips_own_blocks() {
    use picoboot::Target;
    let mut file = uf2_family(&[(0x1000_0000, &[1; 256])], 0xE48B_FF56);
    file.extend(uf2_family(&[(0x1000_0000, &[2; 256])], 0xE48B_FF59));
    for (chip, byte) in [(Target::Rp2040, 1), (Target::Rp2350, 2)] {
        let runs = crate::pico::flash_runs(&file, &chip, "f").unwrap();
        assert_eq!(runs.len(), 1);
        assert_eq!(runs[0].1[..256], [byte; 256]);
    }
    let other = uf2_family(&[(0x1000_0000, &[1; 256])], 0xE48B_FF56);
    let e = crate::pico::flash_runs(&other, &Target::Rp2350, "f").unwrap_err();
    assert_eq!(e.to_string(), text::target::invalid_uf2("f"));
    let ram = uf2_family(&[(0x2000_0000, &[1; 256])], 0xE48B_FF59);
    assert!(crate::pico::flash_runs(&ram, &Target::Rp2350, "f").is_err());
}

fn inspected(target: Target, pin_map_board: u32) -> Config {
    Config {
        target,
        device: airfrog_fake::Device {
            pin_map_board,
            ..Default::default()
        },
        ..config()
    }
}

#[tokio::test]
async fn inspect_displays_what_airfrog_found() {
    let boards = airfrog_fake::Device::default().boards;
    let (id, target, name) = boards[0].clone();
    let r = run("target inspect", inspected(Target::one_rom_running(), id)).await;
    r.ok();
    let board = if name.is_empty() {
        target
    } else {
        format!("{target} {name}")
    };
    assert_eq!(
        r.lines,
        [
            "Target".to_string(),
            "  MCU:      RP2350".to_string(),
            "  Firmware: One ROM: Running".to_string(),
            format!("  Board:    {board}"),
        ]
    );
    // No firmware, and no board known.
    let no_firmware = Target {
        firmware: airfrog_fake::awp::Firmware::NONE.0,
        ..Target::rp2350_boot_rom()
    };
    let r = run("target inspect", inspected(no_firmware, 0)).await;
    r.ok();
    assert_eq!(
        r.lines,
        ["Target", "  MCU:      RP2350", "  Firmware: Not found"]
    );
    let r = run("target inspect", inspected(Target::nothing(), 0)).await;
    assert_eq!(
        r.failure(),
        "No response from target. Check J1 wiring and target power."
    );
}

#[tokio::test]
async fn settings_update_turns_recovery_on_only_over_serial_first_setup_or_the_button_ap() {
    use airfrog_fake::awp::{Interface, SettingsFlag};
    let line = "target-settings update --airfrog-recovery";
    for interface in [Interface::STATION, Interface::AP] {
        let cfg = airfrog_fake::Config {
            interface,
            ..config()
        };
        let r = run(line, cfg).await;
        assert_eq!(r.failure(), text::target_settings::RECOVERY_NOT_PERMITTED);
        assert_eq!(r.record.device.settings_flags & SettingsFlag::RECOVERY.0, 0);
    }
    for interface in [Interface::AP_FIRST_SETUP, Interface::AP_BUTTON] {
        let cfg = airfrog_fake::Config {
            interface,
            ..config()
        };
        let r = run(line, cfg).await;
        r.ok();
        assert_ne!(r.record.device.settings_flags & SettingsFlag::RECOVERY.0, 0);
    }
}

/// Claims the target every 2 ms, from when the command's connection holds it
/// until this one does.  Returns the number of its CLAIMs that failed with
/// BUSY.
fn claim_as_soon_as_possible(fake: &Fake) -> usize {
    let deadline = Instant::now() + Duration::from_secs(30);
    while fake.claim_holder() != Some(0) {
        assert!(Instant::now() < deadline, "the command never claimed");
        std::thread::sleep(Duration::from_millis(1));
    }
    let runtime = tokio::runtime::Builder::new_current_thread()
        .build()
        .unwrap();
    runtime.block_on(async {
        let airfrog = Airfrog::connect(fake.host(), None).await.unwrap();
        let mut busy = 0;
        loop {
            match airfrog.claim(Duration::from_secs(5)).await {
                Ok(()) => break,
                Err(AirfrogError::Busy(_)) => busy += 1,
                Err(e) => panic!("claim failed: {e}"),
            }
            assert!(Instant::now() < deadline, "the claim was never released");
            std::thread::sleep(Duration::from_millis(2));
        }
        airfrog.release();
        busy
    })
}

/// The target takes longer to come back than a claim lasts.
#[tokio::test]
async fn program_holds_the_claim_until_it_ends() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("blink.uf2");
    std::fs::write(&path, uf2(&[(0x1000_0000, &[7; 256])], 0)).unwrap();
    let manifests = no_manifests();
    let mut cfg = Config {
        target: Target::one_rom_running(),
        connections: 2,
        claim_lasts: Duration::from_secs(3),
        boot_delay: Duration::from_secs(4),
        ..config()
    };
    built_for(&mut cfg, &manifests);
    let fake = Arc::new(Fake::start(cfg));
    let other = fake.clone();
    let other = std::thread::spawn(move || claim_as_soon_as_possible(&other));

    let line = format!("target program --firmware {} --verify", path.display());
    let result = run_on(&fake, &line, &mut TestConsole::default(), manifests).await;
    result.unwrap();

    let busy = other.join().unwrap();
    assert!(busy > 100, "BUSY {busy} times");
    let record = Arc::into_inner(fake).unwrap().finish();
    // The command once, then the other client once.
    assert_eq!(record.claims, [0, 1]);
    assert_eq!(record.flash(0x1000_0000, 256), [7; 256]);
}

#[tokio::test]
async fn program_fails_at_once_when_the_target_is_in_use() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("blink.uf2");
    std::fs::write(&path, uf2(&[(0x1000_0000, &[7; 256])], 0)).unwrap();
    let cfg = Config {
        target: Target::one_rom_running(),
        busy_claims: 1,
        ..config()
    };
    let r = run(
        &format!("target program --firmware {}", path.display()),
        cfg,
    )
    .await;
    let busy = AirfrogError::Busy(String::new()).to_string();
    assert!(r.failure().ends_with(&busy), "{}", r.failure());
    assert!(r.lines.is_empty(), "{:?}", r.lines);
    assert_eq!(r.record.kinds(), [MessageType::CLAIM.0]);
}

/// The claim was released by a RELEASE, the last request, rather than by the
/// connection closing.
fn assert_released(record: &Record) {
    let kinds = record.kinds();
    assert_eq!(kinds.last(), Some(&MessageType::RELEASE.0), "{kinds:?}");
    let releases = kinds.iter().filter(|&&k| k == MessageType::RELEASE.0);
    assert_eq!(releases.count(), 1, "{kinds:?}");
}

#[tokio::test]
async fn program_releases_the_claim_after_success_and_each_failure() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("blink.uf2");
    std::fs::write(&path, uf2(&[(0x1000_0000, &[7; 256])], 0)).unwrap();
    let line = format!("target program --firmware {} --verify", path.display());
    let running = || Config {
        target: Target::one_rom_running(),
        ..config()
    };

    let r = run(&line, running()).await;
    r.ok();
    assert_released(&r.record);

    // Each of the PICOBOOT commands a successful run sends fails in turn.
    let commands: Vec<u8> = r
        .record
        .received
        .iter()
        .filter_map(|x| x.picoboot.map(|p| p.0))
        .collect();
    let mut failed = BTreeSet::new();
    for (index, id) in commands.iter().enumerate() {
        if !failed.insert(*id) {
            continue;
        }
        let cfg = Config {
            faults: vec![(index, Fault::Error(ErrorCode::TRANSFER_FAILED.0))],
            ..running()
        };
        let r = super::run(&line, cfg).await;
        assert!(r.result.is_err(), "command {id:#04x}'s failure was ignored");
        assert_released(&r.record);
    }
    // FLASH_ERASE, WRITE, READ and REBOOT2.
    assert!(
        [0x03, 0x05, 0x84, 0x0A]
            .iter()
            .all(|id| failed.contains(id)),
        "{failed:02x?}"
    );

    // Getting into the bootloader fails.
    let mut target = Target::one_rom_running();
    target.services.retain(|s| s.0 != Service::RESET.0);
    let cfg = Config {
        target,
        faults: vec![(0, Fault::Error(ErrorCode::TRANSFER_FAILED.0))],
        ..config()
    };
    let r = super::run(&line, cfg).await;
    assert!(r.result.is_err());
    assert_released(&r.record);

    // A UF2 file for another chip.
    std::fs::write(
        &path,
        uf2_family(&[(0x1000_0000, &[7; 256])], RP2040_FAMILY),
    )
    .unwrap();
    let r = super::run(&line, running()).await;
    assert_eq!(
        r.failure(),
        text::target::uf2_wrong_chip("RP2040", "RP2350")
    );
    assert_released(&r.record);
}
