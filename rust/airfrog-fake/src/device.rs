// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! AIRFROG_CMD's commands, on Airfrog's own information and settings.

use std::net::Ipv4Addr;

use crate::awp::{self, ApState, CloseCode, Command, ErrorCode, Interface};

/// The start of a firmware image that contains its model number: schema.toml's
/// IMAGE_MODEL_OFFSET + 2. airfrog-cli's tests check it.
pub const IMAGE_HEAD_LEN: usize = 290;

/// The most colours SET_RGB accepts, GET_RGB's max_count.
pub const RGB_MAX_COUNT: u16 = 64;

/// An installed extension.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct FakeExtension {
    pub name: String,
    /// GET_EXTENSIONS's flags.
    pub flags: u16,
    pub wasm_state: u16,
    pub wasm_reason: u16,
    /// The extension metadata GET_EXTENSION_METADATA returns.
    pub metadata: Vec<u8>,
}

impl FakeExtension {
    /// A running extension with a module, with `metadata`.
    pub fn new(name: &str, metadata: &str) -> Self {
        Self {
            name: name.to_string(),
            flags: 0,
            wasm_state: awp::WasmState::RUNNING.0,
            wasm_reason: 0,
            metadata: metadata.as_bytes().to_vec(),
        }
    }
}

/// A network WIFI_SCAN finds.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct FakeNetwork {
    pub rssi: i8,
    pub security: u8,
    pub ssid: String,
}

/// Airfrog's own state, which AIRFROG_CMD reads and sets.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Device {
    pub chip: u16,
    pub chip_rev: (u8, u8),
    pub flash: u32,
    pub psram: u32,
    pub mac: [u8; 6],
    pub model: u16,
    /// The model OTA_WRITE checks an image against, when it isn't
    /// `model`. A device that rejects images the client's own file check
    /// accepts.
    pub ota_model: Option<u16>,
    pub serial: String,
    pub version: [u8; 3],
    pub bootloader: u16,
    pub wamr: [u8; 3],
    pub commit: String,
    pub factory_version: [u8; 3],
    pub factory_commit: String,
    pub bootloader_commit: String,
    /// The SHA-256 of the running firmware image, which GET_FW_INFO reports.
    pub sha256: [u8; 32],

    pub sta_state: u16,
    pub rssi: i8,
    pub ipv4: Ipv4Addr,
    pub ipv6: [u8; 16],
    pub static_ip: bool,
    pub netmask: Ipv4Addr,
    pub gateway: Ipv4Addr,
    pub dns: Ipv4Addr,
    pub sta_reason: u16,
    pub ssid: String,
    /// The saved WiFi password.  `None` for none.
    pub wifi_password: Option<String>,

    pub ap_on: bool,
    pub ap_stations: u16,
    pub ap_ssid: String,
    /// The access point's WPA password, which SET_WIFI_AP sets.
    pub ap_password: String,

    /// The configured hostname.
    pub hostname: String,
    /// The hostname in use when another device uses the configured one.
    pub hostname_in_use: Option<String>,
    /// The hostnames other devices use, which LOOKUP_HOSTNAME finds.
    pub other_hostnames: Vec<(String, Ipv4Addr)>,
    pub host_aliases: Vec<String>,
    pub websites: Vec<String>,

    pub board: u32,
    pub boot_window_ms: u16,
    pub change_check_ms: u16,
    pub settings_flags: u16,
    pub boot_window_auto_ms: u16,
    pub wifi_rescan_s: u32,
    pub wifi_rescan_db: u16,
    /// GET_BOARDS's entries: ID, target and name.
    pub boards: Vec<(u32, String, String)>,
    /// GET_PIN_MAP's board.
    pub pin_map_board: u32,

    /// The networks a scan finds.  `None` for a scan that fails.
    pub networks: Option<Vec<FakeNetwork>>,
    /// WIFI_SCAN responses with state scanning before a scan is done.
    pub scan_polls: usize,

    pub extensions: Vec<FakeExtension>,
    /// The `wasm_state` and `wasm_reason` of the extension EXT_FINISH
    /// installs.
    pub ext_start: (u16, u16),
    /// GET_EXTENSIONS responses that report it not started, with no reason,
    /// before `ext_start`.
    pub ext_start_reads: usize,
    /// The extension installed and how many such responses are left.
    pub ext_starting: Option<(String, usize)>,
    /// The last firmware image OTA_FINISH accepted.
    pub ota_image: Option<Vec<u8>>,
    /// Whether the running firmware waits for OTA_CONFIRM.
    pub ota_pending: bool,
    /// The version the firmware reports after OTA_FINISH, or `None` to keep
    /// its version, as after a rollback.
    pub ota_version: Option<[u8; 3]>,
    /// The release keys and manifest address the firmware reports after
    /// OTA_FINISH, or `None` to keep its own.
    pub ota_release: Option<(Vec<[u8; awp::RELEASE_KEY_LEN]>, String)>,
    /// Whether the firmware OTA_FINISH accepts doesn't boot, so the
    /// bootloader returns to the previous firmware, which keeps its version,
    /// SHA-256 and keys and doesn't wait for OTA_CONFIRM.
    pub ota_fails_to_boot: bool,
    pub restarts: usize,
    /// Each SET_PASSWORD's salt and key, decrypted, all zero for a removal.
    pub passwords: Vec<([u8; awp::SALT_LEN], [u8; awp::KEY_LEN])>,
    /// The firmware's release keys, which HELLO reports and which images'
    /// signatures are checked against.
    pub release_keys: Vec<[u8; awp::RELEASE_KEY_LEN]>,
    /// HELLO's manifest_url.
    pub manifest_url: String,

    /// The status LED override, a [`awp::StatusLedMode`].  A restart clears
    /// it.
    pub status_led: u16,
    /// The LOCATEs received.
    pub locates: usize,
    /// The current RGB LED colours, at least one.  A restart sets them to the
    /// boot colours.
    pub rgb: Vec<[u8; 3]>,
    /// The boot colours, at least one.
    pub rgb_boot: Vec<[u8; 3]>,
    /// The ERROR storing the boot colours fails with.  `None` stores them.
    pub rgb_boot_error: Option<ErrorCode>,
    /// The largest extension image EXT_BEGIN has a free region for.  `None`
    /// for any size.
    pub ext_free: Option<u32>,
}

/// The state of a scan, a firmware update and an extension install in
/// progress.
#[derive(Debug, Default)]
pub(crate) struct Pending {
    scan_state: u16,
    scan_left: usize,
    ota: Option<Upload>,
    install: Option<Upload>,
}

