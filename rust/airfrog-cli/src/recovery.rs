// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! The commands that recover an Airfrog through a One ROM connected by USB:
//! `recovery reinstall`, `recovery erase-settings` and `recovery commission`.
//! Only `onerom airfrog` has them.  The library does Airfrog's part, and
//! [`OneRom`], which the CLI implements, does One ROM's.

use std::path::{Path, PathBuf};

use clap::{Args, Subcommand};
use onerom_config::hw::Board;
use onerom_config::mcu::Family;
use onerom_config::pin::HeaderPin;
use sha2::{Digest, Sha256};

use crate::firmware::{find_release, model_names, read_firmware, release_image};
use crate::manifest::{FirmwareManifest, download_file, file_name, read_file};
use crate::schema::recovery as layout;
use crate::schema::{self, text};
use crate::{Context, Error};

/// The failure of a recovery command with `--airfrog`.
pub const OVER_USB: &str = text::select::OVER_USB;

/// The recovery commands.
#[derive(Debug, Subcommand)]
pub enum RecoveryCommand {
    /// Reinstall Airfrog firmware through One ROM
    ///
    /// One ROM must be connected by USB and fitted to Airfrog. The One ROM
    /// flash the recovery overwrites is backed up. One ROM runs the recovery
    /// firmware until it is power cycled, when Airfrog reinstalls its
    /// firmware. One ROM is then restored from the backup.
    Reinstall(ReinstallArgs),

    /// Erase the Airfrog settings, password and extensions through One ROM
    ///
    /// The Airfrog firmware is retained. One ROM is backed up and restored as
    /// for reinstall.
    EraseSettings(EraseSettingsArgs),

    /// Start One ROM as the USB serial adapter for commissioning Airfrog
    /// again over serial
    ///
    /// One ROM runs the serial firmware from RAM, so its flash doesn't
    /// change. The wiring and the commissioning steps are at
    /// airfrog.org/commissioning.
    Commission(CommissionArgs),
}

#[derive(Debug, Args)]
pub struct ReinstallArgs {
    /// Release to install, for example 0.3.0. The latest release by default.
    /// Conflicts with --firmware.
    #[arg(long, value_name = "VERSION", conflicts_with = "firmware", value_parser = crate::args::parse_version)]
    pub version: Option<String>,

    /// Local Airfrog firmware image. Conflicts with --version and --model.
    #[arg(
        long,
        visible_alias = "fw",
        value_name = "FILE",
        conflicts_with = "model"
    )]
    pub firmware: Option<PathBuf>,

    /// The Airfrog model fitted. Required without --firmware. Conflicts with
    /// --firmware.
    #[arg(long, value_name = "MODEL", required_unless_present = "firmware", ignore_case = true,
        value_parser = crate::args::model_parser())]
    pub model: Option<u16>,

    /// Directory the One ROM flash the recovery overwrites is backed up to.
    /// Created if it doesn't exist.
    #[arg(long, value_name = "DIR")]
    pub onerom_backup: PathBuf,

    /// Local build of the recovery firmware.
    #[arg(long, value_name = "FILE")]
    pub recovery_firmware: Option<PathBuf>,
}

#[derive(Debug, Args)]
pub struct EraseSettingsArgs {
    /// Directory the One ROM flash the recovery overwrites is backed up to.
    /// Created if it doesn't exist.
    #[arg(long, value_name = "DIR")]
    pub onerom_backup: PathBuf,

    /// Local build of the recovery firmware.
    #[arg(long, value_name = "FILE")]
    pub recovery_firmware: Option<PathBuf>,
}

#[derive(Debug, Args)]
pub struct CommissionArgs {
    /// Local build of the serial firmware, which One ROM runs from RAM.
    #[arg(long, value_name = "FILE")]
    pub recovery_firmware: Option<PathBuf>,
}

/// One ROM's part of the recovery commands: the operations on the One ROM
/// connected by USB.  The CLI that reaches One ROM implements it, and
/// displays the progress of what it writes.
#[allow(async_fn_in_trait)]
pub trait OneRom {
    /// The board's name, for example `fire-24-f`.
    fn board(&self) -> String;

    /// One ROM's serial number, for example `E6614103E7452D2F`.
    fn serial(&self) -> String;

    /// One ROM as a prompt displays it, for example `One ROM fire-24-f -
    /// Firmware: v0.8.2 State: Running Serial: E6614103E7452D2F`.
    fn description(&self) -> String;

    /// Writes each block of data to flash at its address, then reboots One
    /// ROM, which starts the firmware at the start of flash.
    async fn write_flash(&mut self, blocks: &[(u32, Vec<u8>)]) -> Result<(), Error>;

