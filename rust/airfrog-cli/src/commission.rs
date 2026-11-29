// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! `airfrog commission`.

use std::path::Path;
use std::time::Duration;

use airfrog_client::{Airfrog, AirfrogError, SetWifiSta, StaReason, StaState};

use crate::args::CommissionArgs;
use crate::esp_rom::{self, Board, Image, Rom, Step};
use crate::firmware;
use crate::format::{block, verbose_line};
use crate::manifest::{FirmwareManifest, download_file, file_name, read_file};
use crate::network::{authorised_website, host_alias, wifi_password};
use crate::schema::text;
use crate::select::Session;
use crate::serial::{self, Adapter, LogBuffer};
use crate::{Context, Error};

/// How long Airfrog has to connect to the WiFi network.
const JOIN: Duration = Duration::from_secs(60);

/// How often GET_WIFI_STA is read while Airfrog connects.
const JOIN_POLL: Duration = Duration::from_secs(1);

/// The log lines displayed when the firmware doesn't answer.
const LOG_LINES: usize = 20;

/// How often the log is displayed by `--follow`.
const FOLLOW_POLL: Duration = Duration::from_millis(50);

/// A factory image's partition table, and the entries read from it.
const PARTITION_TABLE: usize = 0x8000;
const PARTITION_ENTRY: usize = 32;
const PARTITION_MAGIC: [u8; 2] = [0xAA, 0x50];
const PARTITION_TYPE_APP: u8 = 0;
const PARTITION_SUBTYPE_OTA_0: u8 = 0x10;

/// The chip ID in an ESP32 image's header.
const IMAGE_CHIP_OFFSET: usize = 12;

/// The firmware to install.
struct Firmware {
    version: String,
    flash_size: u32,
    images: Vec<Image>,
}

/// The settings that are checked and prompted for before anything is written.
struct Settings {
    /// The WiFi network's name and password.
    wifi: Option<(String, String)>,
}

pub(crate) async fn cmd_commission(
    ctx: &mut Context<'_>,
    args: &CommissionArgs,
) -> Result<(), Error> {
    if ctx.airfrog.is_some() {
        return Err(Error::message(text::select::OVER_SERIAL));
    }
    let port = serial::port(args.serial_adapter.as_deref())?;
    commission(ctx, args, &port, &mut || {
        serial::open(&port).map(|p| Box::new(p) as Box<dyn Adapter>)
    })
    .await
}

/// `commission` through the adapter `open` opens, which is called for each
/// Airfrog.
pub(crate) async fn commission(
    ctx: &mut Context<'_>,
    args: &CommissionArgs,
    port: &str,
    open: &mut dyn FnMut() -> Result<Box<dyn Adapter>, Error>,
) -> Result<(), Error> {
    check_settings(args)?;
    if let Some(password) = &args.airfrog_password {
        crate::network::check_rule(password)?;
    }
    let wifi = match &args.wifi_ssid {
        Some(ssid) => {
            let password = wifi_password(ctx, ssid, args.wifi_password.as_deref())?;
            Some((ssid.clone(), password))
        }
        None => None,
    };
    let settings = Settings { wifi };
    let mut firmware = match &args.firmware {
        Some(path) => Some(local_firmware(ctx, path, args.model).await?),
        None => None,
    };
    if !args.batch {
        return one(ctx, args, &settings, &mut firmware, port, open()?).await;
    }
    let mut failed = false;
    loop {
        let result = match open() {
            Ok(adapter) => one(ctx, args, &settings, &mut firmware, port, adapter).await,
            Err(e) => Err(e),
        };
        if let Err(e) = result {
            failed = true;
            for line in e.to_string().lines() {
                ctx.console.line(line);
            }
        }
        ctx.console.line(text::commission::NEXT_DEVICE);
        match ctx.console.read_key()? {
            None | Some('q') => break,
            Some(_) => {}
        }
    }
    if failed { Err(Error::Reported) } else { Ok(()) }
}

/// Fails for more host aliases or authorised websites than Airfrog holds, or
/// one repeated.
fn check_settings(args: &CommissionArgs) -> Result<(), Error> {
    let aliases = &args.host_alias;
    if let Some(alias) = repeated(aliases, |a| a.to_ascii_lowercase()) {
        return Err(Error::message(text::host_alias::exists(alias)));
    }
    if aliases.len() > airfrog_client::HOST_ALIASES_MAX {
        return Err(Error::message(text::host_alias::TOO_MANY));
    }
    let websites = &args.authorised_website;
    if let Some(website) = repeated(websites, Clone::clone) {
        let site = crate::network::site_name(website);
        return Err(Error::message(text::website::exists(&site)));
    }
    if websites.len() > airfrog_client::AUTHORISED_WEBSITES_MAX {
        return Err(Error::message(text::website::TOO_MANY));
    }
    Ok(())
}

