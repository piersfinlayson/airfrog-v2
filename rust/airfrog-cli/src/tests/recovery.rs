// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! The recovery commands against a fake One ROM.

use std::path::Path;

use clap::Parser;
use sha2::Digest;

use super::airfrog::{image, mini_release};
use super::{TestConsole, Web, no_manifests};
use crate::recovery::{
    BACKUP_FILE, OneRom, RecoveryCommand, backup_len, failure, fill_settings, request, result,
    settings,
};
use crate::schema::recovery as layout;
use crate::schema::text;
use crate::{Context, Error};

/// The length of the fake One ROM's flash.
const FLASH_LEN: usize = 0x20_0000;

/// A One ROM whose flash the recovery firmware changes as Airfrog's
/// `outcome` would when One ROM returns to its bootloader.
struct FakeOneRom {
    board: String,
    flash: Vec<u8>,
    /// The result the recovery firmware writes.  `None` leaves the header
    /// unchanged, as when the request didn't run.
    outcome: Option<u8>,
    /// Whether the second write, the restore, fails.
    restore_fails: bool,
    log: Vec<String>,
    ram: Option<(u32, Vec<u8>)>,
}

impl FakeOneRom {
    fn new(board: &str, outcome: Option<u8>) -> Self {
        Self {
            board: board.to_string(),
            flash: (0..FLASH_LEN).map(|i| (i * 13 + (i >> 12)) as u8).collect(),
            outcome,
            restore_fails: false,
            log: Vec::new(),
            ram: None,
        }
    }

    fn flash(&self, address: u32, len: usize) -> Vec<u8> {
        let at = (address - layout::FIRMWARE_ADDR) as usize;
        self.flash[at..at + len].to_vec()
    }
}

impl OneRom for FakeOneRom {
    fn board(&self) -> String {
        self.board.clone()
    }

    fn description(&self) -> String {
        format!("One ROM {}", self.board)
    }

    fn serial(&self) -> String {
        "E6614103E7452D2F".to_string()
    }

    /// As onerom's: the sectors from the start of flash to the end of the
    /// last block are erased, then the blocks written.
    async fn write_flash(&mut self, blocks: &[(u32, Vec<u8>)]) -> Result<(), Error> {
        if self.restore_fails && self.log.iter().any(|l| l == "write") {
            self.log.push("write failed".into());
            return Err(Error::Message("restore failed".to_string()));
        }
        let end = blocks
            .iter()
            .map(|(address, data)| (address - layout::FIRMWARE_ADDR) as usize + data.len())
            .max()
            .unwrap_or(0);
        self.flash[..end.next_multiple_of(4096)].fill(0xFF);
        for (address, data) in blocks {
            let at = (address - layout::FIRMWARE_ADDR) as usize;
            self.flash[at..at + data.len()].copy_from_slice(data);
        }
        self.log.push("write".into());
        Ok(())
    }

    async fn wait_for_bootloader(&mut self) -> Result<(), Error> {
        if let Some(r) = self.outcome {
            let at = (layout::REQUEST_ADDR - layout::FIRMWARE_ADDR) as usize;
            self.flash[at..at + 4].fill(0);
            self.flash[at + layout::REQUEST_RESULT_OFFSET] = r;
        }
        self.log.push("wait".into());
        Ok(())
    }

    async fn read_flash(&mut self, address: u32, len: u32) -> Result<Vec<u8>, Error> {
        Ok(self.flash(address, len as usize))
    }

    async fn run_in_ram(&mut self, address: u32, image: &[u8]) -> Result<(), Error> {
        self.ram = Some((address, image.to_vec()));
        Ok(())
    }
}

#[derive(Parser)]
struct RecoveryCli {
    #[command(subcommand)]
    command: RecoveryCommand,
}

/// A recovery firmware image with the settings block's magic.
fn firmware() -> Vec<u8> {
    let mut f = vec![0u8; 0x1000];
    let at = layout::SETTINGS_OFFSET;
    f[at..at + 4].copy_from_slice(&layout::SETTINGS_MAGIC.to_le_bytes());
    f
}

