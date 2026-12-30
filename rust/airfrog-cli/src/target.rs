// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! `airfrog target`, `target-settings` and `target-board`.

use std::collections::{BTreeMap, BTreeSet};
use std::time::Duration;

use airfrog_client::{Airfrog, AirfrogError, Board, Operation, Service, TargetInfo};
use picoboot::{Picoboot, RebootType};
use picoboot_airfrog::AirfrogTarget;

use crate::args::{
    TargetPeekArgs, TargetPokeArgs, TargetProgramArgs, TargetResetArgs, TargetSettingsUpdateArgs,
};
use crate::format::{block, joined, verbose_line};
use crate::manifest::read_file;
use crate::schema::{self, text};
use crate::select::{Session, connect};
use crate::{Context, Error};

/// How long Airfrog may take to find the target's bootloader after a reboot.
const BOOTLOADER_WAIT: Duration = Duration::from_secs(15);

/// How long Airfrog may take to identify the target.
const IDENTIFY_WAIT: Duration = Duration::from_secs(15);

/// How long Airfrog may take to respond to CLAIM.
const CLAIM_TIMEOUT: Duration = Duration::from_secs(5);

/// The longest a SWD_MEMORY TARGET_CMD may take.
const MEMORY_TIMEOUT: Duration = Duration::from_secs(10);

/// The target's MCU from its TARGETID.
fn target_mcu(targetid: u32) -> String {
    if targetid == 0 {
        return text::target_inspect::UNKNOWN_MCU.to_string();
    }
    let designer = (targetid >> 1 & 0x7FF) as u16;
    let part = (targetid >> 12 & 0xFFFF) as u16;
    schema::TARGET_MCUS
        .iter()
        .find(|m| m.1 == designer && m.2.contains(&part))
        .map(|m| m.0.to_string())
        .unwrap_or_else(|| text::target_inspect::mcu_id(&format!("{targetid:08x}")))
}

pub(crate) async fn cmd_inspect(ctx: &mut Context<'_>) -> Result<(), Error> {
    use text::target_inspect as t;
    let s = connect(ctx).await?;
    let target = s
        .airfrog
        .wait_for_target(IDENTIFY_WAIT, TargetInfo::identified)
        .await
        .map_err(|e| s.fail(e))?
        .ok_or_else(|| Error::message(t::IDENTIFYING))?;
    let responded = target.swd & airfrog_client::SWD_RESPONDED != 0;
    let found = target.firmware.0 != 0;
    if !responded && !found {
        return Err(Error::message(t::NO_RESPONSE));
    }
    let mcu = if responded {
        target_mcu(target.targetid)
    } else {
        t::MCU_NO_RESPONSE.to_string()
    };
    let firmware = if found {
        let name = schema::FIRMWARE
            .iter()
            .find(|f| f.1 == target.firmware.0)
            .map(|f| f.2.to_string())
            .unwrap_or_else(|| t::unknown_firmware(target.firmware.0));
        t::firmware_state(
            &name,
            if target.running() {
                schema::RUNNING
            } else {
                schema::STOPPED
            },
        )
    } else {
        t::NOT_FOUND.to_string()
    };
    let mut rows = vec![(t::MCU, mcu), (t::FIRMWARE, firmware)];
    let board = s.airfrog.pin_map_board().await.map_err(|e| s.fail(e))?;
    if board != 0 {
        let boards = s.airfrog.boards().await.map_err(|e| s.fail(e))?;
        if let Some(board) = boards.iter().find(|b| b.id == board) {
            rows.push((t::BOARD, board_text(board)));
        }
    }
    block(ctx.console, t::TITLE, &rows);
    Ok(())
}

pub(crate) async fn cmd_reset(ctx: &mut Context<'_>, args: &TargetResetArgs) -> Result<(), Error> {
    let s = connect(ctx).await?;
    let target = s.airfrog.target();
    let (operation, unavailable) = if args.bootloader {
        (Operation::RESET_RESET_BOOT, text::target::NO_BOOT)
    } else {
        (Operation::RESET_RESET, text::target::NO_RESET)
    };
    if !target.supports(Service::RESET, operation) {
        return Err(Error::message(unavailable));
    }
    ctx.console.line(text::target::RESETTING);
    let result = if args.bootloader {
        s.airfrog.reset_boot().await
    } else {
        s.airfrog.reset().await
    };
    result.map_err(|e| s.fail(e))?;
    ctx.console.line(if args.bootloader {
        text::target::RESET_BOOTLOADER
    } else {
        text::target::RESET
    });
    Ok(())
}

