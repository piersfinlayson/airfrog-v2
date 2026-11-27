// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! Airfrog's firmware over serial (websocket-protocol.md, "Over serial").

use base64::Engine;
use base64::engine::general_purpose::STANDARD;

use crate::Target;
use crate::awp::{self, Command, HeaderFlag, HelloFlag, Interface, MessageType};
use crate::device::{Access, Device, Failed, Pending};

/// Airfrog's PBKDF2 iteration count.
const ITERATIONS: u32 = 100_000;

/// A request's type and payload in a line.
fn decode(line: &[u8]) -> Option<(u16, Vec<u8>)> {
    let message = STANDARD
        .decode(line.strip_prefix(awp::SERIAL_PREFIX.as_bytes())?)
        .ok()?;
    let payload = message.get(awp::HEADER_LEN..)?.to_vec();
    Some((u16::from_le_bytes([message[0], message[1]]), payload))
}

fn response(kind: MessageType, payload: &[u8]) -> Vec<u8> {
    let mut message = vec![0; awp::HEADER_LEN];
    message[..2].copy_from_slice(&kind.0.to_le_bytes());
    message[2..4].copy_from_slice(&HeaderFlag::RESPONSE.0.to_le_bytes());
    message.extend_from_slice(payload);
    format!("{}{}\n", awp::SERIAL_PREFIX, STANDARD.encode(message)).into_bytes()
}

/// Airfrog's firmware, answering lines received over serial.
pub struct SerialDevice {
    pub device: Device,
    pub target: Target,
    /// Each AIRFROG_CMD's command, in order.
    pub commands: Vec<u16>,
    pending: Pending,
}

impl SerialDevice {
    pub fn new(device: Device) -> Self {
        Self {
            device,
            target: Target::one_rom_running(),
            commands: Vec::new(),
            pending: Pending::default(),
        }
    }

    /// The bytes sent in answer to `line`, without its newline.
    pub fn answer(&mut self, line: &[u8]) -> Vec<u8> {
        let Some((kind, payload)) = decode(line) else {
            return Vec::new();
        };
        if kind == MessageType::HELLO.0 {
            let flags = if self.device.has_password() {
                HelloFlag::PASSWORD.0
            } else {
                0
            };
            let hello = self.device.hello(
                flags,
                awp::MAX_TRANSFER_MIN as u32,
                ([0; awp::NONCE_LEN], [0; awp::SALT_LEN]),
                ITERATIONS,
                Interface::SERIAL,
            );
            return response(MessageType::HELLO, &hello);
        }
        if kind == MessageType::TARGET.0 && payload.is_empty() {
            return response(MessageType::TARGET, &self.target.payload());
        }
        if kind != MessageType::AIRFROG_CMD.0 || payload.len() < awp::AIRFROG_CMD_HEAD {
            return b"W (1) serial: Request discarded\n".to_vec();
        }
        let command = Command(u16::from_le_bytes([payload[0], payload[1]]));
        self.commands.push(command.0);
        let fields = &payload[awp::AIRFROG_CMD_HEAD..];
        let access = Access {
            interface: Interface::SERIAL,
            session_key: None,
            password: self.device.has_password(),
        };
        match self
            .device
            .command(&mut self.pending, access, command, fields)
        {
            Ok((fields, _)) => response(MessageType::AIRFROG_CMD, &fields),
            Err(Failed::Error(code)) => response(MessageType::ERROR, &code.0.to_le_bytes()),
            Err(Failed::Protocol) => b"W (1) serial: Protocol error\n".to_vec(),
        }
    }
}