/// A firmware update or extension install in progress.
#[derive(Debug)]
struct Upload {
    size: u32,
    sha256: [u8; 32],
    /// EXT_BEGIN's flags, 0 for firmware.
    flags: u16,
    /// `None` for an unsigned image.
    signature: Option<[u8; awp::SIGNATURE_LEN]>,
    data: Vec<u8>,
}

/// How a request reached Airfrog.
#[derive(Debug, Clone, Copy)]
pub(crate) struct Access {
    pub interface: Interface,
    /// S, from LOGIN, which encrypts SET_PASSWORD's key.
    pub session_key: Option<[u8; awp::HMAC_LEN]>,
    /// Whether Airfrog has a password.
    pub password: bool,
}

impl Default for Device {
    fn default() -> Self {
        Self {
            chip: 5,
            chip_rev: (0, 4),
            flash: 4 * 1024 * 1024,
            psram: 0,
            mac: [0x24, 0xa1, 0xb2, 0xc3, 0xd4, 0xe5],
            model: 1,
            ota_model: None,
            serial: "414624A1B2C3D4E5".to_string(),
            version: [0, 3, 0],
            bootloader: 2,
            wamr: [2, 4, 5],
            commit: "1a2b3c4d".to_string(),
            factory_version: [0, 2, 0],
            factory_commit: "5e6f7a8b".to_string(),
            bootloader_commit: "9c0d1e2f".to_string(),
            sha256: [0xA5; 32],
            sta_state: awp::StaState::CONNECTED.0,
            rssi: -52,
            ipv4: Ipv4Addr::new(192, 168, 1, 21),
            ipv6: [
                0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0x26, 0xa1, 0xb2, 0xff, 0xfe, 0xc3, 0xd4, 0xe5,
            ],
            static_ip: false,
            netmask: Ipv4Addr::new(255, 255, 255, 0),
            gateway: Ipv4Addr::new(192, 168, 1, 1),
            dns: Ipv4Addr::new(192, 168, 1, 1),
            sta_reason: 0,
            ssid: "MyNetwork".to_string(),
            wifi_password: Some("password1".to_string()),
            ap_on: false,
            ap_stations: 0,
            ap_ssid: "airfrog-1A2B".to_string(),
            ap_password: "airfrogx".to_string(),
            hostname: "airfrog".to_string(),
            hostname_in_use: None,
            other_hostnames: Vec::new(),
            host_aliases: Vec::new(),
            websites: Vec::new(),
            board: 0,
            boot_window_ms: awp::BOOT_WINDOW_AUTO,
            change_check_ms: 1000,
            settings_flags: 0,
            boot_window_auto_ms: 2000,
            wifi_rescan_s: awp::RESCAN_DEFAULT_S,
            wifi_rescan_db: awp::RESCAN_DEFAULT_DB,
            boards: vec![
                (0x100, "One ROM".into(), "fire-24-c".into()),
                (0x104, "One ROM".into(), "fire-24-f".into()),
                (1, "Pico".into(), String::new()),
                (3, "Blue Pill".into(), String::new()),
            ],
            pin_map_board: 0x104,
            networks: Some(Vec::new()),
            scan_polls: 1,
            extensions: Vec::new(),
            ext_start: (awp::WasmState::RUNNING.0, 0),
            ext_start_reads: 0,
            ext_starting: None,
            ota_image: None,
            ota_pending: false,
            ota_version: None,
            ota_release: None,
            ota_fails_to_boot: false,
            restarts: 0,
            passwords: Vec::new(),
            release_keys: Vec::new(),
            manifest_url: String::new(),
            status_led: awp::StatusLedMode::AUTO.0,
            locates: 0,
            rgb: vec![[0; 3]],
            rgb_boot: vec![[0; 3]],
            rgb_boot_error: None,
            ext_free: None,
        }
    }
}

/// A command's effects besides its response.
pub(crate) enum After {
    Nothing,
    /// Every connection closes with this code.
    Close(CloseCode),
    /// SET_PASSWORD's salt and key, all zero for none.
    Password([u8; awp::SALT_LEN], [u8; awp::KEY_LEN]),
}

/// A command's failure.
pub(crate) enum Failed {
    Error(ErrorCode),
    /// The connection closes with PROTOCOL_ERROR.
    Protocol,
}

type Outcome = Result<(Vec<u8>, After), Failed>;

/// Reads a request's fields.
struct Reader<'a> {
    p: &'a [u8],
    at: usize,
}

impl<'a> Reader<'a> {
    fn take(&mut self, n: usize) -> Result<&'a [u8], Failed> {
        let b = self.p.get(self.at..self.at + n).ok_or(Failed::Protocol)?;
        self.at += n;
        Ok(b)
    }

    fn u16(&mut self) -> Result<u16, Failed> {
        Ok(u16::from_le_bytes(self.take(2)?.try_into().unwrap()))
    }

    fn u32(&mut self) -> Result<u32, Failed> {
        Ok(u32::from_le_bytes(self.take(4)?.try_into().unwrap()))
    }

    fn ipv4(&mut self) -> Result<Ipv4Addr, Failed> {
        let b: [u8; 4] = self.take(4)?.try_into().unwrap();
        Ok(Ipv4Addr::from(b))
    }

    fn text(&mut self) -> Result<String, Failed> {
        let len = usize::from(self.u16()?);
        String::from_utf8(self.take(len)?.to_vec()).map_err(|_| Failed::Protocol)
    }

    fn end(&self) -> Result<(), Failed> {
        if self.at == self.p.len() {
            Ok(())
        } else {
            Err(Failed::Protocol)
        }
    }
}

fn text(out: &mut Vec<u8>, t: &str) {
    out.extend_from_slice(&(t.len() as u16).to_le_bytes());
    out.extend_from_slice(t.as_bytes());
}

/// Writes a list entry or embedded structure, after its 2-byte length.
fn sized(out: &mut Vec<u8>, entry: &[u8]) {
    out.extend_from_slice(&(entry.len() as u16).to_le_bytes());
    out.extend_from_slice(entry);
}

fn text_list(list: &[String]) -> Vec<u8> {
    let mut out = (list.len() as u16).to_le_bytes().to_vec();
    for t in list {
        text(&mut out, t);
    }
    out
}

fn done(response: Vec<u8>) -> Outcome {
    Ok((response, After::Nothing))
}

fn fail(code: ErrorCode) -> Outcome {
    Err(Failed::Error(code))
}

fn sha256(data: &[u8]) -> [u8; 32] {
    use sha2::{Digest, Sha256};
    Sha256::digest(data).into()
}