async fn run(
    line: &str,
    onerom: &mut FakeOneRom,
    confirm: bool,
    manifests: crate::ManifestSource,
) -> (Result<(), Error>, Vec<String>) {
    let cli =
        RecoveryCli::try_parse_from(std::iter::once("recovery").chain(line.split_whitespace()))
            .unwrap_or_else(|e| panic!("{line}: {e}"));
    let mut console = TestConsole {
        confirms: [confirm].into(),
        ..TestConsole::default()
    };
    let result = {
        let mut ctx = Context {
            cli: "onerom airfrog",
            airfrog: None,
            airfrog_password: None,
            serial_adapter: None,
            verbose: false,
            console: &mut console,
            manifests,
        };
        crate::recovery::run(&cli.command, &mut ctx, onerom).await
    };
    (result, console.lines)
}

/// Reinstall's --version is as `airfrog program`'s, with or without v.
#[test]
fn reinstall_takes_a_version_with_or_without_v() {
    let line = [
        "recovery",
        "reinstall",
        "--version",
        "v0.3.0",
        "--model",
        "mini",
        "--onerom-backup",
        "b",
    ];
    let cli = RecoveryCli::try_parse_from(line).unwrap();
    let RecoveryCommand::Reinstall(args) = cli.command else {
        panic!("not reinstall");
    };
    assert_eq!(args.version.as_deref(), Some("0.3.0"));
}

#[test]
fn the_settings_block_has_the_board_gpios() {
    let block = settings("fire-24-f", true).unwrap();
    assert_eq!(&block[..4], &layout::SETTINGS_MAGIC.to_le_bytes());
    assert_eq!(
        block[layout::SETTINGS_VERSION_OFFSET],
        layout::SETTINGS_VERSION
    );
    let gpios = &block[layout::SETTINGS_SEL_A_OFFSET..=layout::SETTINGS_RTS_OFFSET];
    // fire-24-f: SEL_A and SEL_B are GPIOs 26 and 27, the status LED 29 and
    // legs 1 to 4 GPIOs 16 to 19 (One ROM's rust/config/json/fire-24-f.json).
    assert_eq!(gpios, [26, 27, 29, 16, 17, 18, 19]);
    assert!(
        block[layout::SETTINGS_RTS_OFFSET + 1..]
            .iter()
            .all(|&b| b == 0)
    );
    // fire-24-a's SEL_A and SEL_B aren't an I2C pair.
    assert!(settings("fire-24-a", true).is_err());
    assert!(settings("not-a-board", true).is_err());
}

/// The serial firmware uses legs 1 to 4 on every Fire board, and the
/// first GPIO of a leg wired to two.
#[test]
fn the_serial_firmware_uses_legs_1_to_4_on_every_fire_board() {
    for (board, legs) in [
        ("fire-24-c", [16, 17, 18, 20]),
        ("fire-24-e", [16, 17, 18, 19]),
        ("fire-28-c", [18, 19, 20, 21]),
        ("fire-32-a", [13, 16, 25, 26]),
        ("fire-32-b", [13, 12, 19, 26]),
        ("fire-40-b", [36, 28, 29, 30]),
    ] {
        let block = settings(board, false).unwrap();
        assert_eq!(
            block[layout::SETTINGS_TX_OFFSET..=layout::SETTINGS_RTS_OFFSET],
            legs,
            "{board}"
        );
    }
    for board in onerom_config::hw::Model::Fire.boards() {
        assert!(settings(board.name(), false).is_ok(), "{}", board.name());
    }
    assert!(settings("ice-24-d", false).is_err());
}