/// The first of `items` whose `key` is an earlier item's.
fn repeated(items: &[String], key: impl Fn(&String) -> String) -> Option<&String> {
    let mut seen = std::collections::BTreeSet::new();
    items.iter().find(|i| !seen.insert(key(i)))
}

/// Commissions the Airfrog connected to `adapter`.
async fn one(
    ctx: &mut Context<'_>,
    args: &CommissionArgs,
    settings: &Settings,
    firmware: &mut Option<Firmware>,
    port: &str,
    mut adapter: Box<dyn Adapter>,
) -> Result<(), Error> {
    let version = install(ctx, args, firmware, port, &mut *adapter).await?;
    ctx.console.line(&text::program::restarting(&version));

    let log = LogBuffer::default();
    let airfrog = match Airfrog::serial(port, adapter, log.writer(), serial::START).await {
        Ok(airfrog) => airfrog,
        Err(AirfrogError::Timeout) => return Err(no_response(&log)),
        Err(e) => return Err(Error::airfrog(port, e)),
    };
    let s = Session {
        host: port.to_string(),
        airfrog,
    };
    ctx.manifests.check(&s.airfrog, &s.host)?;
    send_settings(ctx, args, &s).await?;
    let not_connected = match &settings.wifi {
        Some((ssid, password)) => join(ctx, &s, ssid, password).await?,
        None => None,
    };
    ctx.console.line(text::commission::SUCCEEDED);
    if let Some(line) = not_connected {
        ctx.console.line(&line);
    }
    if settings.wifi.is_none() {
        ctx.console.line(text::commission::USE_AP_MODE);
    }
    if args.follow {
        follow(ctx, s, &log).await?;
    }
    Ok(())
}

/// The failure of firmware that doesn't answer, with the end of its log.
fn no_response(log: &LogBuffer) -> Error {
    let lines = log.last(LOG_LINES);
    let mut message = text::commission::FAILED_NO_RESPONSE.to_string();
    if !lines.is_empty() {
        message += "\n";
        message += text::commission::LOG;
        for line in lines {
            message += "\n  ";
            message += &line;
        }
    }
    Error::message(message)
}

/// Installs the firmware and resets Airfrog into it.  Returns its version.
async fn install(
    ctx: &mut Context<'_>,
    args: &CommissionArgs,
    firmware: &mut Option<Firmware>,
    port: &str,
    adapter: &mut dyn Adapter,
) -> Result<String, Error> {
    let connect_failed = |e| serial::rom_error(port, serial::RomStage::Connect, e);
    let write_failed = |e| serial::rom_error(port, serial::RomStage::Write, e);
    ctx.console.line(text::commission::CONNECTING);
    let (mut rom, board) = Rom::connect(adapter, esp_rom::BAUD).map_err(connect_failed)?;
    // Airfrog's firmware runs again after a failure before anything is written.
    let checked = check(ctx, args, firmware, &board).await;
    let firmware = match checked {
        Ok(firmware) => firmware,
        Err(e) => {
            if let Err(e) = rom.run() {
                log::debug!("Resetting Airfrog: {e}");
            }
            return Err(e);
        }
    };

    ctx.console.line(text::commission::PROGRAMMING);
    let verbose = ctx.verbose;
    let console = &mut *ctx.console;
    rom.write(
        &firmware.images,
        firmware.flash_size,
        args.verify,
        &mut |step| {
            if verbose {
                console.line(&match step {
                    Step::Erase(from, to) => {
                        text::commission::erasing(&format!("{from:#010x}"), &format!("{to:#010x}"))
                    }
                    Step::Write(image) => {
                        text::commission::writing(&image.name, &format!("{:#010x}", image.offset))
                    }
                });
            }
        },
    )
    .map_err(write_failed)?;
    if args.verify {
        ctx.console.line(text::target::VERIFIED);
    }
    ctx.console.line(text::target::PROGRAMMED);
    rom.run().map_err(write_failed)?;
    Ok(firmware.version.clone())
}