/// A host alias as SET_HOST_ALIASES's rules allow it.
fn valid_alias(alias: &str) -> bool {
    !alias.is_empty()
        && alias.len() <= awp::HOST_ALIAS_MAX
        && alias.split('.').all(|label| {
            !label.is_empty()
                && label.len() <= awp::LABEL_MAX
                && label
                    .bytes()
                    .all(|b| b.is_ascii_alphanumeric() || b == b'-')
        })
}

/// A website as the authorised websites' rules allow it, loosely.
fn valid_website(website: &str) -> bool {
    let host = website
        .strip_prefix("http://")
        .or_else(|| website.strip_prefix("https://"));
    host.is_some_and(|h| !h.is_empty() && !h.contains('/'))
        && website.len() <= awp::AUTHORISED_WEBSITE_MAX
}

/// Adds `item` to `list` unless it is there, ignoring case.
fn add(list: &mut Vec<String>, item: String, max: usize) -> Outcome {
    if list.iter().any(|x| x.eq_ignore_ascii_case(&item)) {
        return fail(ErrorCode::EXISTS);
    }
    if list.len() >= max {
        return fail(ErrorCode::NO_SPACE);
    }
    list.push(item);
    done(Vec::new())
}

fn remove(list: &mut Vec<String>, item: &str) -> Outcome {
    let before = list.len();
    list.retain(|x| !x.eq_ignore_ascii_case(item));
    if list.len() == before {
        return fail(ErrorCode::NO_ENTRY);
    }
    done(Vec::new())
}

impl Device {
    /// Whether the last SET_PASSWORD set a password.
    pub(crate) fn has_password(&self) -> bool {
        self.passwords
            .last()
            .is_some_and(|(_, key)| *key != [0; awp::KEY_LEN])
    }

    /// HELLO's payload with `ns`, `salt`, `iterations` and `interface`.
    pub(crate) fn hello(
        &self,
        flags: u16,
        max_transfer: u32,
        ns_salt: ([u8; awp::NONCE_LEN], [u8; awp::SALT_LEN]),
        iterations: u32,
        interface: Interface,
    ) -> Vec<u8> {
        let mut out = awp::REVISION.to_le_bytes().to_vec();
        out.extend_from_slice(&flags.to_le_bytes());
        out.extend_from_slice(&max_transfer.to_le_bytes());
        out.extend_from_slice(&ns_salt.0);
        out.extend_from_slice(&ns_salt.1);
        out.extend_from_slice(&iterations.to_le_bytes());
        out.extend_from_slice(&interface.0.to_le_bytes());
        out.extend_from_slice(&(self.release_keys.len() as u16).to_le_bytes());
        for key in &self.release_keys {
            out.extend_from_slice(key);
        }
        text(&mut out, &self.manifest_url);
        out
    }

    /// The signature in BEGIN: `None` for 74 zero bytes, or SIGNATURE_INVALID
    /// for one that isn't `Ed` with one of the release keys' IDs.
    fn signature(&self, sig: &[u8]) -> Result<Option<[u8; awp::SIGNATURE_LEN]>, Failed> {
        if sig.iter().all(|&b| b == 0) {
            return Ok(None);
        }
        if &sig[..2] != b"Ed" || self.key(&sig[2..10]).is_none() {
            return Err(Failed::Error(ErrorCode::SIGNATURE_INVALID));
        }
        Ok(Some(sig.try_into().unwrap()))
    }

    fn key(&self, id: &[u8]) -> Option<&[u8; awp::RELEASE_KEY_LEN]> {
        self.release_keys.iter().find(|k| k[..8] == *id)
    }

    /// Whether `signature` is its key's Ed25519 signature of `data`.
    fn verified(&self, signature: &[u8; awp::SIGNATURE_LEN], data: &[u8]) -> bool {
        use ed25519_dalek::{Signature, VerifyingKey};
        let Some(key) = self.key(&signature[2..10]) else {
            return false;
        };
        let Ok(key) = VerifyingKey::from_bytes(key) else {
            return false;
        };
        let sig = Signature::from_bytes(signature[10..].try_into().unwrap());
        key.verify_strict(data, &sig).is_ok()
    }

