// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! `airfrog inspect`, `program` and `reboot`.

use airfrog_client::{AirfrogError, FwInfo, HwInfo, Interface};
use sha2::{Digest, Sha256};

use crate::args::ProgramArgs;
use crate::format::{block, verbose_line};
use crate::manifest::{
    FirmwareManifest, Release, airfrog_firmware, download_file, file_name, read_file,
};
use crate::schema::{self, text};
use crate::select::{connect, reconnect};
use crate::signed::{self, Signed};
use crate::{Context, Error};

/// The first byte of an ESP-IDF image.
pub(crate) const ESP_IMAGE_MAGIC: u8 = 0xE9;
/// esp_app_desc_t's magic word, after the image and segment headers.
const APP_DESC_MAGIC: u32 = 0xABCD_5432;
const APP_DESC_MAGIC_OFFSET: usize = 32;
/// esp_app_desc_t's version and project_name.
const VERSION_OFFSET: usize = 48;
const PROJECT_OFFSET: usize = 80;
const TEXT_LEN: usize = 32;

/// A NUL-terminated text field of an image.
fn c_text(data: &[u8], at: usize) -> String {
    let field = &data[at..at + TEXT_LEN];
    let end = field.iter().position(|&b| b == 0).unwrap_or(TEXT_LEN);
    String::from_utf8_lossy(&field[..end]).into_owned()
}

/// Checks a firmware image, the file `file`: an ESP-IDF app image of the
/// Airfrog project for `model`.  Returns the version in its app
/// description, without a leading v.
pub(crate) fn check_image(data: &[u8], model: u16, file: &str) -> Result<String, Error> {
    let invalid = || Error::message(text::program::invalid_file(file));
    if data.len() < schema::IMAGE_MODEL_OFFSET + 2
        || data[0] != ESP_IMAGE_MAGIC
        || u32::from_le_bytes(data[APP_DESC_MAGIC_OFFSET..][..4].try_into().unwrap())
            != APP_DESC_MAGIC
        || c_text(data, PROJECT_OFFSET) != schema::PROJECT
    {
        return Err(invalid());
    }
    let at = schema::IMAGE_MODEL_OFFSET;
    if u16::from_le_bytes([data[at], data[at + 1]]) != model {
        return Err(Error::message(text::program::wrong_model(file)));
    }
    let version = c_text(data, VERSION_OFFSET);
    Ok(version.strip_prefix('v').unwrap_or(&version).to_string())
}

/// The firmware manifest's key and the name of `model`.
pub(crate) fn model_names(model: u16) -> Option<(&'static str, &'static str)> {
    schema::MODELS
        .iter()
        .find(|v| v.1 == model)
        .map(|v| (v.0, v.2))
}

/// An Airfrog model.
pub(crate) struct Model {
    pub name: &'static str,
    /// GET_HW_INFO's chip.
    pub chip: u16,
}

/// The released model with the number `model`, which
/// [`crate::args::model_parser()`] returned.
pub(crate) fn model(model: u16) -> Model {
    schema::MODELS
        .iter()
        .find(|v| v.1 == model)
        .map(|v| Model {
            name: v.2,
            chip: v.3,
        })
        .expect("a released model")
}

/// The name of an Airfrog MCU.
pub(crate) fn mcu_name(chip: u16) -> String {
    schema::CHIPS
        .iter()
        .find(|c| c.0 == chip)
        .map(|c| c.1.to_string())
        .unwrap_or_else(|| text::inspect::unknown_mcu(chip))
}

/// Whether an Airfrog with the MCU `chip` has PSRAM.
pub(crate) fn chip_psram(chip: u16) -> bool {
    schema::CHIPS.iter().any(|c| c.0 == chip && c.2)
}

fn mcu(hw: &HwInfo) -> String {
    text::inspect::mcu_revision(&mcu_name(hw.chip), hw.chip_rev.0, hw.chip_rev.1)
}

/// A size in MB, or in KB below 1MB.
pub(crate) fn size(bytes: u32) -> String {
    if bytes >= 1024 * 1024 {
        text::inspect::mb(bytes / (1024 * 1024))
    } else {
        text::inspect::kb(bytes / 1024)
    }
}