    /// Waits for One ROM to return to its bootloader, without a time limit.
    async fn wait_for_bootloader(&mut self) -> Result<(), Error>;

    /// Reads `len` bytes of flash at `address`.
    async fn read_flash(&mut self, address: u32, len: u32) -> Result<Vec<u8>, Error>;

    /// Writes `image` to RAM at `address` and starts it.
    async fn run_in_ram(&mut self, address: u32, image: &[u8]) -> Result<(), Error>;
}

/// Runs `command` with One ROM's part done by `onerom`.
pub async fn run(
    command: &RecoveryCommand,
    ctx: &mut Context<'_>,
    onerom: &mut impl OneRom,
) -> Result<(), Error> {
    match command {
        RecoveryCommand::Reinstall(args) => reinstall(ctx, onerom, args).await,
        RecoveryCommand::EraseSettings(args) => erase(ctx, onerom, args).await,
        RecoveryCommand::Commission(args) => commission(ctx, onerom, args).await,
    }
}

/// The board `name`, or `UNSUPPORTED_BOARD`.
fn board(name: &str) -> Result<Board, Error> {
    Board::try_from_str(name).ok_or_else(|| Error::message(text::recovery::unsupported_board(name)))
}

/// Whether SEL_A's and SEL_B's GPIOs are an I2C SDA and SCL pair of one
/// RP2350 I2C block, as Airfrog's I2C requires. An even GPIO is SDA and an
/// odd one SCL, and bit 1 of the GPIO is the block.
fn i2c_pair(a: u8, b: u8) -> bool {
    let (sda, scl) = if a & 1 == 0 { (a, b) } else { (b, a) };
    sda & 1 == 0 && scl & 1 == 1 && (sda >> 1) & 1 == (scl >> 1) & 1
}

/// The GPIO the serial firmware uses on One ROM leg `leg`. On a leg wired to
/// two GPIOs it drives the first, and the other remains an input.
fn leg_gpio(board: &Board, leg: u8) -> Option<u8> {
    board.gpios_for_socket_pin(leg).first().copied()
}

/// The settings block for `board`.  `recovery` for the recovery firmware,
/// which requires SEL_A and SEL_B, otherwise the serial firmware, which
/// requires the four legs wired to J2.
pub fn settings(board_name: &str, recovery: bool) -> Result<[u8; layout::SETTINGS_LEN], Error> {
    let b = board(board_name)?;
    let [sel_a, sel_b] = [0, 1].map(|i| HeaderPin::Select(i).gpio_on(&b));
    let legs = [
        (layout::SETTINGS_TX_OFFSET, layout::TX_LEG),
        (layout::SETTINGS_RX_OFFSET, layout::RX_LEG),
        (layout::SETTINGS_DTR_OFFSET, layout::DTR_LEG),
        (layout::SETTINGS_RTS_OFFSET, layout::RTS_LEG),
    ]
    .map(|(at, leg)| (at, leg_gpio(&b, leg)));
    let usable = b.mcu_family() == Family::Rp2350
        && if recovery {
            matches!((sel_a, sel_b), (Some(a), Some(b)) if i2c_pair(a, b))
        } else {
            legs.iter().all(|(_, gpio)| gpio.is_some())
        };
    if !usable {
        return Err(Error::message(text::recovery::unsupported_board(
            board_name,
        )));
    }
    let none = layout::SETTINGS_NONE;
    let mut block = [0u8; layout::SETTINGS_LEN];
    block[..4].copy_from_slice(&layout::SETTINGS_MAGIC.to_le_bytes());
    block[layout::SETTINGS_VERSION_OFFSET] = layout::SETTINGS_VERSION;
    block[layout::SETTINGS_SEL_A_OFFSET] = sel_a.unwrap_or(none);
    block[layout::SETTINGS_SEL_B_OFFSET] = sel_b.unwrap_or(none);
    block[layout::SETTINGS_LED_OFFSET] = b.pin_status();
    for (at, gpio) in legs {
        block[at] = gpio.unwrap_or(none);
    }
    Ok(block)
}

/// `firmware` with its settings block filled.  It must have the block's
/// magic at its offset, and be at most `max` bytes.
pub fn fill_settings(
    firmware: &[u8],
    settings: &[u8; layout::SETTINGS_LEN],
    max: usize,
    name: &str,
) -> Result<Vec<u8>, Error> {
    let at = layout::SETTINGS_OFFSET;
    let magic = layout::SETTINGS_MAGIC.to_le_bytes();
    if firmware.len() > max || firmware.get(at..at + 4) != Some(&magic[..]) {
        return Err(Error::message(text::recovery::invalid_recovery_firmware(
            name,
        )));
    }
    let mut out = firmware.to_vec();
    out[at..at + layout::SETTINGS_LEN].copy_from_slice(settings);
    Ok(out)
}