    pub(crate) fn command(
        &mut self,
        p: &mut Pending,
        access: Access,
        command: Command,
        fields: &[u8],
    ) -> Outcome {
        let interface = access.interface;
        // Over serial the firmware update commands are unknown commands.
        let update = matches!(
            command,
            Command::OTA_BEGIN | Command::OTA_WRITE | Command::OTA_FINISH | Command::OTA_CONFIRM
        );
        if update && interface == Interface::SERIAL {
            return Err(Failed::Protocol);
        }
        let ap = matches!(
            interface,
            Interface::AP | Interface::AP_FIRST_SETUP | Interface::AP_BUTTON
        );
        let mut r = Reader { p: fields, at: 0 };
        let empty = |r: &Reader| r.end();
        match command {
            Command::GET_HW_INFO => {
                empty(&r)?;
                let mut out = self.chip.to_le_bytes().to_vec();
                out.extend_from_slice(&[self.chip_rev.0, self.chip_rev.1]);
                out.extend_from_slice(&self.flash.to_le_bytes());
                out.extend_from_slice(&self.psram.to_le_bytes());
                out.extend_from_slice(&self.mac);
                out.extend_from_slice(&self.model.to_le_bytes());
                out.extend_from_slice(self.serial.as_bytes());
                done(out)
            }
            Command::GET_FW_INFO => {
                empty(&r)?;
                let mut out = self.version.to_vec();
                out.push(0);
                out.extend_from_slice(&self.bootloader.to_le_bytes());
                out.extend_from_slice(&[0, 0]);
                out.extend_from_slice(&self.wamr);
                out.push(0);
                out.extend_from_slice(&self.sha256);
                text(&mut out, &self.commit);
                out.extend_from_slice(&self.factory_version);
                text(&mut out, &self.factory_commit);
                text(&mut out, &self.bootloader_commit);
                done(out)
            }
            Command::GET_WIFI_STA => {
                empty(&r)?;
                let mut out = self.sta_state.to_le_bytes().to_vec();
                out.extend_from_slice(&[self.rssi as u8, 0]);
                out.extend_from_slice(&self.ipv4.octets());
                out.extend_from_slice(&self.ipv6);
                out.extend_from_slice(&u16::from(self.static_ip).to_le_bytes());
                let flags = if self.wifi_password.as_deref().unwrap_or("").is_empty() {
                    0
                } else {
                    awp::StaFlag::PASSWORD.0
                };
                out.extend_from_slice(&flags.to_le_bytes());
                out.extend_from_slice(&self.netmask.octets());
                out.extend_from_slice(&self.gateway.octets());
                out.extend_from_slice(&self.dns.octets());
                out.extend_from_slice(&self.sta_reason.to_le_bytes());
                text(&mut out, &self.ssid);
                done(out)
            }
            Command::GET_WIFI_AP => {
                empty(&r)?;
                let state = if self.ap_on {
                    ApState::ON
                } else {
                    ApState::OFF
                };
                let mut out = state.0.to_le_bytes().to_vec();
                out.extend_from_slice(&self.ap_stations.to_le_bytes());
                let ip = if self.ap_on {
                    Ipv4Addr::new(192, 168, 4, 1)
                } else {
                    Ipv4Addr::UNSPECIFIED
                };
                out.extend_from_slice(&ip.octets());
                out.extend_from_slice(&[0; 16]);
                text(&mut out, &self.ap_ssid);
                done(out)
            }
            Command::SET_WIFI_STA => {
                let mode = r.u16()?;
                let flags = r.u16()?;
                let (ip, mask, gateway, dns) = (r.ipv4()?, r.ipv4()?, r.ipv4()?, r.ipv4()?);
                let ssid = r.text()?;
                let password = r.text()?;
                r.end()?;
                let keep = flags & awp::SetStaFlag::KEEP_PASSWORD.0 != 0;
                if ssid.is_empty()
                    || ssid.len() > awp::SSID_MAX
                    || (keep && !password.is_empty())
                    || flags & !awp::SetStaFlag::KEEP_PASSWORD.0 != 0
                    || (!password.is_empty()
                        && !(awp::WIFI_PASSWORD_MIN..=awp::WIFI_PASSWORD_MAX)
                            .contains(&password.len()))
                    || (mode == awp::Ipv4Mode::STATIC.0 && ip.is_unspecified())
                {
                    return fail(ErrorCode::OUT_OF_RANGE);
                }
                if ap && !access.password {
                    return fail(ErrorCode::NOT_PERMITTED);
                }
                self.ssid = ssid;
                if !keep {
                    self.wifi_password = Some(password);
                }
                self.static_ip = mode == awp::Ipv4Mode::STATIC.0;
                if self.static_ip {
                    (self.ipv4, self.netmask, self.gateway, self.dns) = (ip, mask, gateway, dns);
                }
                self.sta_state = awp::StaState::CONNECTING.0;
                Ok((
                    Vec::new(),
                    After::Close(CloseCode::NETWORK_SETTINGS_CHANGED),
                ))
            }
            Command::SET_PASSWORD => {
                let mut key: [u8; awp::KEY_LEN] = r.take(awp::KEY_LEN)?.try_into().unwrap();
                let salt: [u8; awp::SALT_LEN] = r.take(awp::SALT_LEN)?.try_into().unwrap();
                r.end()?;
                if let Some(s) = access.session_key {
                    let pad = crate::mac(&s, &[awp::PASSWORD_LABEL.as_bytes(), &salt]);
                    key.iter_mut().zip(pad).for_each(|(k, p)| *k ^= p);
                }
                self.passwords.push((salt, key));
                Ok((Vec::new(), After::Password(salt, key)))
            }
            Command::SET_WIFI_AP => {
                let ssid = r.text()?;
                let password = r.text()?;
                r.end()?;
                if !ap {
                    return fail(ErrorCode::NOT_PERMITTED);
                }
                if !(1..=awp::SSID_MAX).contains(&ssid.len())
                    || !(awp::WIFI_PASSWORD_MIN..=awp::WIFI_PASSWORD_MAX).contains(&password.len())
                {
                    return fail(ErrorCode::OUT_OF_RANGE);
                }
                self.ap_ssid = ssid;
                self.ap_password = password;
                // The connection is over the access point, which restarts.
                Ok((
                    Vec::new(),
                    After::Close(CloseCode::NETWORK_SETTINGS_CHANGED),
                ))
            }
            Command::GET_HOSTNAME => {
                empty(&r)?;
                let mut out = Vec::new();
                text(
                    &mut out,
                    self.hostname_in_use.as_ref().unwrap_or(&self.hostname),
                );
                text(&mut out, &self.hostname);
                done(out)
            }
            Command::LOOKUP_HOSTNAME => {
                let name = r.text()?;
                r.end()?;
                if !hostname_valid(&name) {
                    return fail(ErrorCode::OUT_OF_RANGE);
                }
                let address = self
                    .other_hostnames
                    .iter()
                    .find(|(n, _)| n.eq_ignore_ascii_case(&name))
                    .map_or(Ipv4Addr::UNSPECIFIED, |(_, a)| *a);
                done(address.octets().to_vec())
            }
            Command::SET_HOSTNAME => {
                let name = r.text()?;
                r.end()?;
                if !hostname_valid(&name) {
                    return fail(ErrorCode::OUT_OF_RANGE);
                }
                self.hostname = name;
                self.hostname_in_use = None;
                Ok((
                    Vec::new(),
                    After::Close(CloseCode::NETWORK_SETTINGS_CHANGED),
                ))
            }
            Command::GET_HOST_ALIASES => {
                empty(&r)?;
                done(text_list(&self.host_aliases))
            }
            Command::ADD_HOST_ALIAS | Command::REMOVE_HOST_ALIAS => {
                let alias = r.text()?;
                r.end()?;
                if !valid_alias(&alias) {
                    return fail(ErrorCode::OUT_OF_RANGE);
                }
                if command == Command::ADD_HOST_ALIAS {
                    add(&mut self.host_aliases, alias, awp::HOST_ALIASES_MAX)
                } else {
                    remove(&mut self.host_aliases, &alias)
                }
            }
            Command::GET_AUTHORISED_WEBSITES => {
                empty(&r)?;
                done(text_list(&self.websites))
            }
            Command::ADD_AUTHORISED_WEBSITE | Command::REMOVE_AUTHORISED_WEBSITE => {
                let website = r.text()?.to_lowercase();
                r.end()?;
                if !valid_website(&website) {
                    return fail(ErrorCode::OUT_OF_RANGE);
                }
                if command == Command::ADD_AUTHORISED_WEBSITE {
                    add(&mut self.websites, website, awp::AUTHORISED_WEBSITES_MAX)
                } else {
                    remove(&mut self.websites, &website)
                }
            }
            Command::GET_BOARDS => {
                empty(&r)?;
                let mut out = (self.boards.len() as u16).to_le_bytes().to_vec();
                for (id, target, name) in &self.boards {
                    let mut entry = id.to_le_bytes().to_vec();
                    text(&mut entry, target);
                    text(&mut entry, name);
                    sized(&mut out, &entry);
                }
                done(out)
            }
            Command::GET_PIN_MAP => {
                empty(&r)?;
                let mut out = self.pin_map_board.to_le_bytes().to_vec();
                out.extend_from_slice(&[0; awp::PIN_MAP_HEAD - 4]);
                done(out)
            }
            Command::GET_SETTINGS => {
                empty(&r)?;
                let mut out = self.board.to_le_bytes().to_vec();
                out.extend_from_slice(&self.boot_window_ms.to_le_bytes());
                out.extend_from_slice(&self.change_check_ms.to_le_bytes());
                out.extend_from_slice(&self.settings_flags.to_le_bytes());
                out.extend_from_slice(&self.boot_window_auto_ms.to_le_bytes());
                out.extend_from_slice(&self.wifi_rescan_s.to_le_bytes());
                out.extend_from_slice(&self.wifi_rescan_db.to_le_bytes());
                out.extend_from_slice(&[0, 0]);
                done(out)
            }
            Command::SET_SETTINGS => {
                let board = r.u32()?;
                let boot_window = r.u16()?;
                let change_check = r.u16()?;
                let flags = r.u16()?;
                r.u16()?;
                let rescan_s = r.u32()?;
                let rescan_db = r.u16()?;
                let reserved = r.u16()?;
                r.end()?;
                let known = awp::SettingsFlag::ALL.iter().fold(0, |all, f| all | f.0);
                if (board != 0 && !self.boards.iter().any(|b| b.0 == board))
                    || (boot_window > awp::BOOT_WINDOW_MAX_MS
                        && boot_window != awp::BOOT_WINDOW_AUTO)
                    || (rescan_s != 0 && rescan_s < awp::RESCAN_MIN_S)
                    || !(1..=awp::RESCAN_DB_MAX).contains(&rescan_db)
                    || flags & !known != 0
                    || reserved != 0
                {
                    return fail(ErrorCode::OUT_OF_RANGE);
                }
                let recovery = awp::SettingsFlag::RECOVERY.0;
                let turns_on = flags & recovery != 0 && self.settings_flags & recovery == 0;
                if turns_on
                    && !matches!(
                        interface,
                        Interface::SERIAL | Interface::AP_FIRST_SETUP | Interface::AP_BUTTON
                    )
                {
                    return fail(ErrorCode::NOT_PERMITTED);
                }
                self.board = board;
                self.boot_window_ms = boot_window;
                self.change_check_ms = change_check;
                self.settings_flags = flags;
                self.wifi_rescan_s = rescan_s;
                self.wifi_rescan_db = rescan_db;
                done(Vec::new())
            }
            Command::OTA_BEGIN => {
                let size = r.u32()?;
                let sha256: [u8; 32] = r.take(32)?.try_into().unwrap();
                let signature = r.take(awp::SIGNATURE_LEN)?;
                r.end()?;
                if self.ota_pending {
                    return fail(ErrorCode::UPDATE_IN_PROGRESS);
                }
                if size == 0 || size > 0x18_0000 {
                    return fail(ErrorCode::OUT_OF_RANGE);
                }
                let signature = self.signature(signature)?;
                if signature.is_none() && interface != Interface::AP_BUTTON {
                    return fail(ErrorCode::NOT_PERMITTED);
                }
                p.ota = Some(Upload {
                    size,
                    sha256,
                    flags: 0,
                    signature,
                    data: Vec::new(),
                });
                done(Vec::new())
            }
            Command::OTA_WRITE | Command::EXT_WRITE => {
                let offset = r.u32()?;
                let data = &fields[4..];
                let upload = if command == Command::OTA_WRITE {
                    p.ota.as_mut()
                } else {
                    p.install.as_mut()
                };
                let Some(Upload {
                    size,
                    data: written,
                    ..
                }) = upload
                else {
                    return Err(Failed::Protocol);
                };
                let size = *size;
                if offset as usize != written.len() || written.len() + data.len() > size as usize {
                    return fail(ErrorCode::OUT_OF_RANGE);
                }
                let held = written.len();
                written.extend_from_slice(data);
                // As the firmware does, nothing is accepted until the image's
                // first IMAGE_HEAD_LEN bytes have arrived and the model at
                // IMAGE_MODEL_OFFSET is this device's.
                if command == Command::OTA_WRITE
                    && held < IMAGE_HEAD_LEN
                    && written.len() >= IMAGE_HEAD_LEN
                {
                    let at = IMAGE_HEAD_LEN - 2;
                    let model = u16::from_le_bytes([written[at], written[at + 1]]);
                    if written[0] != 0xE9 || model != self.ota_model.unwrap_or(self.model) {
                        p.ota = None;
                        return fail(ErrorCode::IMAGE_INVALID);
                    }
                    if interface != Interface::AP_BUTTON && self.older(written) {
                        p.ota = None;
                        return fail(ErrorCode::NOT_PERMITTED);
                    }
                }
                done(Vec::new())
            }
            Command::OTA_FINISH => {
                empty(&r)?;
                let Some(upload) = p.ota.take() else {
                    return Err(Failed::Protocol);
                };
                let image = upload.data;
                if image.len() != upload.size as usize
                    || image.len() < IMAGE_HEAD_LEN
                    || sha256(&image) != upload.sha256
                {
                    return fail(ErrorCode::IMAGE_INVALID);
                }
                if upload
                    .signature
                    .is_some_and(|sig| !self.verified(&sig, &image))
                {
                    return fail(ErrorCode::SIGNATURE_INVALID);
                }
                self.restart();
                if !self.ota_fails_to_boot {
                    self.sha256 = sha256(&image);
                    self.ota_pending = true;
                    if let Some(version) = self.ota_version {
                        self.version = version;
                    }
                    if let Some((keys, url)) = self.ota_release.clone() {
                        self.release_keys = keys;
                        self.manifest_url = url;
                    }
                }
                self.ota_image = Some(image);
                Ok((Vec::new(), After::Close(CloseCode::GOING_AWAY)))
            }
            Command::OTA_CONFIRM => {
                empty(&r)?;
                self.ota_pending = false;
                done(Vec::new())
            }
            Command::WIFI_SCAN => {
                let flags = r.u16()?;
                r.end()?;
                if flags & !awp::ScanFlag::START.0 != 0 {
                    return fail(ErrorCode::OUT_OF_RANGE);
                }
                if flags & awp::ScanFlag::START.0 != 0 && p.scan_state != awp::ScanState::SCANNING.0
                {
                    p.scan_state = awp::ScanState::SCANNING.0;
                    p.scan_left = self.scan_polls;
                } else if p.scan_state == awp::ScanState::SCANNING.0 {
                    if p.scan_left == 0 {
                        p.scan_state = if self.networks.is_some() {
                            awp::ScanState::DONE.0
                        } else {
                            awp::ScanState::FAILED.0
                        };
                    } else {
                        p.scan_left -= 1;
                    }
                }
                let mut out = p.scan_state.to_le_bytes().to_vec();
                let networks = match (&self.networks, p.scan_state) {
                    (Some(n), s) if s == awp::ScanState::DONE.0 => n.clone(),
                    _ => Vec::new(),
                };
                out.extend_from_slice(&(networks.len() as u16).to_le_bytes());
                for n in networks {
                    let mut entry = vec![n.rssi as u8, n.security, 6, 0];
                    text(&mut entry, &n.ssid);
                    sized(&mut out, &entry);
                }
                done(out)
            }
            Command::WIFI_AP_STOP => {
                empty(&r)?;
                if self.sta_state == awp::StaState::CONNECTED.0 {
                    self.ap_on = false;
                }
                done(Vec::new())
            }
            Command::RESTART => {
                let mode = r.u16()?;
                let reserved = r.u16()?;
                let timeout = r.u32()?;
                r.end()?;
                if mode > awp::RestartMode::IMMEDIATE.0
                    || reserved != 0
                    || timeout > awp::RESTART_TIMEOUT_MAX_MS
                {
                    return fail(ErrorCode::OUT_OF_RANGE);
                }
                self.restart();
                Ok((Vec::new(), After::Close(CloseCode::GOING_AWAY)))
            }
            Command::GET_EXTENSIONS => {
                empty(&r)?;
                let mut out = (self.extensions.len() as u16).to_le_bytes().to_vec();
                for e in &self.extensions {
                    let mut header = awp::EXT_IMAGE_MAGIC.as_bytes().to_vec();
                    header.resize(awp::EXT_IMAGE_HEAD, 0);
                    text(&mut header, &e.name);
                    let starting = self
                        .ext_starting
                        .as_ref()
                        .is_some_and(|(name, left)| *name == e.name && *left > 0);
                    let (state, reason) = if starting {
                        (awp::WasmState::NOT_STARTED.0, 0)
                    } else {
                        (e.wasm_state, e.wasm_reason)
                    };
                    let mut entry = e.flags.to_le_bytes().to_vec();
                    entry.extend_from_slice(&state.to_le_bytes());
                    entry.extend_from_slice(&reason.to_le_bytes());
                    sized(&mut entry, &header);
                    sized(&mut out, &entry);
                }
                if let Some((_, left)) = &mut self.ext_starting {
                    *left = left.saturating_sub(1);
                }
                done(out)
            }
            Command::GET_EXTENSION_METADATA => {
                let name = r.text()?;
                r.end()?;
                match self.extensions.iter().find(|e| e.name == name) {
                    Some(e) => done(e.metadata.clone()),
                    None => fail(ErrorCode::OUT_OF_RANGE),
                }
            }
            Command::EXT_BEGIN => {
                let size = r.u32()?;
                let sha256: [u8; 32] = r.take(32)?.try_into().unwrap();
                let flags = r.u16()?;
                r.u16()?;
                let signature = r.take(awp::SIGNATURE_LEN)?;
                r.end()?;
                if size == 0 || flags & !awp::SetExtensionFlag::TAB.0 != 0 {
                    return fail(ErrorCode::OUT_OF_RANGE);
                }
                let signature = self.signature(signature)?;
                if signature.is_none()
                    && !matches!(interface, Interface::SERIAL | Interface::AP_BUTTON)
                {
                    return fail(ErrorCode::NOT_PERMITTED);
                }
                if self.ext_free.is_some_and(|free| size > free) {
                    return fail(ErrorCode::NO_SPACE);
                }
                p.install = Some(Upload {
                    size,
                    sha256,
                    flags,
                    signature,
                    data: Vec::new(),
                });
                done(Vec::new())
            }
            Command::EXT_FINISH => {
                empty(&r)?;
                let Some(upload) = p.install.take() else {
                    return Err(Failed::Protocol);
                };
                let image = upload.data;
                if image.len() != upload.size as usize || sha256(&image) != upload.sha256 {
                    return fail(ErrorCode::EXTENSION_INVALID);
                }
                let Some((name, metadata)) = parse_image(&image) else {
                    return fail(ErrorCode::EXTENSION_INVALID);
                };
                let unsigned = match upload.signature {
                    Some(sig) if !self.verified(&sig, &image) => {
                        return fail(ErrorCode::SIGNATURE_INVALID);
                    }
                    Some(_) => 0,
                    None => awp::ExtensionFlag::UNSIGNED.0,
                };
                let flags = upload.flags | unsigned;
                let (wasm_state, wasm_reason) = self.ext_start;
                let installed = name.clone();
                let full = self.extensions.len() >= awp::EXTENSIONS_MAX;
                match self.extensions.iter_mut().find(|e| e.name == name) {
                    Some(e) => {
                        e.flags = (e.flags & !awp::ExtensionFlag::UNSIGNED.0) | unsigned;
                        e.metadata = metadata;
                        e.wasm_state = wasm_state;
                        e.wasm_reason = wasm_reason;
                    }
                    None if full => {
                        return fail(ErrorCode::NO_SPACE);
                    }
                    None => self.extensions.push(FakeExtension {
                        name,
                        flags,
                        wasm_state,
                        wasm_reason,
                        metadata,
                    }),
                }
                self.ext_starting = Some((installed, self.ext_start_reads));
                done(Vec::new())
            }
            Command::EXT_REMOVE => {
                let name = r.text()?;
                r.end()?;
                let before = self.extensions.len();
                self.extensions.retain(|e| e.name != name);
                if self.extensions.len() == before {
                    return fail(ErrorCode::OUT_OF_RANGE);
                }
                done(Vec::new())
            }
            Command::GET_STATUS_LED => {
                empty(&r)?;
                done(self.status_led.to_le_bytes().to_vec())
            }
            Command::SET_STATUS_LED => {
                let mode = r.u16()?;
                r.end()?;
                if awp::StatusLedMode(mode).name().is_none() {
                    return fail(ErrorCode::OUT_OF_RANGE);
                }
                self.status_led = mode;
                done(Vec::new())
            }
            Command::LOCATE => {
                empty(&r)?;
                self.locates += 1;
                done(Vec::new())
            }
            Command::GET_RGB => {
                empty(&r)?;
                let mut out = RGB_MAX_COUNT.to_le_bytes().to_vec();
                for colours in [&self.rgb, &self.rgb_boot] {
                    out.extend_from_slice(&(colours.len() as u16).to_le_bytes());
                    out.extend(colours.iter().flatten());
                }
                done(out)
            }
            Command::SET_RGB => {
                let flags = r.u16()?;
                let count = r.u16()?;
                let colours = (0..count)
                    .map(|_| Ok(r.take(awp::RGB_COLOUR_LEN)?.try_into().unwrap()))
                    .collect::<Result<Vec<[u8; 3]>, Failed>>()?;
                r.end()?;
                let (current, boot) = (awp::RgbFlag::CURRENT.0, awp::RgbFlag::BOOT.0);
                if flags & (current | boot) == 0
                    || flags & !(current | boot) != 0
                    || count == 0
                    || count > RGB_MAX_COUNT
                {
                    return fail(ErrorCode::OUT_OF_RANGE);
                }
                if flags & boot != 0 {
                    if let Some(code) = self.rgb_boot_error {
                        return fail(code);
                    }
                    self.rgb_boot = colours.clone();
                }
                if flags & current != 0 {
                    if self.rgb.len() < colours.len() {
                        self.rgb.resize(colours.len(), [0; 3]);
                    }
                    self.rgb[..colours.len()].copy_from_slice(&colours);
                }
                done(Vec::new())
            }
            _ => Err(Failed::Protocol),
        }
    }

