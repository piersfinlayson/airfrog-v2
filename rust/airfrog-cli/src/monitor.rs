// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! `airfrog monitor log`.

use std::io::Write;
use std::sync::atomic::Ordering;
use std::time::Duration;

use crate::args::MonitorLogArgs;
use crate::esp_rom::Port;
use crate::schema::text;
use crate::serial;
use crate::{Context, Error};

/// How long each read of the port waits.
const READ: Duration = Duration::from_millis(100);

pub(crate) async fn cmd_log(ctx: &mut Context<'_>, args: &MonitorLogArgs) -> Result<(), Error> {
    serial::refuse_network(ctx)?;
    let name = serial::port(args.serial_adapter.as_deref())?;
    let mut port = serial::open(&name)?;
    let mut output = match &args.output {
        Some(path) => Some((
            std::fs::File::create(path).map_err(|e| not_written(path, &e))?,
            path,
        )),
        None => None,
    };
    let stop = serial::ctrl_c();
    let mut buf = [0; 4096];
    while !stop.load(Ordering::Relaxed) {
        let n = Port::read(&mut port, &mut buf, READ).map_err(|e| serial::failed(&name, &e))?;
        if n == 0 {
            continue;
        }
        ctx.console.text(&String::from_utf8_lossy(&buf[..n]));
        if let Some((file, path)) = &mut output {
            file.write_all(&buf[..n])
                .map_err(|e| not_written(path, &e))?;
        }
    }
    Ok(())
}

pub(crate) fn not_written(path: &std::path::Path, e: &std::io::Error) -> Error {
    Error::message(text::download::not_written(
        &path.display().to_string(),
        &e.to_string(),
    ))
}
