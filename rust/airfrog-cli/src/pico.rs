// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! `airfrog pico program`.

use std::time::Duration;

use picoboot::{Picoboot, RebootType, Target};
use picoboot_nusb::UsbDevice;

use crate::args::PicoSerialAdapterArgs;
use crate::format::verbose_line;
use crate::manifest::{download_file, file_name, read_file};
use crate::schema::{self, text};
use crate::target::{chip_name, parse_uf2, sector_runs};
use crate::{Context, Error};

fn failure(e: picoboot::Error) -> Error {
    Error::message(e.to_string())
}

pub(crate) async fn cmd_program_serial_adapter(
    ctx: &mut Context<'_>,
    args: &PicoSerialAdapterArgs,
) -> Result<(), Error> {
    if ctx.airfrog.is_some() || ctx.airfrog_password.is_some() {
        return Err(Error::message(text::select::OVER_USB));
    }
    let mut found = UsbDevice::list(Some(&[Target::Rp2040, Target::Rp2350]))
        .await
        .map_err(failure)?;
    let info = match found.len() {
        0 => return Err(Error::message(text::pico::NOT_FOUND)),
        1 => found.remove(0),
        _ => return Err(Error::message(text::pico::MULTIPLE)),
    };
    let serial = info.serial_number().unwrap_or_default().to_string();
    let mut picoboot =
        Picoboot::new(UsbDevice::new(info).await.map_err(failure)?).map_err(failure)?;
    let chip = picoboot.target().clone();

    let (file, name) = match &args.firmware {
        Some(path) => (read_file(path)?, path.display().to_string()),
        None => {
            let manifest = ctx.manifests.support_firmware().await?;
            let release = manifest
                .release(schema::recovery::PICO_FIRMWARE, None)
                .ok_or_else(|| Error::message(text::pico::NO_FIRMWARE))?;
            verbose_line(ctx, &text::pico::downloading(&release.version));
            let file = download_file(&release.image).await?;
            (file, file_name(&release.image.url).to_string())
        }
    };
    let runs = flash_runs(&file, &chip, &name)?;

    let question = text::pico::confirm(chip_name(&chip), &serial);
    if !ctx.console.confirm(&question)? {
        ctx.console.line(text::prompt::ABORTED);
        return Ok(());
    }
    ctx.console.line(text::commission::PROGRAMMING);
    for (address, data) in &runs {
        picoboot
            .flash_erase_and_write(*address, data)
            .await
            .map_err(failure)?;
    }
    picoboot
        .reboot(RebootType::Normal, Duration::from_millis(10))
        .await
        .map_err(failure)?;
    ctx.console.line(text::target::PROGRAMMED);
    Ok(())
}

/// The runs of whole sectors the UF2 file `file`, whose name is `name`, writes
/// to `chip`'s flash.  Blocks for another chip are left out.
pub(crate) fn flash_runs(
    file: &[u8],
    chip: &Target,
    name: &str,
) -> Result<Vec<(u32, Vec<u8>)>, Error> {
    let invalid = || Error::message(text::target::invalid_uf2(name));
    let uf2 = parse_uf2(file, Some(chip)).ok_or_else(invalid)?;
    if uf2.outside_flash(chip).is_some() {
        return Err(invalid());
    }
    Ok(sector_runs(&uf2.bytes, chip.flash_sector_size()))
}