    /// Airfrog restarts: the status LED override is cleared and the boot
    /// colours are applied.
    fn restart(&mut self) {
        self.restarts += 1;
        self.status_led = awp::StatusLedMode::AUTO.0;
        self.rgb = self.rgb_boot.clone();
    }
}

impl Device {
    /// Whether the firmware image starting `image` is older than the running
    /// firmware.  A version in its app description that isn't
    /// MAJOR.MINOR.PATCH counts as older.
    fn older(&self, image: &[u8]) -> bool {
        let field = &image[VERSION_OFFSET..VERSION_OFFSET + VERSION_LEN];
        let end = field.iter().position(|&b| b == 0).unwrap_or(VERSION_LEN);
        let parts: Vec<Option<u32>> = std::str::from_utf8(&field[..end])
            .unwrap_or("")
            .split('.')
            .map(|n| {
                n.parse()
                    .ok()
                    .filter(|_| n.bytes().all(|b| b.is_ascii_digit()))
            })
            .collect();
        let running = self.version.map(u32::from);
        match parts.as_slice() {
            [Some(a), Some(b), Some(c)] => [*a, *b, *c] < running,
            _ => true,
        }
    }
}

/// esp_app_desc_t's version in a firmware image.
const VERSION_OFFSET: usize = 48;
const VERSION_LEN: usize = 32;

