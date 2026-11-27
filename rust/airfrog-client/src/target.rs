// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

use std::fmt;

use crate::put_u16;
pub use crate::schema::Service;
use crate::schema::{
    FW_FLAG_RUNNING, Firmware, Operation, PIN_NAME_LEN, PinLevel, RESET_PINS_BOOT_DELAY_MS_OFFSET,
    RESET_PINS_BOOT_HOLD_MS_OFFSET, RESET_PINS_BOOT_LEVEL_OFFSET, RESET_PINS_BOOT_PIN_OFFSET,
    RESET_PINS_LEN, RESET_PINS_RESET_LEVEL_OFFSET, RESET_PINS_RESET_MS_OFFSET,
    RESET_PINS_RESET_PIN_OFFSET, SERVICE_ENTRY_LEN, SERVICE_ENTRY_OPERATION_OFFSET,
    SERVICE_ENTRY_SERVICE_OFFSET, TARGET_FIRMWARE_OFFSET, TARGET_FW_FLAGS_OFFSET, TARGET_HEAD,
    TARGET_STATE_OFFSET, TARGET_SWD_OFFSET, TARGET_TARGETID_OFFSET, TargetState,
};

impl Service {
    /// The services that run PICOBOOT commands.
    pub const PICOBOOT: [Service; 3] = [
        Service::PICOBOOT_RP2350_SWD,
        Service::PICOBOOT_ORICP,
        Service::PICOBOOT_RP2040_SWD,
    ];
}

impl fmt::Display for Service {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self.name() {
            Some(name) => write!(f, "{name}"),
            None => write!(f, "service {}", self.0),
        }
    }
}

/// RESET_PINS's fields: the pins, levels and timings of a reset.  A pin is a
/// connector name, for example `J1-4`, or a name in the active pin map.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ResetPins {
    pub reset_pin: String,
    /// The level that holds the target in reset.
    pub reset_level: PinLevel,
    /// How long reset is held.
    pub reset_ms: u16,
    /// `None` for a reset without a boot pin.
    pub boot_pin: Option<String>,
    /// The level that selects the bootloader.
    pub boot_level: PinLevel,
    /// Time from reset starting to the boot pin being set.
    pub boot_delay_ms: u16,
    /// How long the boot pin is held after reset ends.
    pub boot_hold_ms: u16,
}

impl ResetPins {
    pub(crate) fn fields(&self) -> Result<Vec<u8>, crate::AirfrogError> {
        let mut f = vec![0; RESET_PINS_LEN];
        let mut pin = |at: usize, name: &str| {
            let bytes = name.as_bytes();
            if bytes.len() > PIN_NAME_LEN {
                return Err(crate::AirfrogError::PinName(name.to_string()));
            }
            f[at..at + bytes.len()].copy_from_slice(bytes);
            Ok(())
        };
        pin(RESET_PINS_RESET_PIN_OFFSET, &self.reset_pin)?;
        if let Some(name) = &self.boot_pin {
            pin(RESET_PINS_BOOT_PIN_OFFSET, name)?;
        }
        put_u16(&mut f, RESET_PINS_RESET_LEVEL_OFFSET, self.reset_level.0);
        put_u16(&mut f, RESET_PINS_RESET_MS_OFFSET, self.reset_ms);
        put_u16(&mut f, RESET_PINS_BOOT_LEVEL_OFFSET, self.boot_level.0);
        put_u16(&mut f, RESET_PINS_BOOT_DELAY_MS_OFFSET, self.boot_delay_ms);
        put_u16(&mut f, RESET_PINS_BOOT_HOLD_MS_OFFSET, self.boot_hold_ms);
        Ok(f)
    }
}

/// TARGET's fields: the target Airfrog found and the services and operations
/// it supports now.
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct TargetInfo {
    pub state: TargetState,
    /// The SWD result.  A bitfield.
    pub swd: u16,
    /// The TARGETID register.  0 if not read.
    pub targetid: u32,
    pub firmware: Firmware,
    pub fw_flags: u16,
    /// Each service and operation, ascending.  Operation
    /// [`Operation::ALL`] is every operation of the service.
    pub services: Vec<(Service, Operation)>,
}