#[test]
fn settings_go_in_firmware_with_the_magic_only() {
    let block = settings("fire-24-f", true).unwrap();
    let filled = fill_settings(&firmware(), &block, layout::FIRMWARE_MAX, "f").unwrap();
    assert_eq!(
        &filled[layout::SETTINGS_OFFSET..][..layout::SETTINGS_LEN],
        &block
    );
    assert!(fill_settings(&[0; 0x1000], &block, layout::FIRMWARE_MAX, "f").is_err());
    assert!(
        fill_settings(
            &vec![0; layout::FIRMWARE_MAX + 1],
            &block,
            layout::FIRMWARE_MAX,
            "f"
        )
        .is_err()
    );
}

#[test]
fn the_request_header_follows_the_recovery_protocol() {
    let image = vec![5u8; 1000];
    let sector = request(Some(&image));
    assert_eq!(sector.len(), layout::REQUEST_SECTOR);
    assert_eq!(&sector[..4], b"AFRQ");
    assert_eq!(sector[4], 1);
    assert_eq!(sector[5], layout::ACTION_REINSTALL);
    // The result is erased, so the recovery firmware's page program can set it.
    assert_eq!(&sector[6..8], [0xFF, 0]);
    assert_eq!(&sector[8..12], 1000u32.to_le_bytes());
    assert_eq!(&sector[12..44], sha2::Sha256::digest(&image).as_slice());
    assert_eq!(&sector[44..48], 0x1001_0040u32.to_le_bytes());
    assert_eq!(&sector[48..64], [0; 16]);
    assert!(sector[64..].iter().all(|&b| b == 0xFF));

    let erase = request(None);
    assert_eq!(erase[5], layout::ACTION_ERASE);
    assert_eq!(&erase[8..44], [0; 36]);
    assert_eq!(result(&erase[..64]), None);
}

/// A recovery firmware and an Airfrog image in a temporary directory, and
/// the backup directory's path there.
struct Files {
    dir: tempfile::TempDir,
}

impl Files {
    fn new() -> Self {
        let dir = tempfile::tempdir().unwrap();
        std::fs::write(dir.path().join("recovery.bin"), firmware()).unwrap();
        std::fs::write(dir.path().join("airfrog.bin"), image(1, "0.4.0")).unwrap();
        Self { dir }
    }

    fn path(&self, name: &str) -> String {
        self.dir.path().join(name).display().to_string()
    }

    fn reinstall(&self) -> String {
        format!(
            "reinstall --firmware {} --recovery-firmware {} --onerom-backup {}",
            self.path("airfrog.bin"),
            self.path("recovery.bin"),
            self.path("c64")
        )
    }

    fn erase(&self) -> String {
        format!(
            "erase-settings --recovery-firmware {} --onerom-backup {}",
            self.path("recovery.bin"),
            self.path("c64")
        )
    }
}

#[tokio::test]
async fn reinstall_writes_the_layout_and_restores_one_rom() {
    let files = Files::new();
    let airfrog = image(1, "0.4.0");
    let mut onerom = FakeOneRom::new("fire-24-f", Some(layout::RESULT_DONE));
    let before = onerom.flash.clone();
    let (result, lines) = run(&files.reinstall(), &mut onerom, true, no_manifests()).await;
    result.unwrap();
    use text::recovery as t;
    let dir = files.path("c64");
    assert_eq!(
        lines,
        [
            text::program::UNSIGNED.to_string(),
            t::REPLACE.to_string(),
            "  One ROM fire-24-f".to_string(),
            t::CONFIRM.to_string(),
            t::backing_up(&dir),
            t::READY_REINSTALL.to_string(),
            t::REINSTALLED.to_string(),
            t::restoring(&dir),
        ]
    );
    assert_eq!(onerom.log, ["write", "wait", "write"]);
    // The backup is the flash the request overwrote, in whole 64KB blocks,
    // and the restore writes it back byte for byte.
    let backup = std::fs::read(Path::new(&dir).join(BACKUP_FILE)).unwrap();
    let len = (layout::IMAGE_ADDR - layout::FIRMWARE_ADDR) as usize + airfrog.len();
    assert_eq!(backup.len(), len.next_multiple_of(0x10000));
    assert_eq!(backup, before[..backup.len()]);
    assert_eq!(onerom.flash, before);
}