/// The access width for `address` and `length`: 4 where both allow it,
/// otherwise 2, otherwise 1.
fn width(address: u32, length: u32) -> u32 {
    [4, 2, 1]
        .into_iter()
        .find(|&w| address.is_multiple_of(w) && length.is_multiple_of(w))
        .unwrap_or(1)
}

pub(crate) async fn cmd_peek(ctx: &mut Context<'_>, args: &TargetPeekArgs) -> Result<(), Error> {
    let width = args
        .width
        .unwrap_or_else(|| width(args.address, args.length));
    if !args.address.is_multiple_of(width) || !args.length.is_multiple_of(width) {
        return Err(Error::message(text::target::invalid_width(width)));
    }
    if u64::from(args.address) + u64::from(args.length) > 1 << 32 {
        return Err(Error::message(text::target::RANGE));
    }
    let s = connect(ctx).await?;
    let target = s.airfrog.target();
    if !target.supports(Service::SWD_MEMORY, Operation::SWD_MEMORY_READ) {
        return Err(Error::message(text::target::NOT_READABLE));
    }
    let non_secure = non_secure(&target);
    let max = s.airfrog.max_transfer() / width * width;
    let mut data = Vec::with_capacity(args.length as usize);
    s.airfrog
        .claim(MEMORY_TIMEOUT)
        .await
        .map_err(|e| s.fail(e))?;
    let mut address = args.address;
    let end = u64::from(args.address) + u64::from(args.length);
    let result = async {
        while u64::from(address) < end {
            let length = max.min((end - u64::from(address)) as u32);
            let mut fields = address.to_le_bytes().to_vec();
            fields.extend_from_slice(&length.to_le_bytes());
            fields.extend_from_slice(&(width as u16).to_le_bytes());
            fields.extend_from_slice(&u16::from(non_secure).to_le_bytes());
            let part = s
                .airfrog
                .target_cmd(
                    Service::SWD_MEMORY,
                    Operation::SWD_MEMORY_READ,
                    &fields,
                    MEMORY_TIMEOUT,
                )
                .await?;
            data.extend_from_slice(&part);
            address += length;
        }
        Ok(())
    }
    .await;
    s.airfrog.release();
    match result {
        Ok(()) => {}
        Err(AirfrogError::MemoryFault) => {
            return Err(Error::message(text::target::NOT_READABLE_AT));
        }
        Err(e) => return Err(s.fail(e)),
    }
    match &args.output {
        Some(path) => std::fs::write(path, &data).map_err(|e| {
            Error::message(text::download::file(
                &path.display().to_string(),
                &e.to_string(),
            ))
        })?,
        None => hex_dump(ctx, args.address, &data),
    }
    Ok(())
}

/// Whether memory accesses are Non-secure: TARGET's swd has Secure state
/// without Secure access.
fn non_secure(target: &TargetInfo) -> bool {
    use airfrog_client::{SWD_SECURE_ACCESS, SWD_SECURE_STATE};
    target.swd & SWD_SECURE_STATE != 0 && target.swd & SWD_SECURE_ACCESS == 0
}