/// The factory app's version with its commit, or Unknown when Airfrog can't
/// read the factory app.
fn factory_app(fw: &FwInfo) -> String {
    if fw.factory_version == [0; 3] {
        return text::inspect::UNKNOWN.to_string();
    }
    version_with_commit(&fw.factory_version_text(), &fw.factory_commit)
}

/// `version` as displayed, with `commit` unless it's empty.
fn version_with_commit(version: &str, commit: &str) -> String {
    let version = text::inspect::version(version);
    if commit.is_empty() {
        version
    } else {
        text::inspect::with_commit(&version, commit)
    }
}

/// The bootloader's version with its commit, or Unknown when Airfrog can't read
/// it.
fn bootloader(fw: &FwInfo) -> String {
    match fw.bootloader {
        0 => text::inspect::UNKNOWN.to_string(),
        n => version_with_commit(&n.to_string(), &fw.bootloader_commit),
    }
}

pub(crate) async fn cmd_inspect(ctx: &mut Context<'_>) -> Result<(), Error> {
    let s = connect(ctx).await?;
    let hw = s.airfrog.hw_info().await.map_err(|e| s.fail(e))?;
    let fw = s.airfrog.fw_info().await.map_err(|e| s.fail(e))?;
    let hostname = s.airfrog.hostname().await.map_err(|e| s.fail(e))?;
    let name = model_names(hw.model)
        .map(|v| v.1.to_string())
        .unwrap_or_else(|| text::inspect::unknown_model(hw.model));
    let mut rows = vec![
        (
            text::inspect::FIRMWARE,
            text::inspect::version(&fw.version_text()),
        ),
        (text::inspect::FACTORY, factory_app(&fw)),
        (text::inspect::BOOTLOADER, bootloader(&fw)),
        (
            text::inspect::HOSTNAME,
            hostname.configured_hostname.clone(),
        ),
    ];
    let clash = hostname.hostname != hostname.configured_hostname;
    if clash {
        rows.push((text::inspect::HOSTNAME_IN_USE, hostname.hostname.clone()));
    }
    rows.extend([
        (text::inspect::SERIAL_NUMBER, hw.serial.clone()),
        (text::inspect::MCU, mcu(&hw)),
        (text::inspect::FLASH, size(hw.flash)),
    ]);
    if hw.psram != 0 {
        rows.push((text::inspect::PSRAM, size(hw.psram)));
    }
    block(ctx.console, &text::inspect::name(&name), &rows);
    if clash {
        ctx.console.line(&text::inspect::clash(
            &hostname.configured_hostname,
            &hostname.hostname,
        ));
    }
    Ok(())
}

/// The firmware manifest's release `version` of `model`'s Airfrog
/// firmware, or its latest.
pub(crate) fn find_release<'m>(
    manifest: &'m FirmwareManifest,
    version: Option<&str>,
    model: u16,
) -> Result<&'m Release, Error> {
    let key = model_names(model)
        .map(|v| v.0.to_string())
        .unwrap_or_else(|| model.to_string());
    let firmware = airfrog_firmware(&key);
    manifest
        .release(&firmware, version)
        .ok_or_else(|| match version {
            Some(version) if manifest.has(&firmware) => {
                Error::message(text::program::not_released(version))
            }
            _ => Error::message(text::program::no_firmware(&key)),
        })
}

/// A firmware file read as a signed file, its image checked with
/// [`check_image()`]: the image's version and the file's image and
/// signature.
pub(crate) fn read_firmware(
    data: Vec<u8>,
    model: u16,
    file: &str,
) -> Result<(String, Signed), Error> {
    let signed =
        signed::firmware(data).ok_or_else(|| Error::message(text::program::invalid_file(file)))?;
    let version = check_image(&signed.image, model, file)?;
    Ok((version, signed))
}

/// Whether the firmware manifest contains the factory image `image`.  An
/// image the manifest isn't read to contain, the manifest not loading
/// included, is unsigned.
pub(crate) async fn is_signed_factory(ctx: &Context<'_>, image: &[u8]) -> bool {
    match ctx.manifests.firmware().await {
        Ok(manifest) => manifest.contains_factory(image),
        Err(e) => {
            log::debug!("Firmware manifest: {e}");
            false
        }
    }
}