#[test]
fn the_backup_covers_the_largest_image_in_whole_blocks() {
    let blocks = [(layout::IMAGE_ADDR, vec![0; layout::IMAGE_MAX])];
    assert_eq!(backup_len(&blocks), 0x1A_0000);
    let blocks = [(layout::REQUEST_ADDR, request(None))];
    assert_eq!(backup_len(&blocks), 0x2_0000);
}

#[test]
fn each_error_code_has_its_reason() {
    use text::recovery as t;
    for (code, reason) in [
        (layout::RESULT_WRONG_MODEL, "Airfrog model mismatch"),
        (layout::RESULT_SHA256_MISMATCH, "image SHA-256 mismatch"),
        (layout::RESULT_INVALID_FIRMWARE, "invalid Airfrog firmware"),
        (layout::RESULT_TOO_LARGE, "image too large"),
        (
            layout::RESULT_ONEROM_UNREADABLE,
            "One ROM flash not readable",
        ),
        (layout::RESULT_WRITE_FAILED, "Airfrog flash write failed"),
        (layout::RESULT_ERASE_FAILED, "Airfrog flash erase failed"),
        (layout::RESULT_HEADER_INVALID, "request header not valid"),
        (
            layout::ONEROM_NOT_ACKNOWLEDGED,
            "no response from Airfrog. Its recovery setting may be off, or an earlier erase may have run and turned it off",
        ),
        (layout::ONEROM_NOT_READ, "Airfrog didn't read the request"),
        (
            layout::ONEROM_STOPPED,
            "Airfrog stopped before writing a result",
        ),
        (10, "unknown error code 10"),
    ] {
        assert_eq!(failure(Some(code)).as_deref(), Some(reason));
    }
    assert_eq!(failure(Some(layout::RESULT_DONE)), None);
    assert_eq!(failure(None).as_deref(), Some("no response from Airfrog"));
    assert_eq!(
        t::reinstall_failed("unknown error code 10"),
        "Reinstall failed: unknown error code 10"
    );
    assert_eq!(
        t::erase_failed("Airfrog flash erase failed"),
        "Erase failed: Airfrog flash erase failed"
    );
}

#[tokio::test]
async fn a_failed_request_restores_one_rom_and_fails() {
    let files = Files::new();
    for (outcome, reinstall, line) in [
        (
            Some(layout::RESULT_WRONG_MODEL),
            true,
            "Reinstall failed: Airfrog model mismatch",
        ),
        (
            Some(layout::RESULT_SHA256_MISMATCH),
            true,
            "Reinstall failed: image SHA-256 mismatch",
        ),
        (Some(10), true, "Reinstall failed: unknown error code 10"),
        (
            Some(layout::ONEROM_NOT_READ),
            true,
            "Reinstall failed: Airfrog didn't read the request",
        ),
        (
            Some(layout::RESULT_ERASE_FAILED),
            false,
            "Erase failed: Airfrog flash erase failed",
        ),
    ] {
        let mut onerom = FakeOneRom::new("fire-24-f", outcome);
        let before = onerom.flash.clone();
        std::fs::remove_dir_all(files.path("c64")).ok();
        let cmd = if reinstall {
            files.reinstall()
        } else {
            files.erase()
        };
        let (result, lines) = run(&cmd, &mut onerom, true, no_manifests()).await;
        assert!(matches!(result, Err(Error::Reported)));
        assert!(lines.iter().any(|l| l == line), "{lines:#?}");
        assert_eq!(onerom.log.last().unwrap(), "write");
        assert_eq!(onerom.flash, before);
    }
    for (cmd, line) in [
        (
            files.reinstall(),
            "Reinstall failed: no response from Airfrog",
        ),
        (files.erase(), "Erase failed: no response from Airfrog"),
    ] {
        let mut onerom = FakeOneRom::new("fire-24-f", None);
        std::fs::remove_dir_all(files.path("c64")).ok();
        let (_, lines) = run(&cmd, &mut onerom, true, no_manifests()).await;
        assert!(lines.iter().any(|l| l == line), "{lines:#?}");
    }
}