/// An extension image's name and metadata, or `None` for an invalid image.
pub fn parse_image(image: &[u8]) -> Option<(String, Vec<u8>)> {
    let u32_at = |at: usize| Some(u32::from_le_bytes(image.get(at..at + 4)?.try_into().ok()?));
    if image.get(..4)? != awp::EXT_IMAGE_MAGIC.as_bytes() {
        return None;
    }
    let meta_at = u32_at(awp::EXT_IMAGE_METADATA_OFFSET_OFFSET)? as usize;
    let meta_len = u32_at(awp::EXT_IMAGE_METADATA_LEN_OFFSET)? as usize;
    let at = awp::EXT_IMAGE_HEAD;
    let len = usize::from(u16::from_le_bytes(image.get(at..at + 2)?.try_into().ok()?));
    let name = String::from_utf8(image.get(at + 2..at + 2 + len)?.to_vec()).ok()?;
    let metadata = image.get(meta_at..meta_at + meta_len)?.to_vec();
    Some((name, metadata))
}

/// Whether `name` follows SET_HOSTNAME's rules.
fn hostname_valid(name: &str) -> bool {
    !name.is_empty()
        && name.len() <= awp::HOSTNAME_MAX
        && !name.starts_with('-')
        && !name.ends_with('-')
        && name.bytes().all(|b| b.is_ascii_alphanumeric() || b == b'-')
}