/// `release` of `model`'s Airfrog firmware: the version, and the image and
/// its signature, checked.
pub(crate) async fn release_image(
    release: &Release,
    model: u16,
) -> Result<(String, Signed), Error> {
    let file = download_file(&release.image).await?;
    let (_, signed) = read_firmware(file, model, file_name(&release.image.url))?;
    Ok((release.version.clone(), signed))
}

/// Whether the image's version `version`, from its app description, is older
/// than `running`, as Airfrog compares them: by number, with a version that
/// isn't MAJOR.MINOR.PATCH counting as older.
fn older(version: &str, running: [u8; 3]) -> bool {
    let parts: Vec<Option<u32>> = version
        .split('.')
        .map(|n| {
            n.parse()
                .ok()
                .filter(|_| n.bytes().all(|b| b.is_ascii_digit()))
        })
        .collect();
    match parts[..] {
        [Some(a), Some(b), Some(c)] => [a, b, c] < running.map(u32::from),
        _ => true,
    }
}

pub(crate) async fn cmd_program(ctx: &mut Context<'_>, args: &ProgramArgs) -> Result<(), Error> {
    let s = connect(ctx).await?;
    let hw = s.airfrog.hw_info().await.map_err(|e| s.fail(e))?;
    let previous = s.airfrog.fw_info().await.map_err(|e| s.fail(e))?;
    let (version, signed) = match &args.firmware {
        Some(path) => {
            let file = path.display().to_string();
            read_firmware(read_file(path)?, hw.model, &file)?
        }
        None => {
            let manifest = ctx.manifests.firmware().await?;
            let release = find_release(&manifest, args.version.as_deref(), hw.model)?;
            verbose_line(ctx, &text::program::downloading(&release.version));
            release_image(release, hw.model).await?
        }
    };
    let signature = signed.signature_for(&s.airfrog);
    // As the Airfrog UI does, what Airfrog allows only over the recovery
    // button's access point fails before anything is sent.
    if s.airfrog.interface() != Interface::ApButton {
        if signature.is_none() {
            return Err(Error::message(text::program::UNSIGNED_NOT_PERMITTED));
        }
        if older(&version, previous.version) {
            return Err(Error::message(text::program::older_not_permitted(
                &text::inspect::version(&previous.version_text()),
            )));
        }
    }
    if signature.is_none() {
        ctx.console.line(text::program::UNSIGNED);
    }

    ctx.console.line(&text::program::updating(&version));
    s.airfrog
        .ota_write(&signed.image, signature)
        .await
        .map_err(|e| match e {
            AirfrogError::NotPermitted if signature.is_none() => {
                Error::message(text::program::UNSIGNED_NOT_PERMITTED)
            }
            AirfrogError::NotPermitted => Error::message(text::program::older_not_permitted(
                &text::inspect::version(&previous.version_text()),
            )),
            e => s.fail(e),
        })?;
    ctx.console.line(text::program::VERIFYING);
    s.airfrog.ota_finish().await.map_err(|e| s.fail(e))?;
    ctx.console.line(&text::program::restarting(&version));
    drop(s.airfrog);

    let previous = previous.version_text();
    let Some(after) = reconnect(ctx, &s.host).await else {
        return Err(Error::message(text::program::no_response(&previous)));
    };
    let running = after
        .fw_info()
        .await
        .map_err(|e| Error::airfrog(&s.host, e))?;
    // Another image running means the new one didn't boot and the bootloader
    // returned to the previous one, which isn't confirmed.
    if running.sha256[..] != Sha256::digest(&signed.image)[..] {
        return Err(Error::message(text::program::reverted(
            &running.version_text(),
        )));
    }
    after
        .ota_confirm()
        .await
        .map_err(|e| Error::airfrog(&s.host, e))?;
    ctx.console.line(&text::program::updated(&version));
    Ok(())
}

pub(crate) async fn cmd_reboot(ctx: &mut Context<'_>) -> Result<(), Error> {
    let s = connect(ctx).await?;
    s.airfrog.restart(false).await.map_err(|e| s.fail(e))?;
    ctx.console.line(text::reboot::RESTARTING);
    Ok(())
}