#[tokio::test]
async fn a_declined_prompt_changes_nothing() {
    let files = Files::new();
    let mut onerom = FakeOneRom::new("fire-24-f", None);
    let (result, lines) = run(&files.erase(), &mut onerom, false, no_manifests()).await;
    result.unwrap();
    assert_eq!(lines.last().unwrap(), text::prompt::ABORTED);
    assert!(onerom.log.is_empty());
    assert!(!Path::new(&files.path("c64")).exists());
}

/// A backup already in the directory may be the only copy of a One ROM, so it
/// isn't replaced.
#[tokio::test]
async fn an_existing_backup_fails_before_the_prompt() {
    let files = Files::new();
    std::fs::create_dir(files.path("c64")).unwrap();
    let file = Path::new(&files.path("c64")).join(BACKUP_FILE);
    std::fs::write(&file, b"earlier").unwrap();
    let mut onerom = FakeOneRom::new("fire-24-f", None);
    let (result, lines) = run(&files.erase(), &mut onerom, true, no_manifests()).await;
    assert_eq!(
        result.unwrap_err().to_string(),
        text::recovery::backup_exists(&file.display().to_string())
    );
    assert!(lines.is_empty());
    assert_eq!(std::fs::read(&file).unwrap(), b"earlier");
}

/// A support firmware manifest with `firmware`'s list as `releases`.
fn support_manifest(web: &Web, firmware: &str, releases: serde_json::Value, latest: &str) {
    web.signed(
        "/support-firmware.json",
        &serde_json::json!({ "type": "support-firmware", "version": 1,
            "firmware": { firmware: releases }, "latest": { firmware: latest } }),
    );
}

#[tokio::test]
async fn erase_settings_downloads_the_latest_recovery_firmware() {
    let web = Web::start();
    web.airfrog_manifest();
    let rec = firmware();
    web.put("/r.bin", rec.clone());
    let release = |version: &str| {
        serde_json::json!({ "version": version, "commit": "1a2b3c4d", "image": {
            "url": web.url("/r.bin"), "size": rec.len(), "sha256": hex::encode(sha2::Sha256::digest(&rec))
        } })
    };
    support_manifest(
        &web,
        layout::RECOVERY_FIRMWARE,
        serde_json::json!([release("0.3.0"), release("0.2.0"), release("0.1.0")]),
        "0.2.0",
    );
    let dir = tempfile::tempdir().unwrap();
    let mut onerom = FakeOneRom::new("fire-24-f", Some(layout::RESULT_DONE));
    let cmd = format!(
        "erase-settings --onerom-backup {}",
        dir.path().join("b").display()
    );
    let (result, lines) = run(&cmd, &mut onerom, true, web.source()).await;
    result.unwrap();
    assert_eq!(lines[0], text::recovery::downloading_recovery("0.2.0"));
    assert!(
        lines
            .iter()
            .any(|l| l == text::recovery::ERASED.lines().next().unwrap())
    );
}

#[tokio::test]
async fn a_manifest_without_the_recovery_firmware_fails() {
    let web = Web::start();
    web.airfrog_manifest();
    support_manifest(&web, "other", serde_json::json!([]), "0.1.0");
    let mut onerom = FakeOneRom::new("fire-24-f", None);
    let (result, _) = run("commission", &mut onerom, true, web.source()).await;
    assert_eq!(
        result.unwrap_err().to_string(),
        "Recovery firmware release not found."
    );
}

#[tokio::test]
async fn reinstall_downloads_a_release() {
    let web = Web::start();
    mini_release(&web, &image(1, "0.4.0"));
    let files = Files::new();
    let cmd = format!(
        "reinstall --model mini --recovery-firmware {} --onerom-backup {}",
        files.path("recovery.bin"),
        files.path("c64")
    );
    let mut onerom = FakeOneRom::new("fire-24-f", Some(layout::RESULT_DONE));
    let (result, lines) = run(&cmd, &mut onerom, true, web.source()).await;
    result.unwrap();
    assert_eq!(lines[0], text::program::downloading("0.4.0"));
}