/// The Interfaces table of `docs/websocket-protocol.md`: what each interface
/// allows.
#[cfg(test)]
mod interfaces {
    use super::*;

    const SECRET: [u8; 32] = [9; 32];

    /// The interfaces in the table's column order.
    const COLUMNS: [Interface; 5] = [
        Interface::STATION,
        Interface::SERIAL,
        Interface::AP,
        Interface::AP_FIRST_SETUP,
        Interface::AP_BUTTON,
    ];

    fn device() -> Device {
        Device {
            release_keys: vec![crate::public_key(&SECRET)],
            ..Device::default()
        }
    }

    fn access(interface: Interface, password: bool) -> Access {
        Access {
            interface,
            session_key: None,
            password,
        }
    }

    /// Whether `command` with `fields` succeeds.  False when it fails with
    /// NOT_PERMITTED.  Other failures panic.
    fn allowed(
        d: &mut Device,
        p: &mut Pending,
        a: Access,
        command: Command,
        fields: &[u8],
    ) -> bool {
        match d.command(p, a, command, fields) {
            Ok(_) => true,
            Err(Failed::Error(ErrorCode::NOT_PERMITTED)) => false,
            Err(Failed::Error(code)) => panic!("{command:?}: {code:?}"),
            Err(Failed::Protocol) => panic!("{command:?}: protocol error"),
        }
    }

    /// A firmware image of `version` for the fake's model.
    fn firmware(version: &str) -> Vec<u8> {
        let mut image = vec![0u8; 1024];
        image[0] = 0xE9;
        let at = IMAGE_HEAD_LEN - 2;
        image[at..at + 2].copy_from_slice(&1u16.to_le_bytes());
        image[VERSION_OFFSET..VERSION_OFFSET + version.len()].copy_from_slice(version.as_bytes());
        image
    }

    /// An extension image without a module.
    fn extension() -> Vec<u8> {
        let mut image = awp::EXT_IMAGE_MAGIC.as_bytes().to_vec();
        image.resize(awp::EXT_IMAGE_HEAD, 0);
        let metadata = br#"{"name":"x"}"#;
        let at = (awp::EXT_IMAGE_HEAD + 3) as u32;
        image[12..16].copy_from_slice(&at.to_le_bytes());
        image[16..20].copy_from_slice(&(metadata.len() as u32).to_le_bytes());
        image[20..24].copy_from_slice(&(at + metadata.len() as u32).to_le_bytes());
        image.extend_from_slice(&[1, 0, b'x']);
        image.extend_from_slice(metadata);
        image
    }