/// Displays the board and checks that the model and the firmware are for it.
async fn check<'f>(
    ctx: &mut Context<'_>,
    args: &CommissionArgs,
    firmware: &'f mut Option<Firmware>,
    board: &Board,
) -> Result<&'f Firmware, Error> {
    let model = firmware::model(args.model);
    let mcu = firmware::mcu_name(board.chip);
    let psram = firmware::chip_psram(board.chip);
    if model.chip != board.chip {
        return Err(Error::message(text::commission::wrong_mcu(
            model.name, &mcu,
        )));
    }
    if psram && !board.psram {
        return Err(Error::message(text::commission::no_psram(model.name, &mcu)));
    }
    block(
        ctx.console,
        &text::inspect::name(model.name),
        &[
            (
                text::inspect::MCU,
                text::inspect::mcu_revision(&mcu, board.revision.0, board.revision.1),
            ),
            (text::inspect::FLASH, firmware::size(board.flash_size)),
            (
                text::wifi::MAC_ADDRESS,
                board.mac.map(|b| format!("{b:02X}")).join(":"),
            ),
        ],
    );
    if firmware.is_none() {
        *firmware = Some(release(ctx, args.version.as_deref(), args.model).await?);
    }
    let firmware = firmware.as_ref().expect("the firmware was read");
    if firmware.flash_size != board.flash_size {
        return Err(Error::message(text::commission::unsupported_flash(
            &firmware::size(board.flash_size),
        )));
    }
    Ok(firmware)
}

/// Checks that the image at 0x0, in `file`, is a bootloader for `model`'s
/// chip.
fn check_bootloader(data: &[u8], model: u16, file: &str) -> Result<(), Error> {
    let at = IMAGE_CHIP_OFFSET;
    if data.len() < at + 2 || data[0] != firmware::ESP_IMAGE_MAGIC {
        return Err(Error::message(text::program::invalid_file(file)));
    }
    if u16::from_le_bytes([data[at], data[at + 1]]) != firmware::model(model).chip {
        return Err(Error::message(text::program::wrong_model(file)));
    }
    Ok(())
}

/// The firmware manifest's release `version` for `model`, or its latest,
/// downloaded and checked.
async fn release(
    ctx: &mut Context<'_>,
    version: Option<&str>,
    model: u16,
) -> Result<Firmware, Error> {
    let manifest: FirmwareManifest = ctx.manifests.firmware().await?;
    let release = firmware::find_release(&manifest, version, model)?;
    let factory = release
        .factory()
        .ok_or_else(|| Error::message(text::download::manifest_invalid(&manifest.url)))?;
    ctx.console
        .line(&text::program::downloading(&release.version));
    let mut images = Vec::new();
    for f in &factory.files {
        let name = file_name(&f.file.url).to_string();
        let data = download_file(&f.file).await?;
        if f.offset == 0 {
            check_bootloader(&data, model, &name)?;
        }
        if f.file.sha256 == release.image.sha256 {
            firmware::check_image(&data, model, &name)?;
        }
        images.push(Image {
            offset: f.offset,
            name,
            data,
        });
    }
    if !images.iter().any(|i| i.offset == 0) {
        return Err(Error::message(text::download::manifest_invalid(
            &manifest.url,
        )));
    }
    esp_rom::check_images(&images, factory.flash_size)
        .map_err(|_| Error::message(text::download::manifest_invalid(&manifest.url)))?;
    Ok(Firmware {
        version: release.version.clone(),
        flash_size: factory.flash_size,
        images,
    })
}

/// A local factory image: `--firmware`.
async fn local_firmware(ctx: &mut Context<'_>, path: &Path, model: u16) -> Result<Firmware, Error> {
    let data = read_file(path)?;
    let file = path.display().to_string();
    let firmware = parse_factory(data, model, &file)?;
    if !firmware::is_signed_factory(ctx, &firmware.images[0].data).await {
        ctx.console.line(text::program::UNSIGNED);
    }
    Ok(firmware)
}

/// The firmware in a factory image, the file `file`.
fn parse_factory(data: Vec<u8>, model: u16, file: &str) -> Result<Firmware, Error> {
    let invalid = || Error::message(text::program::invalid_file(file));
    check_bootloader(&data, model, file)?;
    let mut end = 0u32;
    let mut app = None;
    let table = data.get(PARTITION_TABLE..).ok_or_else(invalid)?;
    for entry in table.as_chunks::<PARTITION_ENTRY>().0 {
        if entry[..2] != PARTITION_MAGIC {
            break;
        }
        let word = |at: usize| u32::from_le_bytes(entry[at..at + 4].try_into().unwrap());
        let (offset, size) = (word(4), word(8));
        end = end.max(offset.checked_add(size).ok_or_else(invalid)?);
        if entry[2] == PARTITION_TYPE_APP && entry[3] == PARTITION_SUBTYPE_OTA_0 {
            app = Some((offset as usize, size as usize));
        }
    }
    let (at, size) = app.ok_or_else(invalid)?;
    let app = data.get(at..).ok_or_else(invalid)?;
    let version = firmware::check_image(app, model, file)?;
    let flash_size = end.checked_next_power_of_two().ok_or_else(invalid)?;
    if app.len() > size {
        return Err(invalid());
    }
    let images = vec![Image {
        offset: 0,
        name: file.to_string(),
        data,
    }];
    esp_rom::check_images(&images, flash_size).map_err(|_| invalid())?;
    Ok(Firmware {
        version,
        flash_size,
        images,
    })
}