pub(crate) async fn cmd_poke(ctx: &mut Context<'_>, args: &TargetPokeArgs) -> Result<(), Error> {
    let data = match (&args.data, &args.file) {
        (Some(data), _) => data.0.clone(),
        (None, Some(path)) => read_file(path)?,
        (None, None) => unreachable!("clap requires --data or --file"),
    };
    if data.is_empty() {
        return Err(Error::message(text::target::NO_DATA));
    }
    let length = u32::try_from(data.len()).unwrap_or(u32::MAX);
    let width = args.width.unwrap_or_else(|| width(args.address, length));
    if !args.address.is_multiple_of(width) || !length.is_multiple_of(width) {
        return Err(Error::message(text::target::invalid_width(width)));
    }
    if u64::from(args.address) + data.len() as u64 > 1 << 32 {
        return Err(Error::message(text::target::RANGE));
    }
    let s = connect(ctx).await?;
    let target = s.airfrog.target();
    if !target.supports(Service::SWD_MEMORY, Operation::SWD_MEMORY_WRITE) {
        return Err(Error::message(text::target::NOT_WRITABLE));
    }
    let non_secure = non_secure(&target);
    let max = (s.airfrog.max_transfer() / width * width) as usize;
    s.airfrog
        .claim(MEMORY_TIMEOUT)
        .await
        .map_err(|e| s.fail(e))?;
    let result = async {
        let mut address = args.address;
        for part in data.chunks(max) {
            let mut fields = address.to_le_bytes().to_vec();
            fields.extend_from_slice(&(width as u16).to_le_bytes());
            fields.extend_from_slice(&u16::from(non_secure).to_le_bytes());
            fields.extend_from_slice(part);
            s.airfrog
                .target_cmd(
                    Service::SWD_MEMORY,
                    Operation::SWD_MEMORY_WRITE,
                    &fields,
                    MEMORY_TIMEOUT,
                )
                .await?;
            address = address.wrapping_add(part.len() as u32);
        }
        Ok(())
    }
    .await;
    s.airfrog.release();
    match result {
        Ok(()) => {}
        Err(AirfrogError::MemoryFault) => {
            return Err(Error::message(text::target::NOT_WRITABLE_AT));
        }
        Err(e) => return Err(s.fail(e)),
    }
    verbose_line(
        ctx,
        &text::target::wrote(data.len(), &format!("0x{:08x}", args.address)),
    );
    Ok(())
}

/// Displays `data` read from `address` as `onerom`'s peek does: 16 bytes a
/// row in groups of 4, then the bytes as ASCII.
fn hex_dump(ctx: &mut Context<'_>, address: u32, data: &[u8]) {
    let max = u64::from(address) + data.len() as u64;
    let nibbles = ((64 - max.leading_zeros()).div_ceil(4)).max(4) as usize;
    for (i, row) in data.chunks(16).enumerate() {
        let mut line = format!("0x{:0nibbles$x}  ", address as usize + i * 16);
        for (g, group) in row.chunks(4).enumerate() {
            for b in group {
                line += &format!("{b:02x} ");
            }
            line += &"   ".repeat(4 - group.len());
            if g < 3 {
                line.push(' ');
            }
        }
        line += " |";
        line.extend(row.iter().map(|&b| {
            if b.is_ascii_graphic() || b == b' ' {
                b as char
            } else {
                '.'
            }
        }));
        line.push('|');
        ctx.console.line(&line);
    }
}

/// UF2's block magic numbers and the flag of a block not for main flash.
const UF2_MAGIC: [u32; 2] = [0x0A32_4655, 0x9E5D_5157];
const UF2_MAGIC_END: u32 = 0x0AB1_6F30;
const UF2_NOT_MAIN_FLASH: u32 = 0x0000_0001;
const UF2_FAMILY_ID_PRESENT: u32 = 0x0000_2000;
/// The family of a block that isn't for one MCU, for example picotool's block
/// for the RP2350's erratum E10 at 0x10FFFF00, which isn't written.
const UF2_FAMILY_ABSOLUTE: u32 = 0xE48B_FF57;
const UF2_FAMILY_RP2040: u32 = 0xE48B_FF56;
/// The RP2350's ARM secure, RISC-V and ARM non-secure families.
const UF2_FAMILIES_RP2350: [u32; 3] = [0xE48B_FF59, 0xE48B_FF5A, 0xE48B_FF5B];
const UF2_BLOCK: usize = 512;
const UF2_DATA: usize = 32;
const UF2_DATA_MAX: usize = 476;

/// A UF2 file's flash bytes by address and the family IDs of the blocks
/// that contain them.
pub(crate) struct Uf2 {
    pub(crate) bytes: BTreeMap<u32, u8>,
    pub(crate) families: BTreeSet<u32>,
    /// Each block's first and last address, in file order.
    spans: Vec<(u32, u32)>,
}