/// A local image of a model the schema has but hasn't released, here
/// airfrog-site's test model, is reinstalled. One with a number the schema
/// doesn't have fails.
#[tokio::test]
async fn a_local_image_of_any_model_in_the_schema_is_reinstalled() {
    let files = Files::new();
    let unreleased = image(crate::schema::UNRELEASED_TEST_MODELS[0], "0.4.0");
    std::fs::write(files.path("airfrog.bin"), &unreleased).unwrap();
    let mut onerom = FakeOneRom::new("fire-24-f", Some(layout::RESULT_DONE));
    let (result, _) = run(&files.reinstall(), &mut onerom, true, no_manifests()).await;
    result.unwrap();
    assert_eq!(onerom.log, ["write", "wait", "write"]);

    std::fs::remove_dir_all(files.path("c64")).unwrap();
    std::fs::write(files.path("airfrog.bin"), image(u16::MAX, "0.4.0")).unwrap();
    let mut onerom = FakeOneRom::new("fire-24-f", None);
    let (result, _) = run(&files.reinstall(), &mut onerom, true, no_manifests()).await;
    assert_eq!(
        result.unwrap_err().to_string(),
        text::program::invalid_file(&files.path("airfrog.bin"))
    );
    assert!(onerom.log.is_empty());
}

#[tokio::test]
async fn an_image_over_1_5mb_fails() {
    let files = Files::new();
    let mut big = image(1, "0.4.0");
    let len = (layout::IMAGE_MAX + 1).next_multiple_of(16);
    big.resize(len, 0);
    big[28..32].copy_from_slice(&((len - 24 - 8 - 16) as u32).to_le_bytes());
    std::fs::write(files.path("airfrog.bin"), big).unwrap();
    let mut onerom = FakeOneRom::new("fire-24-f", None);
    let (result, _) = run(&files.reinstall(), &mut onerom, true, no_manifests()).await;
    assert_eq!(
        result.unwrap_err().to_string(),
        format!(
            "Firmware file larger than 1.5MB: {}",
            files.path("airfrog.bin")
        )
    );
    assert!(onerom.log.is_empty());
}

#[tokio::test]
async fn commission_runs_the_serial_firmware_in_ram() {
    let dir = tempfile::tempdir().unwrap();
    let serial = dir.path().join("serial.bin");
    std::fs::write(&serial, firmware()).unwrap();
    let mut onerom = FakeOneRom::new("fire-24-f", None);
    let before = onerom.flash.clone();
    let cmd = format!("commission --recovery-firmware {}", serial.display());
    let (result, lines) = run(&cmd, &mut onerom, true, no_manifests()).await;
    result.unwrap();
    assert_eq!(lines[0], text::recovery::STARTING);
    let (address, image) = onerom.ram.unwrap();
    assert_eq!(address, layout::SERIAL_ADDR);
    assert_eq!(
        image[layout::SETTINGS_OFFSET + layout::SETTINGS_TX_OFFSET],
        16
    );
    assert_eq!(onerom.flash, before);
}

/// A failed restore displays the backup and the command that writes it back.
#[tokio::test]
async fn a_failed_restore_displays_the_restore_command() {
    let files = Files::new();
    let mut onerom = FakeOneRom::new("fire-24-f", Some(layout::RESULT_DONE));
    onerom.restore_fails = true;
    let (result, _) = run(&files.erase(), &mut onerom, true, no_manifests()).await;
    let file = Path::new(&files.path("c64")).join(BACKUP_FILE);
    assert_eq!(
        result.unwrap_err().to_string(),
        text::recovery::not_restored(
            &files.path("c64"),
            &text::recovery::restore_command(
                &file.display().to_string(),
                "E6614103E7452D2F",
                "fire-24-f"
            )
        )
    );
    assert!(file.exists());
}