/// The request header's sector: the header, then erased flash.  `image` is
/// `None` to erase the settings.
pub fn request(image: Option<&[u8]>) -> Vec<u8> {
    let mut sector = vec![0xFF; layout::REQUEST_SECTOR];
    let header = &mut sector[..layout::REQUEST_LEN];
    header.fill(0);
    header[..4].copy_from_slice(layout::REQUEST_MAGIC.as_bytes());
    header[layout::REQUEST_VERSION_OFFSET] = layout::REQUEST_VERSION;
    // The recovery firmware records the result in one page program, which
    // only clears bits, so the result starts erased.
    header[layout::REQUEST_RESULT_OFFSET] = 0xFF;
    header[layout::REQUEST_ACTION_OFFSET] = match image {
        Some(_) => layout::ACTION_REINSTALL,
        None => layout::ACTION_ERASE,
    };
    if let Some(image) = image {
        let at = layout::REQUEST_IMAGE_SIZE_OFFSET;
        header[at..at + 4].copy_from_slice(&(image.len() as u32).to_le_bytes());
        let at = layout::REQUEST_IMAGE_SHA256_OFFSET;
        header[at..at + 32].copy_from_slice(&Sha256::digest(image));
    }
    let at = layout::REQUEST_RESULT_ADDR_OFFSET;
    header[at..at + 4].copy_from_slice(&layout::RESULT_ADDR.to_le_bytes());
    sector
}

/// The recovery firmware's result in a header read back from One ROM.  `None`
/// where the request didn't run, which leaves the magic in place.
pub fn result(header: &[u8]) -> Option<u8> {
    let ran = header.get(..4) != Some(layout::REQUEST_MAGIC.as_bytes());
    ran.then(|| header.get(layout::REQUEST_RESULT_OFFSET).copied())
        .flatten()
}

/// Why a request failed, from its result, or `None` where it succeeded.
pub fn failure(result: Option<u8>) -> Option<String> {
    use text::recovery as t;
    let reason = match result {
        Some(layout::RESULT_DONE) => return None,
        None => t::NOT_RUN.to_string(),
        Some(layout::RESULT_WRONG_MODEL) => t::WRONG_MODEL.to_string(),
        Some(layout::RESULT_SHA256_MISMATCH) => t::SHA256_MISMATCH.to_string(),
        Some(layout::RESULT_INVALID_FIRMWARE) => t::INVALID_FIRMWARE.to_string(),
        Some(layout::RESULT_TOO_LARGE) => t::IMAGE_TOO_LARGE.to_string(),
        Some(layout::RESULT_ONEROM_UNREADABLE) => t::ONEROM_UNREADABLE.to_string(),
        Some(layout::RESULT_WRITE_FAILED) => t::WRITE_FAILED.to_string(),
        Some(layout::RESULT_ERASE_FAILED) => t::ERASE_FAILED_REASON.to_string(),
        Some(layout::RESULT_HEADER_INVALID) => t::HEADER_INVALID.to_string(),
        Some(layout::ONEROM_NOT_ACKNOWLEDGED) => t::NOT_ACKNOWLEDGED.to_string(),
        Some(layout::ONEROM_NOT_READ) => t::NOT_READ.to_string(),
        Some(layout::ONEROM_STOPPED) => t::STOPPED.to_string(),
        Some(code) => t::unknown_code(code.into()),
    };
    Some(reason)
}

/// The recovery firmware, or the serial firmware where `serial`: the local
/// build in `local`, or the latest release.  Returns the firmware and its
/// file, for a failure.
async fn onerom_firmware(
    ctx: &mut Context<'_>,
    local: Option<&PathBuf>,
    serial: bool,
) -> Result<(Vec<u8>, String), Error> {
    if let Some(path) = local {
        return Ok((read_file(path)?, path.display().to_string()));
    }
    let manifest = ctx.manifests.support_firmware().await?;
    let key = if serial {
        layout::SERIAL_FIRMWARE
    } else {
        layout::RECOVERY_FIRMWARE
    };
    let release = manifest
        .release(key, None)
        .ok_or_else(|| Error::message(text::recovery::NO_RECOVERY_FIRMWARE))?;
    ctx.console
        .line(&text::recovery::downloading_recovery(&release.version));
    let firmware = download_file(&release.image).await?;
    Ok((firmware, file_name(&release.image.url).to_string()))
}

