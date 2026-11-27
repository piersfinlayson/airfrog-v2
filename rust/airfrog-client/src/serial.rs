// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! Airfrog's messages over serial: `@af ` lines mixed with Airfrog's log
//! (`docs/websocket-protocol.md`, "Over serial").

use std::collections::VecDeque;
use std::io;
use std::time::{Duration, Instant};

use base64::Engine;
use base64::engine::general_purpose::STANDARD;
#[allow(unused_imports)]
use log::{debug, info, trace, warn};

use crate::error::AirfrogError;
use crate::link::{CONNECT_TIMEOUT, Hello, Transport};
use crate::schema::{
    AIRFROG_CMD, AIRFROG_CMD_HEAD, ERROR, FLAGS_OFFSET, HEADER_LEN, HEADER_RESPONSE, HELLO,
    SERIAL_LINE_MAX, SERIAL_PREFIX, TARGET, TYPE_OFFSET,
};
use crate::target::TargetInfo;

type Result<T> = std::result::Result<T, AirfrogError>;

/// How often TARGET is requested while waiting for one.
const TARGET_INTERVAL: Duration = Duration::from_millis(250);

/// How often HELLO is sent until Airfrog responds.
const HELLO_INTERVAL: Duration = Duration::from_millis(500);

/// A serial port connected to Airfrog.
pub trait SerialPort: Send {
    /// Reads the bytes received, waiting up to `timeout` for the first.
    /// Returns 0 when none arrived.
    fn read(&mut self, buf: &mut [u8], timeout: Duration) -> io::Result<usize>;
    fn write_all(&mut self, data: &[u8]) -> io::Result<()>;
}

/// Receives each line of Airfrog's log.
pub type LogLine = Box<dyn FnMut(&str) + Send>;

/// A message line's contents.
struct Received {
    kind: u16,
    response: bool,
    payload: Vec<u8>,
}

/// `None` for a line that isn't a message.
fn decode(line: &[u8]) -> Option<Received> {
    let message = STANDARD
        .decode(line.strip_prefix(SERIAL_PREFIX.as_bytes())?)
        .ok()
        .filter(|m| m.len() >= HEADER_LEN)?;
    let u16_at = |at: usize| u16::from_le_bytes([message[at], message[at + 1]]);
    Some(Received {
        kind: u16_at(TYPE_OFFSET),
        response: u16_at(FLAGS_OFFSET) & HEADER_RESPONSE != 0,
        payload: message[HEADER_LEN..].to_vec(),
    })
}

/// Splits a byte stream into lines without their line endings.  The bytes of
/// a line longer than `SERIAL_LINE_MAX` are dropped.
#[derive(Default)]
pub struct SerialLines {
    line: Vec<u8>,
    too_long: bool,
}

impl SerialLines {
    /// Passes each line `bytes` completes to `line`.
    pub fn push(&mut self, bytes: &[u8], mut line: impl FnMut(&[u8])) {
        for &b in bytes {
            if b == b'\n' {
                if !self.too_long {
                    line(self.line.strip_suffix(b"\r").unwrap_or(&self.line));
                }
                self.line.clear();
                self.too_long = false;
            } else if self.line.len() > SERIAL_LINE_MAX {
                self.too_long = true;
            } else {
                self.line.push(b);
            }
        }
    }
}

/// The most a request's fields can contain for its line to fit in
/// `SERIAL_LINE_MAX`.
fn max_fields() -> usize {
    (SERIAL_LINE_MAX - SERIAL_PREFIX.len()) / 4 * 3 - HEADER_LEN - AIRFROG_CMD_HEAD
}

/// The serial connection.
pub(crate) struct Link {
    port: Box<dyn SerialPort>,
    log: LogLine,
    lines: SerialLines,
    received: VecDeque<Received>,
    /// The last TARGET response.
    target: TargetInfo,
    closed: Option<AirfrogError>,
}

impl Link {
    /// Sends HELLO until Airfrog responds, for up to `timeout`.
    pub(crate) fn open(
        port: Box<dyn SerialPort>,
        log: LogLine,
        timeout: Duration,
    ) -> Result<(Self, Hello)> {
        let mut link = Self {
            port,
            log,
            lines: SerialLines::default(),
            received: VecDeque::new(),
            target: TargetInfo::default(),
            closed: None,
        };
        let deadline = Instant::now() + timeout;
        loop {
            link.send(HELLO, &[])?;
            let until = deadline.min(Instant::now() + HELLO_INTERVAL);
            while let Some(message) = link.recv(until)? {
                if message.response && message.kind == HELLO {
                    let hello = Hello::parse(&message.payload).ok_or_else(|| {
                        AirfrogError::InvalidMessage(format!(
                            "{}-byte HELLO",
                            message.payload.len()
                        ))
                    })?;
                    return Ok((link, hello));
                }
            }
            if Instant::now() >= deadline {
                return Err(AirfrogError::Timeout);
            }
        }
    }