impl Uf2 {
    /// The chip a family ID is for: the RP2040 or the RP2350, otherwise
    /// `None`. A block without a family ID, and one of the absolute or data
    /// families, is for any chip.
    fn chip(family: u32) -> Option<picoboot::Target> {
        if family == UF2_FAMILY_RP2040 {
            Some(picoboot::Target::Rp2040)
        } else if UF2_FAMILIES_RP2350.contains(&family) {
            Some(picoboot::Target::Rp2350)
        } else {
            None
        }
    }

    /// The first address in the file outside `chip`'s flash.
    pub(crate) fn outside_flash(&self, chip: &picoboot::Target) -> Option<u32> {
        let end = match chip {
            picoboot::Target::Rp2040 => 0x1100_0000,
            _ => 0x1200_0000,
        };
        self.first_outside(picoboot::FLASH_START, end)
    }

    /// The first address in the file below `start` or from `end`.
    fn first_outside(&self, start: u32, end: u32) -> Option<u32> {
        self.spans.iter().find_map(|&(first, last)| {
            if first < start {
                Some(first)
            } else if last >= end {
                Some(first.max(end))
            } else {
                None
            }
        })
    }

    /// The first chip in the file other than `target`, as the chip's name.
    fn other_chip(&self, target: &picoboot::Target) -> Option<&'static str> {
        self.families
            .iter()
            .filter_map(|&f| Self::chip(f))
            .find(|chip| chip != target)
            .map(|chip| chip_name(&chip))
    }
}

/// The name of an RP2040 or RP2350 `target`.
pub(crate) fn chip_name(target: &picoboot::Target) -> &'static str {
    match target {
        picoboot::Target::Rp2040 => "RP2040",
        _ => "RP2350",
    }
}

/// The flash bytes in a UF2 file by address, or `None` for a file that
/// isn't UF2.  With `only`, the blocks for another chip are left out.
pub(crate) fn parse_uf2(file: &[u8], only: Option<&picoboot::Target>) -> Option<Uf2> {
    if file.is_empty() || !file.len().is_multiple_of(UF2_BLOCK) {
        return None;
    }
    let mut bytes = BTreeMap::new();
    let mut families = BTreeSet::new();
    let mut spans = Vec::new();
    for block in file.chunks(UF2_BLOCK) {
        let word = |i: usize| u32::from_le_bytes(block[i * 4..i * 4 + 4].try_into().unwrap());
        if word(0) != UF2_MAGIC[0]
            || word(1) != UF2_MAGIC[1]
            || u32::from_le_bytes(block[UF2_BLOCK - 4..].try_into().unwrap()) != UF2_MAGIC_END
        {
            return None;
        }
        let flags = word(2);
        if flags & UF2_NOT_MAIN_FLASH != 0
            || (flags & UF2_FAMILY_ID_PRESENT != 0 && word(7) == UF2_FAMILY_ABSOLUTE)
        {
            continue;
        }
        let other = (flags & UF2_FAMILY_ID_PRESENT != 0)
            .then(|| Uf2::chip(word(7)))
            .flatten()
            .is_some_and(|chip| only.is_some_and(|only| chip != *only));
        if other {
            continue;
        }
        let (address, size) = (word(3), word(4) as usize);
        if size > UF2_DATA_MAX {
            return None;
        }
        spans.push((address, address.checked_add(size.max(1) as u32 - 1)?));
        if flags & UF2_FAMILY_ID_PRESENT != 0 {
            families.insert(word(7));
        }
        for (i, b) in block[UF2_DATA..UF2_DATA + size].iter().enumerate() {
            bytes.insert(address.checked_add(i as u32)?, *b);
        }
    }
    (!bytes.is_empty()).then_some(Uf2 {
        bytes,
        families,
        spans,
    })
}