impl TargetInfo {
    /// Whether identification is complete.
    pub fn identified(&self) -> bool {
        self.state == TargetState::IDENTIFIED
    }

    /// Whether Airfrog has confirmed the firmware is running.
    pub fn running(&self) -> bool {
        self.fw_flags & FW_FLAG_RUNNING != 0
    }

    /// Whether any operation of `service` is supported.
    pub fn offers(&self, service: Service) -> bool {
        self.services.iter().any(|&(s, _)| s == service)
    }

    /// Whether `operation` of `service` is supported.
    pub fn supports(&self, service: Service, operation: Operation) -> bool {
        self.services
            .iter()
            .any(|&(s, op)| s == service && (op == Operation::ALL || op == operation))
    }

    /// `None` for a payload too short for its fields.  Trailing bytes from a
    /// later revision are ignored.
    pub(crate) fn parse(p: &[u8]) -> Option<Self> {
        let u16_at = |at: usize| Some(u16::from_le_bytes(p.get(at..at + 2)?.try_into().ok()?));
        let u32_at = |at: usize| Some(u32::from_le_bytes(p.get(at..at + 4)?.try_into().ok()?));
        let len = usize::from(u16_at(TARGET_HEAD)?);
        let start = TARGET_HEAD + 2;
        let entries = p.get(start..start + len)?;
        if len % SERVICE_ENTRY_LEN != 0 {
            return None;
        }
        let services = entries
            .as_chunks::<SERVICE_ENTRY_LEN>()
            .0
            .iter()
            .map(|e| {
                let at = |offset: usize| u16::from_le_bytes([e[offset], e[offset + 1]]);
                (
                    Service(at(SERVICE_ENTRY_SERVICE_OFFSET)),
                    Operation(at(SERVICE_ENTRY_OPERATION_OFFSET)),
                )
            })
            .collect();
        Some(Self {
            state: TargetState(u16_at(TARGET_STATE_OFFSET)?),
            swd: u16_at(TARGET_SWD_OFFSET)?,
            targetid: u32_at(TARGET_TARGETID_OFFSET)?,
            firmware: Firmware(u32_at(TARGET_FIRMWARE_OFFSET)?),
            fw_flags: u16_at(TARGET_FW_FLAGS_OFFSET)?,
            services,
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn target_parses_and_ignores_later_fields() {
        let mut p = vec![1, 0, 0x0f, 0, 0x27, 0x29, 0x00, 0x00, 1, 0, 0, 0, 1, 0];
        p.extend_from_slice(&8u16.to_le_bytes());
        p.extend_from_slice(&[1, 0, 0, 0, 4, 0, 1, 0]);
        p.extend_from_slice(&[0xAA, 0xBB]);
        let t = TargetInfo::parse(&p).unwrap();
        assert!(t.identified());
        assert!(t.running());
        assert_eq!(t.firmware, Firmware::ONE_ROM);
        assert_eq!(t.targetid, 0x2927);
        assert!(t.supports(Service::RESET, Operation::RESET_RESET_BOOT));
        assert!(t.supports(Service::PICOBOOT_ORICP, Operation::PICOBOOT_ORICP_COMMAND));
        assert!(!t.supports(
            Service::PICOBOOT_ORICP,
            Operation::PICOBOOT_ORICP_INTERFACE_RESET
        ));
        assert!(!t.offers(Service::PICOBOOT_RP2350_SWD));
    }

    #[test]
    fn a_short_target_is_rejected() {
        assert_eq!(TargetInfo::parse(&[0; 15]), None);
        let mut p = vec![0; 14];
        p.extend_from_slice(&3u16.to_le_bytes());
        p.extend_from_slice(&[0; 3]);
        assert_eq!(TargetInfo::parse(&p), None);
    }
}