    fn begin(image: &[u8], signed: bool, ext: bool) -> Vec<u8> {
        let mut f = (image.len() as u32).to_le_bytes().to_vec();
        f.extend_from_slice(&sha256(image));
        if ext {
            f.extend_from_slice(&[0; 4]);
        }
        if signed {
            f.extend_from_slice(&crate::signature(&SECRET, image));
        } else {
            f.extend_from_slice(&[0; awp::SIGNATURE_LEN]);
        }
        f
    }

    /// Whether the whole install of `image` succeeds over `interface`.
    fn installs(interface: Interface, image: &[u8], signed: bool, ext: bool) -> bool {
        let (begin_cmd, write, finish) = if ext {
            (Command::EXT_BEGIN, Command::EXT_WRITE, Command::EXT_FINISH)
        } else {
            (Command::OTA_BEGIN, Command::OTA_WRITE, Command::OTA_FINISH)
        };
        let (mut d, mut p, a) = (device(), Pending::default(), access(interface, false));
        let mut write_fields = 0u32.to_le_bytes().to_vec();
        write_fields.extend_from_slice(image);
        allowed(&mut d, &mut p, a, begin_cmd, &begin(image, signed, ext))
            && allowed(&mut d, &mut p, a, write, &write_fields)
            && allowed(&mut d, &mut p, a, finish, &[])
    }

    fn row(name: &str, expected: [bool; 5], test: impl Fn(Interface) -> bool) {
        for (interface, expected) in COLUMNS.into_iter().zip(expected) {
            assert_eq!(test(interface), expected, "{name} over {interface:?}");
        }
    }

    fn settings(recovery: bool) -> Vec<u8> {
        let mut f = vec![0; awp::SETTINGS_LEN];
        let flags = if recovery {
            awp::SettingsFlag::RECOVERY.0
        } else {
            0
        };
        f[4..6].copy_from_slice(&awp::BOOT_WINDOW_AUTO.to_le_bytes());
        f[8..10].copy_from_slice(&flags.to_le_bytes());
        f[12..16].copy_from_slice(&awp::RESCAN_DEFAULT_S.to_le_bytes());
        f[16..18].copy_from_slice(&awp::RESCAN_DEFAULT_DB.to_le_bytes());
        f
    }

    fn texts(items: &[&str]) -> Vec<u8> {
        let mut out = Vec::new();
        for t in items {
            text(&mut out, t);
        }
        out
    }

    #[test]
    fn install_signed_firmware_same_version_or_newer() {
        for version in ["0.3.0", "0.4.0"] {
            for interface in [
                Interface::STATION,
                Interface::AP,
                Interface::AP_FIRST_SETUP,
                Interface::AP_BUTTON,
            ] {
                assert!(installs(interface, &firmware(version), true, false));
            }
        }
    }

    /// The table has no firmware update over serial, where its commands are unknown.
    #[test]
    fn firmware_update_commands_are_unknown_over_serial() {
        let image = firmware("0.4.0");
        for (command, fields) in [
            (Command::OTA_BEGIN, begin(&image, true, false)),
            (Command::OTA_WRITE, 0u32.to_le_bytes().to_vec()),
            (Command::OTA_FINISH, Vec::new()),
            (Command::OTA_CONFIRM, Vec::new()),
        ] {
            let result = device().command(
                &mut Pending::default(),
                access(Interface::SERIAL, false),
                command,
                &fields,
            );
            assert!(matches!(result, Err(Failed::Protocol)), "{command:?}");
        }
    }

    #[test]
    fn install_unsigned_or_older_firmware() {
        for interface in [Interface::STATION, Interface::AP, Interface::AP_FIRST_SETUP] {
            assert!(!installs(interface, &firmware("0.4.0"), false, false));
            assert!(!installs(interface, &firmware("0.2.9"), true, false));
            assert!(!installs(interface, &firmware("v0.4.0"), true, false));
        }
        assert!(installs(
            Interface::AP_BUTTON,
            &firmware("0.4.0"),
            false,
            false
        ));
        assert!(installs(
            Interface::AP_BUTTON,
            &firmware("0.2.9"),
            true,
            false
        ));
    }

    #[test]
    fn install_a_signed_extension() {
        row("signed extension", [true; 5], |i| {
            installs(i, &extension(), true, true)
        });
    }

    #[test]
    fn install_an_unsigned_extension() {
        row(
            "unsigned extension",
            [false, true, false, false, true],
            |i| installs(i, &extension(), false, true),
        );
    }

    #[test]
    fn turn_recovery_on() {
        row("recovery on", [false, true, false, true, true], |i| {
            allowed(
                &mut device(),
                &mut Pending::default(),
                access(i, false),
                Command::SET_SETTINGS,
                &settings(true),
            )
        });
        // Turning it off, or leaving it on, is allowed everywhere.
        row("recovery off", [true; 5], |i| {
            let mut d = Device {
                settings_flags: awp::SettingsFlag::RECOVERY.0,
                ..device()
            };
            let mut p = Pending::default();
            allowed(
                &mut d,
                &mut p,
                access(i, false),
                Command::SET_SETTINGS,
                &settings(true),
            ) && allowed(
                &mut d,
                &mut p,
                access(i, false),
                Command::SET_SETTINGS,
                &settings(false),
            )
        });
    }

    #[test]
    fn set_wifi_sta_without_a_password() {
        let fields = {
            let mut f = vec![0; awp::SET_WIFI_STA_HEAD];
            f.extend_from_slice(&texts(&["home", "password1"]));
            f
        };
        let set = |i, password| {
            allowed(
                &mut device(),
                &mut Pending::default(),
                access(i, password),
                Command::SET_WIFI_STA,
                &fields,
            )
        };
        row(
            "SET_WIFI_STA without a password",
            [true, true, false, false, false],
            |i| set(i, false),
        );
        row("SET_WIFI_STA with a password", [true; 5], |i| set(i, true));
    }

    #[test]
    fn set_wifi_ap() {
        row("SET_WIFI_AP", [false, false, true, true, true], |i| {
            allowed(
                &mut device(),
                &mut Pending::default(),
                access(i, true),
                Command::SET_WIFI_AP,
                &texts(&["frogs", "Lilypads"]),
            )
        });
    }

    #[test]
    fn a_signature_by_another_key_fails_at_begin_everywhere() {
        let image = extension();
        let mut fields = begin(&image, false, true);
        let at = fields.len() - awp::SIGNATURE_LEN;
        fields[at..].copy_from_slice(&crate::signature(&[8; 32], &image));
        for interface in COLUMNS {
            let result = device().command(
                &mut Pending::default(),
                access(interface, false),
                Command::EXT_BEGIN,
                &fields,
            );
            assert!(matches!(
                result,
                Err(Failed::Error(ErrorCode::SIGNATURE_INVALID))
            ));
        }
    }
}