/// `bytes` as runs of whole sectors: each run's start and data, with bytes
/// the UF2 file doesn't set left erased.
pub(crate) fn sector_runs(bytes: &BTreeMap<u32, u8>, sector: u32) -> Vec<(u32, Vec<u8>)> {
    let mut runs: Vec<(u32, Vec<u8>)> = Vec::new();
    let sectors: std::collections::BTreeSet<u32> = bytes.keys().map(|a| a - a % sector).collect();
    for start in sectors {
        let mut data = vec![0xFF; sector as usize];
        for (a, b) in bytes.range(start..start + sector) {
            data[(a - start) as usize] = *b;
        }
        match runs.last_mut() {
            Some((s, d)) if *s + d.len() as u32 == start => d.extend(data),
            _ => runs.push((start, data)),
        }
    }
    runs
}

/// The PICOBOOT services that reach a target's bootloader.
const BOOTLOADERS: [Service; 2] = [Service::PICOBOOT_RP2350_SWD, Service::PICOBOOT_RP2040_SWD];

/// The bootloader's PICOBOOT service that `target` lists.
fn bootloader_service(target: &TargetInfo) -> Option<Service> {
    BOOTLOADERS
        .into_iter()
        .find(|&b| target.identified() && target.offers(b))
}

/// How the target's bootloader is reached.
enum Route {
    /// TARGET lists the bootloader's PICOBOOT service.
    Listed(Service),
    /// RESET's reset into the bootloader.
    Reset,
    /// REBOOT2 into BOOTSEL on this PICOBOOT service.
    Reboot2(Service),
}

/// `None` where `target`'s bootloader can't be reached.
fn route(target: &TargetInfo) -> Option<Route> {
    if let Some(service) = bootloader_service(target) {
        Some(Route::Listed(service))
    } else if target.supports(Service::RESET, Operation::RESET_RESET_BOOT) {
        Some(Route::Reset)
    } else {
        Service::PICOBOOT
            .into_iter()
            .find(|&p| target.offers(p))
            .map(Route::Reboot2)
    }
}

/// The bootloader's PICOBOOT service, after getting the target into its
/// bootloader where TARGET doesn't list it. `None` where that isn't
/// possible.
async fn bootloader(s: &Session) -> Result<Option<Service>, Error> {
    match route(&s.airfrog.target()) {
        None => return Ok(None),
        Some(Route::Listed(service)) => return Ok(Some(service)),
        Some(Route::Reset) => s.airfrog.reset_boot().await.map_err(|e| s.fail(e))?,
        Some(Route::Reboot2(service)) => {
            let transport = AirfrogTarget::with_service(&s.airfrog, service)
                .map_err(|e| Error::message(e.to_string()))?;
            // REBOOT2 is the RP2350's PICOBOOT command.
            let mut picoboot = Picoboot::with_target(transport, picoboot::Target::Rp2350);
            let bootsel = RebootType::Bootsel {
                disable_msd: false,
                disable_picoboot: false,
            };
            picoboot
                .reboot(bootsel, Duration::from_millis(10))
                .await
                .map_err(|e| Error::message(e.to_string()))?;
        }
    }
    let target = s
        .airfrog
        .wait_for_target(BOOTLOADER_WAIT, |t| bootloader_service(t).is_some())
        .await
        .map_err(|e| s.fail(e))?;
    match target.as_ref().and_then(bootloader_service) {
        Some(service) => Ok(Some(service)),
        None => Err(Error::message(text::target::NOT_RETURNED)),
    }
}

pub(crate) async fn cmd_program(
    ctx: &mut Context<'_>,
    args: &TargetProgramArgs,
) -> Result<(), Error> {
    let file = read_file(&args.firmware)?;
    let uf2 = parse_uf2(&file, None).ok_or_else(|| {
        Error::message(text::target::invalid_uf2(
            &args.firmware.display().to_string(),
        ))
    })?;
    let s = connect(ctx).await?;
    program_claimed(ctx, &s, args, &uf2).await
}

/// Claims the target, programs it and releases it.  A target that can't be
/// programmed isn't claimed.
pub(crate) async fn program_claimed(
    ctx: &mut Context<'_>,
    s: &Session,
    args: &TargetProgramArgs,
    uf2: &Uf2,
) -> Result<(), Error> {
    if route(&s.airfrog.target()).is_none() {
        return Err(Error::message(text::target::NOT_PROGRAMMABLE));
    }
    // Held across the reboots, so no other client can claim the target.
    s.airfrog
        .claim(CLAIM_TIMEOUT)
        .await
        .map_err(|e| s.fail(e))?;
    let result = program(ctx, s, args, uf2).await;
    s.airfrog.release();
    result
}