/// `size` as the docs and output write it, for example 1.5MB.
fn mb(size: usize) -> String {
    format!("{}MB", size as f64 / (1024.0 * 1024.0))
}

/// The Airfrog image `recovery reinstall` installs: a release's or a local
/// file.
async fn airfrog_image(
    ctx: &mut Context<'_>,
    args: &ReinstallArgs,
    manifest: Option<&FirmwareManifest>,
) -> Result<Vec<u8>, Error> {
    let too_large =
        |file: &str| Error::message(text::recovery::too_large(&mb(layout::IMAGE_MAX), file));
    if let Some(path) = &args.firmware {
        let data = read_file(path)?;
        let file = path.display().to_string();
        let at = schema::IMAGE_MODEL_OFFSET;
        let number = data
            .get(at..at + 2)
            .map(|b| u16::from_le_bytes([b[0], b[1]]))
            .ok_or_else(|| Error::message(text::program::invalid_file(&file)))?;
        let (_, signed) = read_firmware(data, number, &file)?;
        if !schema::MODEL_NUMBERS.contains(&number) {
            return Err(Error::message(text::program::invalid_file(&file)));
        }
        if signed.image.len() > layout::IMAGE_MAX {
            return Err(too_large(&file));
        }
        if signed.signature.is_none() {
            ctx.console.line(text::program::UNSIGNED);
        }
        return Ok(signed.image);
    }
    let number = args
        .model
        .expect("clap requires --model without --firmware");
    let manifest = manifest.expect("read without --firmware");
    let release = find_release(manifest, args.version.as_deref(), number)?;
    ctx.console
        .line(&text::program::downloading(&release.version));
    let (version, signed) = release_image(release, number).await?;
    let image = signed.image;
    if image.len() > layout::IMAGE_MAX {
        let firmware = crate::manifest::airfrog_firmware(model_names(number).expect("parsed").0);
        let url = &manifest
            .release(&firmware, Some(&version))
            .expect("downloaded")
            .image
            .url;
        return Err(too_large(file_name(url)));
    }
    Ok(image)
}

async fn reinstall(
    ctx: &mut Context<'_>,
    onerom: &mut impl OneRom,
    args: &ReinstallArgs,
) -> Result<(), Error> {
    let settings = settings(&onerom.board(), true)?;
    let manifest = match args.firmware {
        None => Some(ctx.manifests.firmware().await?),
        Some(_) => None,
    };
    let image = airfrog_image(ctx, args, manifest.as_ref()).await?;
    let (firmware, name) = onerom_firmware(ctx, args.recovery_firmware.as_ref(), false).await?;
    let firmware = fill_settings(&firmware, &settings, layout::FIRMWARE_MAX, &name)?;
    let blocks = vec![
        (layout::FIRMWARE_ADDR, firmware),
        (layout::REQUEST_ADDR, request(Some(&image))),
        (layout::IMAGE_ADDR, image),
    ];
    recover(ctx, onerom, &args.onerom_backup, blocks, true).await
}

async fn erase(
    ctx: &mut Context<'_>,
    onerom: &mut impl OneRom,
    args: &EraseSettingsArgs,
) -> Result<(), Error> {
    let settings = settings(&onerom.board(), true)?;
    let (firmware, name) = onerom_firmware(ctx, args.recovery_firmware.as_ref(), false).await?;
    let firmware = fill_settings(&firmware, &settings, layout::FIRMWARE_MAX, &name)?;
    let blocks = vec![
        (layout::FIRMWARE_ADDR, firmware),
        (layout::REQUEST_ADDR, request(None)),
    ];
    recover(ctx, onerom, &args.onerom_backup, blocks, false).await
}

/// The backup's file in the `--onerom-backup` directory.
pub const BACKUP_FILE: &str = "onerom-flash.bin";

/// One ROM's flash is backed up in blocks of this size, the flash's erase
/// block.
const BACKUP_BLOCK: u32 = 0x10000;

/// The length of One ROM flash from `FIRMWARE_ADDR` that `blocks` overwrite,
/// in whole backup blocks.
pub fn backup_len(blocks: &[(u32, Vec<u8>)]) -> u32 {
    let end = blocks
        .iter()
        .map(|(address, data)| address + data.len() as u32)
        .max()
        .unwrap_or(layout::FIRMWARE_ADDR);
    (end - layout::FIRMWARE_ADDR).next_multiple_of(BACKUP_BLOCK)
}

