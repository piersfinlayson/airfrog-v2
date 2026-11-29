// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! `airfrog led`.

use airfrog_client::{AirfrogError, RgbFlags, StatusLedMode};

use crate::args::{LedRgbArgs, LedStatusCommand, LedUpdateArgs};
use crate::format::{block, verbose_line};
use crate::schema::text::led as t;
use crate::select::connect;
use crate::{Context, Error};

/// Colours as #RRGGBB separated by spaces.
fn colours(colours: &[[u8; 3]]) -> String {
    colours
        .iter()
        .map(|[r, g, b]| format!("#{r:02X}{g:02X}{b:02X}"))
        .collect::<Vec<_>>()
        .join(" ")
}

pub(crate) async fn cmd_inspect(ctx: &mut Context<'_>) -> Result<(), Error> {
    let s = connect(ctx).await?;
    let mode = s.airfrog.status_led().await.map_err(|e| s.fail(e))?;
    let settings = s.airfrog.settings().await.map_err(|e| s.fail(e))?;
    let rgb = s.airfrog.rgb().await.map_err(|e| s.fail(e))?;
    let setting = if settings.status_led_disabled {
        t::DISABLED
    } else {
        t::ENABLED
    };
    let mode = match mode {
        StatusLedMode::AUTO => t::AUTO.to_string(),
        StatusLedMode::OFF => t::OFF.to_string(),
        StatusLedMode::ON => t::ON.to_string(),
        StatusLedMode(other) => other.to_string(),
    };
    block(
        ctx.console,
        t::STATUS_TITLE,
        &[(t::SETTING, setting.to_string()), (t::OVERRIDE, mode)],
    );
    block(
        ctx.console,
        t::RGB_TITLE,
        &[
            (t::CURRENT, colours(&rgb.colours)),
            (t::BOOT, colours(&rgb.boot_colours)),
        ],
    );
    Ok(())
}

pub(crate) async fn cmd_update(ctx: &mut Context<'_>, args: &LedUpdateArgs) -> Result<(), Error> {
    let s = connect(ctx).await?;
    let mut settings = s.airfrog.settings().await.map_err(|e| s.fail(e))?;
    if let Some(disabled) = args.status_led_disabled {
        settings.status_led_disabled = disabled;
    }
    s.airfrog
        .set_settings(&settings)
        .await
        .map_err(|e| s.fail(e))?;
    verbose_line(ctx, t::SAVED);
    Ok(())
}

pub(crate) async fn cmd_status(
    ctx: &mut Context<'_>,
    command: &LedStatusCommand,
) -> Result<(), Error> {
    let (mode, line) = match command {
        LedStatusCommand::Auto(_) => (StatusLedMode::AUTO, t::OVERRIDE_CLEARED),
        LedStatusCommand::Off(_) => (StatusLedMode::OFF, t::OVERRIDE_SET),
        LedStatusCommand::On(_) => (StatusLedMode::ON, t::OVERRIDE_SET),
    };
    let s = connect(ctx).await?;
    s.airfrog
        .set_status_led(mode)
        .await
        .map_err(|e| s.fail(e))?;
    verbose_line(ctx, line);
    Ok(())
}

pub(crate) async fn cmd_rgb(ctx: &mut Context<'_>, args: &LedRgbArgs) -> Result<(), Error> {
    let flags = RgbFlags {
        current: args.current || !args.boot,
        boot: args.boot,
    };
    let s = connect(ctx).await?;
    match s.airfrog.set_rgb(flags, &args.colour).await {
        Ok(()) => {}
        Err(AirfrogError::NoSpace) => return Err(Error::message(t::NO_SPACE)),
        Err(e @ AirfrogError::OutOfRange) => {
            let max = s.airfrog.rgb().await.map_err(|e| s.fail(e))?.max_count;
            if args.colour.len() > usize::from(max) {
                return Err(Error::message(t::too_many(max)));
            }
            return Err(s.fail(e));
        }
        Err(e) => return Err(s.fail(e)),
    }
    if flags.current {
        verbose_line(ctx, t::CURRENT_SET);
    }
    if flags.boot {
        verbose_line(ctx, t::BOOT_SAVED);
    }
    Ok(())
}

pub(crate) async fn cmd_locate(ctx: &mut Context<'_>) -> Result<(), Error> {
    let s = connect(ctx).await?;
    s.airfrog.locate().await.map_err(|e| s.fail(e))?;
    verbose_line(ctx, t::LOCATING);
    Ok(())
}