/// `target program`'s steps, with the target claimed.
async fn program(
    ctx: &mut Context<'_>,
    s: &Session,
    args: &TargetProgramArgs,
    uf2: &Uf2,
) -> Result<(), Error> {
    let Some(service) = bootloader(s).await? else {
        return Err(Error::message(text::target::NOT_PROGRAMMABLE));
    };
    let picoboot_error = |e: picoboot::Error| Error::message(e.to_string());
    let transport = AirfrogTarget::with_service(&s.airfrog, service).map_err(picoboot_error)?;
    let mut picoboot = Picoboot::new(transport).map_err(picoboot_error)?;
    if let Some(chip) = uf2.other_chip(picoboot.target()) {
        return Err(Error::message(text::target::uf2_wrong_chip(
            chip,
            chip_name(picoboot.target()),
        )));
    }
    if let Some(address) = uf2.outside_flash(picoboot.target()) {
        return Err(Error::message(text::target::uf2_outside_flash(
            &format!("{address:#010x}"),
            chip_name(picoboot.target()),
        )));
    }
    let runs = sector_runs(&uf2.bytes, picoboot.target().flash_sector_size());

    ctx.console.line(text::target::PROGRAMMING);
    for (address, data) in &runs {
        picoboot
            .flash_erase_and_write(*address, data)
            .await
            .map_err(picoboot_error)?;
    }
    if args.verify {
        for (address, data) in &runs {
            let read = picoboot
                .flash_read(*address, data.len() as u32)
                .await
                .map_err(picoboot_error)?;
            if let Some(i) = read.iter().zip(data).position(|(r, d)| r != d) {
                let offset = address + i as u32 - picoboot::FLASH_START;
                return Err(Error::message(text::target::verify_failed(
                    &format!("{offset:#010x}"),
                    &format!("{:#04x}", data[i]),
                    &format!("{:#04x}", read[i]),
                )));
            }
        }
        ctx.console.line(text::target::VERIFIED);
    }
    if args.bootloader {
        reboot_bootloader(&s.airfrog, &mut picoboot).await?;
    } else if !args.no_reboot {
        picoboot
            .reboot(RebootType::Normal, Duration::from_millis(10))
            .await
            .map_err(picoboot_error)?;
    }
    ctx.console.line(text::target::PROGRAMMED);
    Ok(())
}

/// Reboots the target into its bootloader: REBOOT2 on an RP2350, otherwise
/// Airfrog's reset into the bootloader.
async fn reboot_bootloader(airfrog: &Airfrog, picoboot: &mut Picoboot) -> Result<(), Error> {
    if *picoboot.target() == picoboot::Target::Rp2350 {
        let bootsel = RebootType::Bootsel {
            disable_msd: false,
            disable_picoboot: false,
        };
        return picoboot
            .reboot(bootsel, Duration::from_millis(10))
            .await
            .map_err(|e| Error::message(e.to_string()));
    }
    if !airfrog
        .target()
        .supports(Service::RESET, Operation::RESET_RESET_BOOT)
    {
        return Err(Error::message(text::target::NO_BOOT));
    }
    airfrog
        .reset_boot()
        .await
        .map_err(|e| Error::airfrog(airfrog.host(), e))
}

/// A board as the target settings display it: the target, then the board
/// within it.
fn board_text(board: &Board) -> String {
    if board.name.is_empty() {
        board.target.clone()
    } else {
        text::target_settings::board(&board.target, &board.name)
    }
}

fn board_by_id(boards: &[Board], id: u32) -> String {
    boards
        .iter()
        .find(|b| b.id == id)
        .map(board_text)
        .unwrap_or_else(|| text::target_settings::unknown_board(&format!("{id:X}")))
}