/// Reads the One ROM flash `blocks` overwrite into `file`.
async fn back_up(
    onerom: &mut impl OneRom,
    blocks: &[(u32, Vec<u8>)],
    file: &Path,
) -> Result<Vec<u8>, Error> {
    let len = backup_len(blocks);
    let mut copy = Vec::with_capacity(len as usize);
    for at in (0..len).step_by(BACKUP_BLOCK as usize) {
        copy.extend(
            onerom
                .read_flash(layout::FIRMWARE_ADDR + at, BACKUP_BLOCK)
                .await?,
        );
    }
    let written = file
        .parent()
        .map_or(Ok(()), std::fs::create_dir_all)
        .and_then(|()| std::fs::write(file, &copy));
    written.map_err(|e| {
        Error::message(text::download::file(
            &file.display().to_string(),
            &e.to_string(),
        ))
    })?;
    Ok(copy)
}

/// Backs up the One ROM flash `blocks` overwrite, writes `blocks`, waits for
/// the result and writes the backup back.  `reinstall` for `recovery
/// reinstall`'s output, otherwise `recovery erase-settings`'s.
async fn recover(
    ctx: &mut Context<'_>,
    onerom: &mut impl OneRom,
    backup: &Path,
    blocks: Vec<(u32, Vec<u8>)>,
    reinstall: bool,
) -> Result<(), Error> {
    let file = backup.join(BACKUP_FILE);
    let file_text = file.display().to_string();
    if file.exists() {
        return Err(Error::message(text::recovery::backup_exists(&file_text)));
    }
    ctx.console.line(text::recovery::REPLACE);
    ctx.console
        .line(&text::recovery::device(&onerom.description()));
    if !ctx.console.confirm(text::recovery::CONFIRM)? {
        ctx.console.line(text::prompt::ABORTED);
        return Ok(());
    }
    let dir = backup.display().to_string();
    ctx.console.line(&text::recovery::backing_up(&dir));
    let copy = back_up(onerom, &blocks, &file).await?;

    let command = text::recovery::restore_command(&file_text, &onerom.serial(), &onerom.board());
    let not_restored = || Error::message(text::recovery::not_restored(&dir, &command));
    let outcome = tokio::select! {
        outcome = run_request(ctx, onerom, &blocks, reinstall) => outcome,
        _ = tokio::signal::ctrl_c() => return Err(not_restored()),
    };
    let failed = match outcome {
        Ok(failed) => failed,
        Err(e) => {
            ctx.console.line(&e.to_string());
            true
        }
    };
    ctx.console.line(&text::recovery::restoring(&dir));
    if let Err(e) = onerom.write_flash(&[(layout::FIRMWARE_ADDR, copy)]).await {
        ctx.console.line(&e.to_string());
        return Err(not_restored());
    }
    if failed {
        return Err(Error::Reported);
    }
    Ok(())
}

/// Writes the request, waits for One ROM to return and displays the result.
/// Returns whether the request failed.
async fn run_request(
    ctx: &mut Context<'_>,
    onerom: &mut impl OneRom,
    blocks: &[(u32, Vec<u8>)],
    reinstall: bool,
) -> Result<bool, Error> {
    use text::recovery as t;
    onerom.write_flash(blocks).await?;
    ctx.console.line(if reinstall {
        t::READY_REINSTALL
    } else {
        t::READY_ERASE
    });
    onerom.wait_for_bootloader().await?;
    let header = onerom
        .read_flash(layout::REQUEST_ADDR, layout::REQUEST_LEN as u32)
        .await?;
    let line = match (failure(result(&header)), reinstall) {
        (None, true) => t::REINSTALLED.to_string(),
        (None, false) => t::ERASED.to_string(),
        (Some(reason), true) => t::reinstall_failed(&reason),
        (Some(reason), false) => t::erase_failed(&reason),
    };
    let failed = !matches!(result(&header), Some(layout::RESULT_DONE));
    ctx.console.line(&line);
    Ok(failed)
}

async fn commission(
    ctx: &mut Context<'_>,
    onerom: &mut impl OneRom,
    args: &CommissionArgs,
) -> Result<(), Error> {
    let settings = settings(&onerom.board(), false)?;
    let (firmware, name) = onerom_firmware(ctx, args.recovery_firmware.as_ref(), true).await?;
    let firmware = fill_settings(&firmware, &settings, usize::MAX, &name)?;
    ctx.console.line(text::recovery::STARTING);
    onerom.run_in_ram(layout::SERIAL_ADDR, &firmware).await?;
    ctx.console.line(text::recovery::COMMISSION);
    Ok(())
}