/// Sends the settings other than the WiFi network.
async fn send_settings(
    ctx: &mut Context<'_>,
    args: &CommissionArgs,
    s: &Session,
) -> Result<(), Error> {
    if args.wifi_power_save.is_some() || args.airfrog_recovery.is_some() {
        let mut settings = s.airfrog.settings().await.map_err(|e| s.fail(e))?;
        if let Some(on) = args.wifi_power_save {
            settings.wifi_power_save = on;
        }
        if let Some(on) = args.airfrog_recovery {
            settings.recovery = on;
        }
        s.airfrog
            .set_settings(&settings)
            .await
            .map_err(|e| s.fail(e))?;
        if args.wifi_power_save.is_some() {
            verbose_line(ctx, text::wifi::SAVED);
        }
        if args.airfrog_recovery.is_some() {
            verbose_line(ctx, text::target_settings::SAVED);
        }
    }
    for alias in &args.host_alias {
        host_alias(ctx, s, alias, true).await?;
    }
    for website in &args.authorised_website {
        authorised_website(ctx, s, website, true).await?;
    }
    if let Some(hostname) = &args.hostname {
        s.airfrog
            .set_hostname(hostname)
            .await
            .map_err(|e| s.fail(e))?;
        ctx.console.line(&text::hostname::changed(hostname));
    }
    if let Some(password) = &args.airfrog_password {
        s.airfrog
            .set_password(Some(password))
            .await
            .map_err(|e| s.fail(e))?;
        verbose_line(ctx, text::password::SET);
    }
    Ok(())
}

/// Sets the WiFi network and waits for Airfrog to connect to it.  Returns
/// the line that displays why it hasn't.
async fn join(
    ctx: &mut Context<'_>,
    s: &Session,
    ssid: &str,
    password: &str,
) -> Result<Option<String>, Error> {
    s.airfrog
        .set_wifi_sta(&SetWifiSta {
            ssid: ssid.to_string(),
            password: Some(password.to_string()),
            static_ip: None,
        })
        .await
        .map_err(|e| s.fail(e))?;
    ctx.console.line(&text::wifi::joining(ssid));
    let deadline = tokio::time::Instant::now() + JOIN;
    loop {
        tokio::time::sleep(JOIN_POLL).await;
        let sta = s.airfrog.wifi_sta().await.map_err(|e| s.fail(e))?;
        if sta.state == StaState::Connected && sta.ssid == ssid {
            return Ok(None);
        }
        if tokio::time::Instant::now() >= deadline {
            return Ok(Some(match sta.reason {
                StaReason::NetworkNotFound => text::commission::not_connected_reason(
                    ssid,
                    text::commission::NETWORK_NOT_FOUND,
                ),
                StaReason::WrongPassword => {
                    text::commission::not_connected_reason(ssid, text::commission::WRONG_PASSWORD)
                }
                _ => text::commission::not_connected(ssid),
            }));
        }
    }
}

/// Displays the log, from the reset into the firmware, until Ctrl-C.
async fn follow(ctx: &mut Context<'_>, s: Session, log: &LogBuffer) -> Result<(), Error> {
    let stop = serial::ctrl_c();
    loop {
        for line in log.take() {
            ctx.console.line(&line);
        }
        if stop.load(std::sync::atomic::Ordering::Relaxed) {
            break;
        }
        if s.airfrog.is_closed() {
            return Err(s.fail(AirfrogError::Closed(None)));
        }
        tokio::time::sleep(FOLLOW_POLL).await;
    }
    // Closing the connection adds an unfinished line to the log.
    drop(s);
    tokio::time::sleep(2 * FOLLOW_POLL).await;
    for line in log.take() {
        ctx.console.line(&line);
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_repeated_item_is_found_by_its_key() {
        let items = |n: &[&str]| n.iter().map(|s| s.to_string()).collect::<Vec<_>>();
        let lower = |s: &String| s.to_lowercase();
        assert_eq!(repeated(&items(&["a", "b", "A"]), lower).unwrap(), "A");
        assert!(repeated(&items(&["a", "b"]), lower).is_none());
    }
}