pub(crate) async fn cmd_settings_inspect(ctx: &mut Context<'_>) -> Result<(), Error> {
    let s = connect(ctx).await?;
    let settings = s.airfrog.settings().await.map_err(|e| s.fail(e))?;
    let boards = s.airfrog.boards().await.map_err(|e| s.fail(e))?;
    use text::target_settings as t;
    let board = if settings.board == 0 {
        match s.airfrog.pin_map_board().await.map_err(|e| s.fail(e))? {
            0 => t::AUTOMATIC.to_string(),
            id => t::automatic_with(&board_by_id(&boards, id)),
        }
    } else {
        board_by_id(&boards, settings.board)
    };
    let boot_window = if settings.boot_window_ms == airfrog_client::BOOT_WINDOW_AUTOMATIC {
        t::automatic_with(&t::ms(settings.boot_window_auto_ms))
    } else {
        t::ms(settings.boot_window_ms)
    };
    let recovery = if settings.recovery {
        t::ENABLED
    } else {
        t::DISABLED
    };
    block(
        ctx.console,
        t::TITLE,
        &[
            (t::BOARD_TYPE, board),
            (t::BOOT_WINDOW, boot_window),
            (t::CHECK_INTERVAL, t::ms(settings.change_check_ms)),
            (t::RECOVERY, recovery.to_string()),
        ],
    );
    Ok(())
}

/// The ID of the board `name` identifies: its board name, or the target for
/// a target with one board, or both, ignoring case.  0 for `automatic`.
pub(crate) fn board_id(boards: &[Board], name: &str, cli: &str) -> Result<u32, Error> {
    let wanted = name.trim();
    if wanted.eq_ignore_ascii_case(text::target_settings::AUTOMATIC) {
        return Ok(0);
    }
    let matches: Vec<&Board> = boards
        .iter()
        .filter(|b| {
            let short = if b.name.is_empty() {
                &b.target
            } else {
                &b.name
            };
            short.eq_ignore_ascii_case(wanted) || board_text(b).eq_ignore_ascii_case(wanted)
        })
        .collect();
    match matches.as_slice() {
        [one] => Ok(one.id),
        [] => Err(Error::message(text::target_settings::board_not_found(
            cli, wanted,
        ))),
        many => {
            let names: Vec<String> = many.iter().map(|b| board_text(b)).collect();
            Err(Error::message(text::target_settings::ambiguous_board(
                wanted,
                &joined(&names),
            )))
        }
    }
}

pub(crate) async fn cmd_settings_update(
    ctx: &mut Context<'_>,
    args: &TargetSettingsUpdateArgs,
) -> Result<(), Error> {
    let s = connect(ctx).await?;
    let mut settings = s.airfrog.settings().await.map_err(|e| s.fail(e))?;
    if let Some(name) = &args.board_type {
        let boards = s.airfrog.boards().await.map_err(|e| s.fail(e))?;
        settings.board = board_id(&boards, name, ctx.cli)?;
    }
    if let Some(ms) = args.boot_window {
        settings.boot_window_ms = ms;
    }
    if let Some(ms) = args.check_interval {
        settings.change_check_ms = ms;
    }
    if let Some(on) = args.airfrog_recovery {
        settings.recovery = on;
    }
    s.airfrog
        .set_settings(&settings)
        .await
        .map_err(|e| match e {
            airfrog_client::AirfrogError::NotPermitted => {
                Error::message(text::target_settings::RECOVERY_NOT_PERMITTED)
            }
            e => s.fail(e),
        })?;
    verbose_line(ctx, text::target_settings::SAVED);
    Ok(())
}

pub(crate) async fn cmd_board_list(ctx: &mut Context<'_>) -> Result<(), Error> {
    let s = connect(ctx).await?;
    let boards = s.airfrog.boards().await.map_err(|e| s.fail(e))?;
    let mut targets: Vec<(String, Vec<String>)> = Vec::new();
    for b in boards {
        match targets.iter_mut().find(|(t, _)| *t == b.target) {
            Some((_, names)) => names.push(b.name),
            None => targets.push((b.target, vec![b.name])),
        }
    }
    for (target, names) in targets {
        ctx.console.line(&target);
        let names: Vec<String> = names.into_iter().filter(|n| !n.is_empty()).collect();
        if !names.is_empty() {
            ctx.console
                .line(&text::target_settings::board_names(&joined(&names)));
        }
    }
    Ok(())
}
