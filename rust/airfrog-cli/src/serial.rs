// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! The USB serial adapter connected to Airfrog.

use std::io;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex, MutexGuard};
use std::time::Duration;

use airfrog_client::{Airfrog, LogLine, SerialPort};
use serialport::SerialPortType;

use crate::esp_rom::{self, Port, Serial};
use crate::schema::text;
use crate::select::Session;
use crate::{Context, Error};

/// How long Airfrog has to answer HELLO, which includes starting its firmware.
pub(crate) const START: Duration = Duration::from_secs(20);

/// A serial port to Airfrog: the ROM loader's and the firmware's.
pub(crate) trait Adapter: Port + SerialPort {}

impl<T: Port + SerialPort> Adapter for T {}

impl SerialPort for Serial {
    fn read(&mut self, buf: &mut [u8], timeout: Duration) -> io::Result<usize> {
        Port::read(self, buf, timeout)
    }

    fn write_all(&mut self, data: &[u8]) -> io::Result<()> {
        Port::write_all(self, data)
    }
}

/// The USB serial ports.  macOS lists each port twice, and a tty port blocks
/// when opened.
fn usb_ports() -> Result<Vec<String>, Error> {
    let ports = serialport::available_ports().map_err(|e| Error::message(e.to_string()))?;
    Ok(ports
        .into_iter()
        .filter(|p| matches!(p.port_type, SerialPortType::UsbPort(_)))
        .map(|p| p.port_name)
        .filter(|name| !cfg!(target_os = "macos") || !name.starts_with("/dev/tty."))
        .collect())
}

/// The adapter's port: `--serial-adapter`, or the only USB serial port.
pub(crate) fn port(requested: Option<&str>) -> Result<String, Error> {
    if let Some(port) = requested {
        return Ok(port.to_string());
    }
    choose(usb_ports()?)
}

fn choose(mut ports: Vec<String>) -> Result<String, Error> {
    ports.sort();
    match ports.len() {
        0 => Err(Error::message(text::serial::NO_ADAPTER)),
        1 => Ok(ports.remove(0)),
        _ => Err(Error::message(text::serial::multiple_adapters(
            &ports.join(", "),
        ))),
    }
}

/// A failure of the port `name`.
pub(crate) fn failed(name: &str, e: &dyn std::fmt::Display) -> Error {
    Error::message(text::serial::port_failed(name, &e.to_string()))
}

pub(crate) fn open(name: &str) -> Result<Serial, Error> {
    Serial::open(name).map_err(|e| failed(name, &e))
}

/// A connection to Airfrog's firmware through the adapter `name`.
pub(crate) async fn connect(name: &str) -> Result<Session, Error> {
    let port = open(name)?;
    let log: LogLine = Box::new(|line| log::debug!("{line}"));
    let airfrog = Airfrog::serial(name, Box::new(port), log, START)
        .await
        .map_err(|e| Error::airfrog(name, e))?;
    Ok(Session {
        host: name.to_string(),
        airfrog,
    })
}

/// Fails a command that requires serial with `--airfrog` or
/// `--airfrog-password`.
pub(crate) fn refuse_network(ctx: &Context<'_>) -> Result<(), Error> {
    if ctx.airfrog.is_some() || ctx.airfrog_password.is_some() {
        return Err(Error::message(text::select::OVER_SERIAL));
    }
    Ok(())
}

/// Fails `--serial-adapter` with `--airfrog` or `--airfrog-password`.
pub(crate) fn check_conflict(ctx: &Context<'_>) -> Result<(), Error> {
    let option = if ctx.airfrog.is_some() {
        "--airfrog <HOST>"
    } else if ctx.airfrog_password.is_some() {
        "--airfrog-password <PASSWORD>"
    } else {
        return Ok(());
    };
    Err(Error::message(text::serial::conflict(option)))
}

/// Airfrog's log lines, shared between the connection that reads them and
/// the command that displays them.
#[derive(Clone, Default)]
pub(crate) struct LogBuffer(Arc<Mutex<Vec<String>>>);

impl LogBuffer {
    fn lines(&self) -> MutexGuard<'_, Vec<String>> {
        self.0.lock().unwrap_or_else(|e| e.into_inner())
    }

    /// Receives each line from the connection.
    pub fn writer(&self) -> LogLine {
        let buffer = self.clone();
        Box::new(move |line| buffer.lines().push(line.to_string()))
    }

    /// The last `n` lines.
    pub fn last(&self, n: usize) -> Vec<String> {
        let lines = self.lines();
        lines[lines.len().saturating_sub(n)..].to_vec()
    }

    /// Removes and returns every line.
    pub fn take(&self) -> Vec<String> {
        std::mem::take(&mut *self.lines())
    }
}

/// A flag Ctrl-C sets from now on, in place of ending the process.
pub(crate) fn ctrl_c() -> Arc<AtomicBool> {
    let stop = Arc::new(AtomicBool::new(false));
    let set = stop.clone();
    tokio::spawn(async move {
        if tokio::signal::ctrl_c().await.is_ok() {
            set.store(true, Ordering::Relaxed);
        }
    });
    stop
}

/// The ROM loader's step when it failed.
#[derive(Clone, Copy)]
pub(crate) enum RomStage {
    Connect,
    Write,
}

/// A ROM loader failure on the port `name` during `stage`.
pub(crate) fn rom_error(name: &str, stage: RomStage, e: esp_rom::Error) -> Error {
    match e {
        esp_rom::Error::NoSync => Error::message(text::serial::not_responding(name)),
        esp_rom::Error::Port(e) => failed(name, &e),
        esp_rom::Error::Failed(status, error) => {
            let (status, error) = (esp_rom::hex(status), esp_rom::hex(error));
            Error::message(match stage {
                RomStage::Connect => text::commission::connection_failed(&status, &error),
                RomStage::Write => text::commission::write_failed(&status, &error),
            })
        }
        e => Error::message(e.to_string()),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_only_port_is_used_and_several_are_listed() {
        let names = |n: &[&str]| n.iter().map(|s| s.to_string()).collect::<Vec<_>>();
        assert_eq!(choose(names(&["/dev/a"])).unwrap(), "/dev/a");
        assert_eq!(
            choose(names(&["/dev/b", "/dev/a"]))
                .unwrap_err()
                .to_string(),
            text::serial::multiple_adapters("/dev/a, /dev/b")
        );
        assert_eq!(
            choose(Vec::new()).unwrap_err().to_string(),
            text::serial::NO_ADAPTER
        );
    }
}