    /// Limits `max_transfer` to what a line can contain.
    pub(crate) fn max_transfer(hello: u32) -> u32 {
        // A write command's fields start with a 4-byte offset.
        hello.min((max_fields() - 4) as u32)
    }

    fn io(&mut self, e: io::Error) -> AirfrogError {
        let e = AirfrogError::Io(e.to_string());
        self.closed = Some(e.clone());
        e
    }

    fn send(&mut self, kind: u16, payload: &[u8]) -> Result<()> {
        let mut message = vec![0; HEADER_LEN];
        message[TYPE_OFFSET..TYPE_OFFSET + 2].copy_from_slice(&kind.to_le_bytes());
        message.extend_from_slice(payload);
        let line = format!("{SERIAL_PREFIX}{}\n", STANDARD.encode(message));
        self.port.write_all(line.as_bytes()).map_err(|e| self.io(e))
    }

    /// Reads once, waiting up to `timeout`.  Returns whether anything arrived.
    fn read(&mut self, timeout: Duration) -> Result<bool> {
        let mut buf = [0; 4096];
        let n = match self.port.read(&mut buf, timeout) {
            Ok(n) => n,
            Err(e) if e.kind() == io::ErrorKind::Interrupted => 0,
            Err(e) => return Err(self.io(e)),
        };
        let Self {
            lines,
            log,
            received,
            ..
        } = self;
        lines.push(&buf[..n], |line| match decode(line) {
            Some(message) => received.push_back(message),
            None => log(&String::from_utf8_lossy(line)),
        });
        Ok(n > 0)
    }

    /// The next message received before `deadline`.
    fn recv(&mut self, deadline: Instant) -> Result<Option<Received>> {
        loop {
            if let Some(message) = self.received.pop_front() {
                return Ok(Some(message));
            }
            let left = deadline.saturating_duration_since(Instant::now());
            if left.is_zero() {
                return Ok(None);
            }
            self.read(left)?;
        }
    }
}

impl Drop for Link {
    /// Passes an unfinished line to the log.
    fn drop(&mut self) {
        let line = std::mem::take(&mut self.lines.line);
        if !line.is_empty() {
            (self.log)(&String::from_utf8_lossy(&line));
        }
    }
}

impl Transport for Link {
    fn request(&mut self, kind: u16, payload: &[u8], timeout: Duration) -> Result<Vec<u8>> {
        if let Some(e) = &self.closed {
            return Err(e.clone());
        }
        // Airfrog accepts only these over serial.
        if !matches!(kind, AIRFROG_CMD | TARGET) {
            return Err(AirfrogError::NotOffered);
        }
        // A response to an earlier HELLO may still be arriving.
        self.received.clear();
        let deadline = Instant::now() + timeout;
        self.send(kind, payload)?;
        while let Some(message) = self.recv(deadline)? {
            match message.kind {
                _ if !message.response => {}
                response if response == kind => return Ok(message.payload),
                ERROR => {
                    return Err(
                        AirfrogError::from_error_payload(&message.payload).unwrap_or_else(|| {
                            AirfrogError::InvalidMessage(format!(
                                "{}-byte ERROR",
                                message.payload.len()
                            ))
                        }),
                    );
                }
                other => debug!("Ignoring Airfrog message type {other:#06x}"),
            }
        }
        // A late response would be taken as the next request's.
        self.closed = Some(AirfrogError::Timeout);
        Err(AirfrogError::Timeout)
    }

    fn read_idle(&mut self) {
        while self.closed.is_none() && self.read(Duration::ZERO).unwrap_or(false) {}
    }

    fn release(&mut self) {}

    fn closed(&self) -> Option<&AirfrogError> {
        self.closed.as_ref()
    }

    /// Serial doesn't log in.
    fn session_key(&self) -> Option<&[u8; crate::schema::HMAC_LEN]> {
        None
    }

    fn target(&self) -> TargetInfo {
        self.target.clone()
    }

    fn update_target(&mut self) -> Result<()> {
        let payload = self.request(TARGET, &[], CONNECT_TIMEOUT)?;
        self.target = TargetInfo::parse(&payload).ok_or_else(|| {
            AirfrogError::InvalidMessage(format!("{}-byte TARGET", payload.len()))
        })?;
        Ok(())
    }

    fn target_interval(&self) -> Duration {
        TARGET_INTERVAL
    }

    fn idle_read(&self) -> Duration {
        Duration::from_millis(50)
    }
}
