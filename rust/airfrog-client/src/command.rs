// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! AIRFROG_CMD's commands: Airfrog's own information and settings.

use std::net::{Ipv4Addr, Ipv6Addr};
use std::time::Duration;

use sha2::Sha256;

use crate::schema::*;
use crate::{Airfrog, AirfrogError, put_u16};

type Result<T> = std::result::Result<T, AirfrogError>;

/// The limit on a command's response.
const CMD_TIMEOUT: Duration = Duration::from_secs(10);

/// The limit on OTA_FINISH and EXT_FINISH, which check an image.
const FINISH_TIMEOUT: Duration = Duration::from_secs(30);

/// The settings flags [`Settings`] has a field for.
const SETTINGS_FLAGS: u16 =
    SETTING_RECOVERY | SETTING_WIFI_POWER_SAVE | SETTING_STATUS_LED_DISABLED;

/// GET_HW_INFO's response.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct HwInfo {
    /// Espressif's chip ID, 5 for the ESP32-C3 and 9 for the ESP32-S3.
    pub chip: u16,
    /// The MCU revision: major, minor.
    pub chip_rev: (u8, u8),
    /// Flash size in bytes.
    pub flash: u32,
    /// PSRAM size in bytes.
    pub psram: u32,
    pub mac: [u8; 6],
    /// The Airfrog model's number.
    pub model: u16,
    pub serial: String,
}

/// GET_FW_INFO's response.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct FwInfo {
    /// Major, minor, patch.
    pub version: [u8; 3],
    pub bootloader: u16,
    /// The WAMR version: major, minor, patch.  0 without WASM modules.
    pub wamr: [u8; 3],
    /// The SHA-256 of the running firmware image, as OTA_BEGIN's sha256
    /// covers it.
    pub sha256: [u8; 32],
    /// The abbreviated git commit, empty if none.
    pub commit: String,
    /// The factory app's major, minor, patch.  0.0.0 if it can't be read.
    pub factory_version: [u8; 3],
    /// The factory app's abbreviated git commit, empty if none.
    pub factory_commit: String,
    /// The bootloader's abbreviated git commit, empty if none.
    pub bootloader_commit: String,
}

impl FwInfo {
    /// The version as MAJOR.MINOR.PATCH.
    pub fn version_text(&self) -> String {
        let [a, b, c] = self.version;
        format!("{a}.{b}.{c}")
    }

    /// The factory app's version as MAJOR.MINOR.PATCH.
    pub fn factory_version_text(&self) -> String {
        let [a, b, c] = self.factory_version;
        format!("{a}.{b}.{c}")
    }

    /// The WAMR version as MAJOR.MINOR.PATCH.
    pub fn wamr_text(&self) -> String {
        let [a, b, c] = self.wamr;
        format!("{a}.{b}.{c}")
    }
}

/// HELLO's interface: how a connection reaches Airfrog.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Interface {
    /// The WiFi station, on the home network.
    Station,
    Serial,
    /// The access point.
    Ap,
    /// The access point during first setup.
    ApFirstSetup,
    /// The access point started with the recovery button.
    ApButton,
    Other(u16),
}

impl From<u16> for Interface {
    fn from(v: u16) -> Self {
        match v {
            INTERFACE_STATION => Self::Station,
            INTERFACE_SERIAL => Self::Serial,
            INTERFACE_AP => Self::Ap,
            INTERFACE_AP_FIRST_SETUP => Self::ApFirstSetup,
            INTERFACE_AP_BUTTON => Self::ApButton,
            v => Self::Other(v),
        }
    }
}

/// GET_WIFI_STA's state.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum StaState {
    Disabled,
    Connecting,
    Connected,
    Failed,
    Other(u16),
}

impl From<u16> for StaState {
    fn from(v: u16) -> Self {
        match v {
            STA_DISABLED => Self::Disabled,
            STA_CONNECTING => Self::Connecting,
            STA_CONNECTED => Self::Connected,
            STA_FAILED => Self::Failed,
            v => Self::Other(v),
        }
    }
}

/// GET_WIFI_STA's reason a join failed.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum StaReason {
    None,
    NetworkNotFound,
    WrongPassword,
    Other(u16),
}

impl From<u16> for StaReason {
    fn from(v: u16) -> Self {
        match v {
            0 => Self::None,
            STA_REASON_NETWORK_NOT_FOUND => Self::NetworkNotFound,
            STA_REASON_WRONG_PASSWORD => Self::WrongPassword,
            v => Self::Other(v),
        }
    }
}

/// GET_WIFI_STA's response.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct WifiSta {
    pub state: StaState,
    /// Signal strength in dBm.  0 unless connected.
    pub rssi: i8,
    pub ipv4: Ipv4Addr,
    pub ipv6: Ipv6Addr,
    /// Whether the IPv4 settings are static, not from DHCP.
    pub static_ip: bool,
    /// Whether a WiFi password is saved for the network.
    pub password_saved: bool,
    pub netmask: Ipv4Addr,
    pub gateway: Ipv4Addr,
    pub dns: Ipv4Addr,
    pub reason: StaReason,
    /// The configured network, empty for none.
    pub ssid: String,
}

/// GET_WIFI_AP's response.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct WifiAp {
    pub on: bool,
    /// Connected stations.
    pub stations: u16,
    pub ipv4: Ipv4Addr,
    pub ipv6: Ipv6Addr,
    pub ssid: String,
}

/// GET_HOSTNAME's response.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Hostname {
    /// The hostname in use.  It differs from the configured hostname when
    /// another device already uses the configured hostname over mDNS.
    pub hostname: String,
    pub configured_hostname: String,
}

/// Static IPv4 settings for SET_WIFI_STA.  An unset gateway or DNS server is
/// 0.0.0.0.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct StaticIp {
    pub address: Ipv4Addr,
    pub netmask: Ipv4Addr,
    pub gateway: Ipv4Addr,
    pub dns: Ipv4Addr,
}

/// SET_WIFI_STA's fields.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SetWifiSta {
    pub ssid: String,
    /// The WiFi password, empty for an open network.  `None` retains the
    /// saved password.
    pub password: Option<String>,
    /// `None` for DHCP.
    pub static_ip: Option<StaticIp>,
}

/// GET_SETTINGS's response and SET_SETTINGS's fields.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Settings {
    /// 0 for automatic, otherwise a board ID.
    pub board: u32,
    /// [`BOOT_WINDOW_AUTOMATIC`] for automatic.
    pub boot_window_ms: u16,
    pub change_check_ms: u16,
    pub recovery: bool,
    pub wifi_power_save: bool,
    pub status_led_disabled: bool,
    /// The flags this crate doesn't define, which SET_SETTINGS sends back
    /// unchanged.
    pub other_flags: u16,
    /// The automatic boot window's length.  SET_SETTINGS ignores it.
    pub boot_window_auto_ms: u16,
    pub wifi_rescan_s: u32,
    pub wifi_rescan_db: u16,
}

/// SET_SETTINGS's boot window for the longest of any supported firmware.
pub const BOOT_WINDOW_AUTOMATIC: u16 = BOOT_WINDOW_AUTO;

/// The longest boot window other than automatic.
pub const BOOT_WINDOW_MAX: u16 = BOOT_WINDOW_MAX_MS;

/// The shortest rescan interval other than 0.
pub const RESCAN_MIN: u32 = RESCAN_MIN_S;

/// The largest rescan threshold.
pub const RESCAN_THRESHOLD_MAX: u16 = RESCAN_DB_MAX;

/// GET_BOARDS's entry.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Board {
    pub id: u32,
    /// The target, for example `One ROM` or `Pico`.
    pub target: String,
    /// The board within the target, for example `fire-24-f`.  Empty when the
    /// target has only one board.
    pub name: String,
}

/// A network WIFI_SCAN found.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Network {
    pub rssi: i8,
    pub security: Security,
    pub channel: u8,
    pub ssid: String,
}

/// A network's security.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Security {
    Open,
    Password,
    /// A network Airfrog can't join.
    Unsupported,
}

/// WIFI_SCAN's state.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ScanState {
    None,
    Scanning,
    Done,
    Failed,
}

/// GET_EXTENSIONS's WASM module state.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum WasmState {
    NoModule,
    Running,
    Stopped,
    NotStarted,
    Other(u16),
}

impl From<u16> for WasmState {
    fn from(v: u16) -> Self {
        match v {
            WASM_NO_MODULE => Self::NoModule,
            WASM_RUNNING => Self::Running,
            WASM_STOPPED => Self::Stopped,
            WASM_NOT_STARTED => Self::NotStarted,
            v => Self::Other(v),
        }
    }
}

/// GET_EXTENSIONS's entry.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Extension {
    pub name: String,
    /// The Tab checkbox is ticked.
    pub tab: bool,
    /// Installed without a signature.
    pub unsigned: bool,
    pub wasm_state: WasmState,
    pub wasm_reason: u16,
    /// Whether the module was built for another WAMR version.
    pub other_wamr: bool,
}

/// EXT_BEGIN's flags.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct ExtensionFlags {
    /// Tick the Tab checkbox.
    pub tab: bool,
}

/// GET_RGB's response.  Each colour is red, green and blue, and the first is
/// the on-board LED's.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Rgb {
    /// The most colours SET_RGB accepts.
    pub max_count: u16,
    /// The current RGB LED colours.
    pub colours: Vec<[u8; 3]>,
    /// The boot colours, at least one.
    pub boot_colours: Vec<[u8; 3]>,
}

/// SET_RGB's flags.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct RgbFlags {
    /// Set the current RGB LED colours.
    pub current: bool,
    /// Store the boot colours.
    pub boot: bool,
}

/// Reads a response's fields in order.
struct Fields<'a> {
    p: &'a [u8],
    at: usize,
    response_len: usize,
}

impl<'a> Fields<'a> {
    fn new(p: &'a [u8]) -> Self {
        Self {
            p,
            at: 0,
            response_len: p.len(),
        }
    }

    fn take(&mut self, n: usize) -> Result<&'a [u8]> {
        let bytes = self.p.get(self.at..self.at + n).ok_or_else(|| {
            AirfrogError::InvalidMessage(format!("{}-byte AIRFROG_CMD response", self.response_len))
        })?;
        self.at += n;
        Ok(bytes)
    }

    fn at(p: &'a [u8], at: usize) -> Self {
        Self { at, ..Self::new(p) }
    }

    /// The fields of the next list entry or embedded structure, after its
    /// 2-byte length.  Bytes of it that aren't read are skipped.
    fn sized(&mut self) -> Result<Self> {
        let len = usize::from(self.u16()?);
        Ok(Self {
            p: self.take(len)?,
            at: 0,
            response_len: self.response_len,
        })
    }

    fn u8(&mut self) -> Result<u8> {
        Ok(self.take(1)?[0])
    }

    fn u16(&mut self) -> Result<u16> {
        Ok(u16::from_le_bytes(self.take(2)?.try_into().unwrap()))
    }

    fn u32(&mut self) -> Result<u32> {
        Ok(u32::from_le_bytes(self.take(4)?.try_into().unwrap()))
    }

    fn ipv4(&mut self) -> Result<Ipv4Addr> {
        let b: [u8; 4] = self.take(4)?.try_into().unwrap();
        Ok(Ipv4Addr::from(b))
    }

    fn ipv6(&mut self) -> Result<Ipv6Addr> {
        let b: [u8; 16] = self.take(16)?.try_into().unwrap();
        Ok(Ipv6Addr::from(b))
    }

    fn text(&mut self) -> Result<String> {
        let len = usize::from(self.u16()?);
        Ok(String::from_utf8_lossy(self.take(len)?).into_owned())
    }

    /// A count, then that many colours.
    fn colours(&mut self) -> Result<Vec<[u8; 3]>> {
        let count = self.u16()?;
        (0..count)
            .map(|_| Ok(self.take(RGB_COLOUR_LEN)?.try_into().unwrap()))
            .collect()
    }
}

fn put_text(out: &mut Vec<u8>, text: &str) -> Result<()> {
    let len = u16::try_from(text.len()).map_err(|_| AirfrogError::OutOfRange)?;
    out.extend_from_slice(&len.to_le_bytes());
    out.extend_from_slice(text.as_bytes());
    Ok(())
}

fn text_fields(text: &str) -> Result<Vec<u8>> {
    let mut out = Vec::new();
    put_text(&mut out, text)?;
    Ok(out)
}

/// SET_PASSWORD's fields for `password`, or for removing the password with
/// `None`.  The key is PBKDF2 of the password with a new random salt and
/// `iterations`.  With `session_key`, from a logged-in connection, the key is
/// encrypted with HMAC-SHA256(S, "password" ‖ salt).
fn set_password_fields(
    password: Option<&str>,
    iterations: u32,
    session_key: Option<&[u8; HMAC_LEN]>,
) -> Result<Vec<u8>> {
    use hmac::{Hmac, KeyInit, Mac};
    let mut salt = [0u8; SALT_LEN];
    let mut key = [0u8; KEY_LEN];
    if let Some(password) = password {
        getrandom::fill(&mut salt).map_err(|e| AirfrogError::Io(e.to_string()))?;
        pbkdf2::pbkdf2_hmac::<Sha256>(password.as_bytes(), &salt, iterations, &mut key);
    }
    if let Some(s) = session_key {
        let mut mac = Hmac::<Sha256>::new_from_slice(s).expect("HMAC accepts any key length");
        mac.update(PASSWORD_LABEL.as_bytes());
        mac.update(&salt);
        let pad = mac.finalize().into_bytes();
        key.iter_mut().zip(pad).for_each(|(k, p)| *k ^= p);
    }
    let mut fields = vec![0; SET_PASSWORD_LEN];
    fields[SET_PASSWORD_KEY_OFFSET..SET_PASSWORD_KEY_OFFSET + KEY_LEN].copy_from_slice(&key);
    fields[SET_PASSWORD_SALT_OFFSET..SET_PASSWORD_SALT_OFFSET + SALT_LEN].copy_from_slice(&salt);
    Ok(fields)
}

fn list(response: &[u8]) -> Result<Vec<String>> {
    let mut f = Fields::new(response);
    let count = f.u16()?;
    (0..count).map(|_| f.text()).collect()
}

impl Airfrog {
    /// Sends AIRFROG_CMD `command` with `fields`, and returns the response's
    /// fields.  `timeout` limits the wait for the response.
    pub async fn airfrog_cmd(
        &self,
        command: u16,
        fields: &[u8],
        timeout: Duration,
    ) -> Result<Vec<u8>> {
        let mut request = vec![0; AIRFROG_CMD_HEAD];
        put_u16(&mut request, AIRFROG_CMD_COMMAND_OFFSET, command);
        request.extend_from_slice(fields);
        self.session
            .state()
            .link
            .request(AIRFROG_CMD, &request, timeout)
    }

    async fn cmd(&self, command: u16, fields: &[u8]) -> Result<Vec<u8>> {
        self.airfrog_cmd(command, fields, CMD_TIMEOUT).await
    }

    /// GET_HW_INFO.
    pub async fn hw_info(&self) -> Result<HwInfo> {
        let r = self.cmd(CMD_GET_HW_INFO, &[]).await?;
        let mut f = Fields::new(&r);
        Ok(HwInfo {
            chip: f.u16()?,
            chip_rev: (f.u8()?, f.u8()?),
            flash: f.u32()?,
            psram: f.u32()?,
            mac: f.take(6)?.try_into().unwrap(),
            model: f.u16()?,
            serial: String::from_utf8_lossy(f.take(SERIAL_NUMBER_LEN)?).into_owned(),
        })
    }

    /// GET_FW_INFO.
    pub async fn fw_info(&self) -> Result<FwInfo> {
        let r = self.cmd(CMD_GET_FW_INFO, &[]).await?;
        let mut f = Fields::new(&r);
        let version = f.take(3)?.try_into().unwrap();
        let mut f = Fields::at(&r, FW_INFO_BOOTLOADER_OFFSET);
        let bootloader = f.u16()?;
        let mut f = Fields::at(&r, FW_INFO_WAMR_OFFSET);
        let wamr = f.take(3)?.try_into().unwrap();
        let mut f = Fields::at(&r, FW_INFO_SHA256_OFFSET);
        let sha256 = f.take(32)?.try_into().unwrap();
        let mut f = Fields::at(&r, FW_INFO_HEAD);
        let commit = f.text()?;
        let factory_version = f.take(3)?.try_into().unwrap();
        let factory_commit = f.text()?;
        Ok(FwInfo {
            version,
            bootloader,
            wamr,
            sha256,
            commit,
            factory_version,
            factory_commit,
            bootloader_commit: f.text()?,
        })
    }

    /// GET_WIFI_STA.
    pub async fn wifi_sta(&self) -> Result<WifiSta> {
        let r = self.cmd(CMD_GET_WIFI_STA, &[]).await?;
        let mut f = Fields::new(&r);
        let state = StaState::from(f.u16()?);
        let rssi = f.u8()? as i8;
        f.u8()?;
        Ok(WifiSta {
            state,
            rssi,
            ipv4: f.ipv4()?,
            ipv6: f.ipv6()?,
            static_ip: f.u16()? == IPV4_STATIC,
            password_saved: f.u16()? & STA_PASSWORD != 0,
            netmask: f.ipv4()?,
            gateway: f.ipv4()?,
            dns: f.ipv4()?,
            reason: StaReason::from(f.u16()?),
            ssid: f.text()?,
        })
    }

    /// GET_WIFI_AP.
    pub async fn wifi_ap(&self) -> Result<WifiAp> {
        let r = self.cmd(CMD_GET_WIFI_AP, &[]).await?;
        let mut f = Fields::new(&r);
        Ok(WifiAp {
            on: f.u16()? == AP_ON,
            stations: f.u16()?,
            ipv4: f.ipv4()?,
            ipv6: f.ipv6()?,
            ssid: f.text()?,
        })
    }

    /// SET_WIFI_STA.  Airfrog closes every connection once it has
    /// responded.
    pub async fn set_wifi_sta(&self, sta: &SetWifiSta) -> Result<()> {
        let mut fields = vec![0; SET_WIFI_STA_HEAD];
        let unspecified = StaticIp {
            address: Ipv4Addr::UNSPECIFIED,
            netmask: Ipv4Addr::UNSPECIFIED,
            gateway: Ipv4Addr::UNSPECIFIED,
            dns: Ipv4Addr::UNSPECIFIED,
        };
        let ip = sta.static_ip.as_ref().unwrap_or(&unspecified);
        let mode = if sta.static_ip.is_some() {
            IPV4_STATIC
        } else {
            IPV4_DHCP
        };
        put_u16(&mut fields, SET_WIFI_STA_IPV4_MODE_OFFSET, mode);
        let flags = if sta.password.is_none() {
            SET_STA_KEEP_PASSWORD
        } else {
            0
        };
        put_u16(&mut fields, SET_WIFI_STA_FLAGS_OFFSET, flags);
        for (at, addr) in [
            (SET_WIFI_STA_IPV4_OFFSET, ip.address),
            (SET_WIFI_STA_IPV4_NETMASK_OFFSET, ip.netmask),
            (SET_WIFI_STA_IPV4_GATEWAY_OFFSET, ip.gateway),
            (SET_WIFI_STA_IPV4_DNS_OFFSET, ip.dns),
        ] {
            fields[at..at + 4].copy_from_slice(&addr.octets());
        }
        put_text(&mut fields, &sta.ssid)?;
        put_text(&mut fields, sta.password.as_deref().unwrap_or(""))?;
        self.cmd(CMD_SET_WIFI_STA, &fields).await.map(|_| ())
    }

    /// SET_PASSWORD with the key of `password`, or removes the password with
    /// `None`.  On a logged-in connection the key is encrypted with the
    /// session key.  Airfrog closes every connection once it has responded.
    pub async fn set_password(&self, password: Option<&str>) -> Result<()> {
        let key = self.session.state().link.session_key().copied();
        let fields = set_password_fields(password, self.session.iterations, key.as_ref())?;
        self.cmd(CMD_SET_PASSWORD, &fields).await.map(|_| ())
    }

    /// SET_WIFI_AP: the access point's SSID and WPA password.  Airfrog then
    /// closes the connections over the access point and restarts it.
    pub async fn set_wifi_ap(&self, ssid: &str, password: &str) -> Result<()> {
        let mut fields = Vec::new();
        put_text(&mut fields, ssid)?;
        put_text(&mut fields, password)?;
        self.cmd(CMD_SET_WIFI_AP, &fields).await.map(|_| ())
    }

    /// GET_HOSTNAME.
    pub async fn hostname(&self) -> Result<Hostname> {
        let r = self.cmd(CMD_GET_HOSTNAME, &[]).await?;
        let mut f = Fields::new(&r);
        Ok(Hostname {
            hostname: f.text()?,
            configured_hostname: f.text()?,
        })
    }

    /// LOOKUP_HOSTNAME: the address of another device that uses `hostname`
    /// over mDNS.
    pub async fn lookup_hostname(&self, hostname: &str) -> Result<Option<Ipv4Addr>> {
        let r = self
            .cmd(CMD_LOOKUP_HOSTNAME, &text_fields(hostname)?)
            .await?;
        let address = Fields::new(&r).ipv4()?;
        Ok((!address.is_unspecified()).then_some(address))
    }

    /// SET_HOSTNAME.  Airfrog closes every connection once it has responded.
    pub async fn set_hostname(&self, hostname: &str) -> Result<()> {
        self.cmd(CMD_SET_HOSTNAME, &text_fields(hostname)?)
            .await
            .map(|_| ())
    }

    /// GET_HOST_ALIASES.
    pub async fn host_aliases(&self) -> Result<Vec<String>> {
        list(&self.cmd(CMD_GET_HOST_ALIASES, &[]).await?)
    }

    /// ADD_HOST_ALIAS.
    pub async fn add_host_alias(&self, alias: &str) -> Result<()> {
        self.cmd(CMD_ADD_HOST_ALIAS, &text_fields(alias)?)
            .await
            .map(|_| ())
    }

    /// REMOVE_HOST_ALIAS.
    pub async fn remove_host_alias(&self, alias: &str) -> Result<()> {
        self.cmd(CMD_REMOVE_HOST_ALIAS, &text_fields(alias)?)
            .await
            .map(|_| ())
    }

    /// GET_AUTHORISED_WEBSITES.
    pub async fn authorised_websites(&self) -> Result<Vec<String>> {
        list(&self.cmd(CMD_GET_AUTHORISED_WEBSITES, &[]).await?)
    }

    /// ADD_AUTHORISED_WEBSITE.
    pub async fn add_authorised_website(&self, website: &str) -> Result<()> {
        self.cmd(CMD_ADD_AUTHORISED_WEBSITE, &text_fields(website)?)
            .await
            .map(|_| ())
    }

    /// REMOVE_AUTHORISED_WEBSITE.
    pub async fn remove_authorised_website(&self, website: &str) -> Result<()> {
        self.cmd(CMD_REMOVE_AUTHORISED_WEBSITE, &text_fields(website)?)
            .await
            .map(|_| ())
    }

    /// GET_BOARDS.
    pub async fn boards(&self) -> Result<Vec<Board>> {
        let r = self.cmd(CMD_GET_BOARDS, &[]).await?;
        let mut f = Fields::new(&r);
        let count = f.u16()?;
        (0..count)
            .map(|_| {
                let mut e = f.sized()?;
                Ok(Board {
                    id: e.u32()?,
                    target: e.text()?,
                    name: e.text()?,
                })
            })
            .collect()
    }

    /// GET_SETTINGS.
    pub async fn settings(&self) -> Result<Settings> {
        let r = self.cmd(CMD_GET_SETTINGS, &[]).await?;
        let mut f = Fields::new(&r);
        let board = f.u32()?;
        let boot_window_ms = f.u16()?;
        let change_check_ms = f.u16()?;
        let flags = f.u16()?;
        Ok(Settings {
            board,
            boot_window_ms,
            change_check_ms,
            recovery: flags & SETTING_RECOVERY != 0,
            wifi_power_save: flags & SETTING_WIFI_POWER_SAVE != 0,
            status_led_disabled: flags & SETTING_STATUS_LED_DISABLED != 0,
            other_flags: flags & !SETTINGS_FLAGS,
            boot_window_auto_ms: f.u16()?,
            wifi_rescan_s: f.u32()?,
            wifi_rescan_db: f.u16()?,
        })
    }

    /// SET_SETTINGS.
    pub async fn set_settings(&self, s: &Settings) -> Result<()> {
        let mut fields = vec![0; SETTINGS_LEN];
        fields[SETTINGS_BOARD_OFFSET..SETTINGS_BOARD_OFFSET + 4]
            .copy_from_slice(&s.board.to_le_bytes());
        put_u16(
            &mut fields,
            SETTINGS_BOOT_WINDOW_MS_OFFSET,
            s.boot_window_ms,
        );
        put_u16(
            &mut fields,
            SETTINGS_CHANGE_CHECK_MS_OFFSET,
            s.change_check_ms,
        );
        let mut flags = s.other_flags & !SETTINGS_FLAGS;
        if s.recovery {
            flags |= SETTING_RECOVERY;
        }
        if s.wifi_power_save {
            flags |= SETTING_WIFI_POWER_SAVE;
        }
        if s.status_led_disabled {
            flags |= SETTING_STATUS_LED_DISABLED;
        }
        put_u16(&mut fields, SETTINGS_FLAGS_OFFSET, flags);
        fields[SETTINGS_WIFI_RESCAN_S_OFFSET..SETTINGS_WIFI_RESCAN_S_OFFSET + 4]
            .copy_from_slice(&s.wifi_rescan_s.to_le_bytes());
        put_u16(
            &mut fields,
            SETTINGS_WIFI_RESCAN_DB_OFFSET,
            s.wifi_rescan_db,
        );
        self.cmd(CMD_SET_SETTINGS, &fields).await.map(|_| ())
    }

    /// OTA_BEGIN with `image`'s signature, `None` for an unsigned image, then
    /// OTA_WRITE for each part of `image`.
    pub async fn ota_write(
        &self,
        image: &[u8],
        signature: Option<&[u8; SIGNATURE_LEN]>,
    ) -> Result<()> {
        self.begin_write(
            (CMD_OTA_BEGIN, CMD_OTA_WRITE),
            image,
            &signature.copied().unwrap_or([0; SIGNATURE_LEN]),
        )
        .await
    }

    /// OTA_FINISH.  Airfrog then restarts into the image, which waits for
    /// [`Self::ota_confirm()`] on a new connection.
    pub async fn ota_finish(&self) -> Result<()> {
        match self.airfrog_cmd(CMD_OTA_FINISH, &[], FINISH_TIMEOUT).await {
            // Airfrog closes the connection as it restarts.
            Ok(_) | Err(AirfrogError::Closed(Some(CLOSE_GOING_AWAY))) => Ok(()),
            Err(e) => Err(e),
        }
    }

    /// OTA_CONFIRM.
    pub async fn ota_confirm(&self) -> Result<()> {
        self.cmd(CMD_OTA_CONFIRM, &[]).await.map(|_| ())
    }

    /// BEGIN with `image`'s size, SHA-256 and `fields`, then WRITE for each
    /// part of `image`.
    async fn begin_write(
        &self,
        (begin, write): (u16, u16),
        image: &[u8],
        fields_after: &[u8],
    ) -> Result<()> {
        use sha2::Digest;
        let size = u32::try_from(image.len()).map_err(|_| AirfrogError::OutOfRange)?;
        let mut fields = size.to_le_bytes().to_vec();
        fields.extend_from_slice(&Sha256::digest(image));
        fields.extend_from_slice(fields_after);
        self.cmd(begin, &fields).await?;
        let max = self.max_transfer() as usize;
        for (i, part) in image.chunks(max).enumerate() {
            let mut fields = ((i * max) as u32).to_le_bytes().to_vec();
            fields.extend_from_slice(part);
            self.cmd(write, &fields).await?;
        }
        Ok(())
    }

    /// WIFI_SCAN, starting a scan with `start`.  Returns the state and the
    /// networks found, strongest signal first.
    pub async fn wifi_scan(&self, start: bool) -> Result<(ScanState, Vec<Network>)> {
        let flags = if start { SCAN_START } else { 0 };
        let r = self.cmd(CMD_WIFI_SCAN, &flags.to_le_bytes()).await?;
        let mut f = Fields::new(&r);
        let state = match f.u16()? {
            SCAN_SCANNING => ScanState::Scanning,
            SCAN_DONE => ScanState::Done,
            SCAN_FAILED => ScanState::Failed,
            _ => ScanState::None,
        };
        let count = f.u16()?;
        let networks = (0..count)
            .map(|_| {
                let mut e = f.sized()?;
                let rssi = e.u8()? as i8;
                let security = match e.u8()? {
                    SECURITY_OPEN => Security::Open,
                    SECURITY_PASSWORD => Security::Password,
                    _ => Security::Unsupported,
                };
                let channel = e.u8()?;
                e.u8()?;
                Ok(Network {
                    rssi,
                    security,
                    channel,
                    ssid: e.text()?,
                })
            })
            .collect::<Result<_>>()?;
        Ok((state, networks))
    }

    /// WIFI_AP_STOP.
    pub async fn wifi_ap_stop(&self) -> Result<()> {
        self.cmd(CMD_WIFI_AP_STOP, &[]).await.map(|_| ())
    }

    /// RESET's RESET, with the active pin map's reset pin.  It claims the
    /// target for the operation.
    pub async fn reset(&self) -> Result<()> {
        self.claim(crate::link::CONNECT_TIMEOUT).await?;
        let result = self
            .target_cmd(
                crate::Service::RESET,
                crate::Operation::RESET_RESET,
                &[],
                crate::RESET_TIMEOUT,
            )
            .await;
        self.release();
        result.map(|_| ())
    }

    /// GET_PIN_MAP's board: the board whose pin map is active, 0 for none.
    pub async fn pin_map_board(&self) -> Result<u32> {
        let r = self.cmd(CMD_GET_PIN_MAP, &[]).await?;
        Fields::new(&r).u32()
    }

    /// RESTART: graceful, waiting up to Airfrog's default for the claim to be
    /// released, or immediate.
    pub async fn restart(&self, immediate: bool) -> Result<()> {
        let mut fields = vec![0; RESTART_LEN];
        let mode = if immediate {
            RESTART_IMMEDIATE
        } else {
            RESTART_GRACEFUL
        };
        put_u16(&mut fields, RESTART_MODE_OFFSET, mode);
        self.cmd(CMD_RESTART, &fields).await.map(|_| ())
    }

    /// GET_EXTENSIONS.
    pub async fn extensions(&self) -> Result<Vec<Extension>> {
        let r = self.cmd(CMD_GET_EXTENSIONS, &[]).await?;
        let mut f = Fields::new(&r);
        let count = f.u16()?;
        (0..count)
            .map(|_| {
                let mut e = f.sized()?;
                let flags = e.u16()?;
                let wasm_state = WasmState::from(e.u16()?);
                let wasm_reason = e.u16()?;
                let mut header = e.sized()?;
                header.take(EXT_IMAGE_HEAD)?;
                Ok(Extension {
                    name: header.text()?,
                    tab: flags & EXT_TAB != 0,
                    unsigned: flags & EXT_UNSIGNED != 0,
                    wasm_state,
                    wasm_reason,
                    other_wamr: wasm_reason == WASM_REASON_OTHER_WAMR_VERSION,
                })
            })
            .collect()
    }

    /// GET_EXTENSION_METADATA: the extension metadata, as installed.
    pub async fn extension_metadata(&self, name: &str) -> Result<Vec<u8>> {
        self.cmd(CMD_GET_EXTENSION_METADATA, &text_fields(name)?)
            .await
    }

    /// EXT_BEGIN with `image`'s signature, `None` for an unsigned image,
    /// EXT_WRITE for each part of `image` and EXT_FINISH.
    pub async fn install_extension(
        &self,
        image: &[u8],
        flags: ExtensionFlags,
        signature: Option<&[u8; SIGNATURE_LEN]>,
    ) -> Result<()> {
        let bits = if flags.tab { SET_EXT_TAB } else { 0 };
        let mut fields = bits.to_le_bytes().to_vec();
        fields.extend_from_slice(&[0, 0]);
        fields.extend_from_slice(&signature.copied().unwrap_or([0; SIGNATURE_LEN]));
        self.begin_write((CMD_EXT_BEGIN, CMD_EXT_WRITE), image, &fields)
            .await?;
        self.airfrog_cmd(CMD_EXT_FINISH, &[], FINISH_TIMEOUT)
            .await
            .map(|_| ())
    }

    /// EXT_REMOVE.
    pub async fn remove_extension(&self, name: &str) -> Result<()> {
        self.cmd(CMD_EXT_REMOVE, &text_fields(name)?)
            .await
            .map(|_| ())
    }

    /// GET_STATUS_LED: the status LED override.
    pub async fn status_led(&self) -> Result<StatusLedMode> {
        let r = self.cmd(CMD_GET_STATUS_LED, &[]).await?;
        Ok(StatusLedMode(Fields::new(&r).u16()?))
    }

    /// SET_STATUS_LED.  [`StatusLedMode::AUTO`] clears the override.
    pub async fn set_status_led(&self, mode: StatusLedMode) -> Result<()> {
        let mut fields = vec![0; SET_STATUS_LED_LEN];
        put_u16(&mut fields, SET_STATUS_LED_MODE_OFFSET, mode.0);
        self.cmd(CMD_SET_STATUS_LED, &fields).await.map(|_| ())
    }

    /// LOCATE.
    pub async fn locate(&self) -> Result<()> {
        self.cmd(CMD_LOCATE, &[]).await.map(|_| ())
    }

    /// GET_RGB.
    pub async fn rgb(&self) -> Result<Rgb> {
        let r = self.cmd(CMD_GET_RGB, &[]).await?;
        let mut f = Fields::new(&r);
        Ok(Rgb {
            max_count: f.u16()?,
            colours: f.colours()?,
            boot_colours: f.colours()?,
        })
    }

    /// SET_RGB with `colours`, each red, green and blue, starting with the
    /// on-board LED's.  Storing the boot colours fails with
    /// [`AirfrogError::NoSpace`] when Airfrog's settings storage is full.
    pub async fn set_rgb(&self, flags: RgbFlags, colours: &[[u8; 3]]) -> Result<()> {
        let count = u16::try_from(colours.len()).map_err(|_| AirfrogError::OutOfRange)?;
        let mut bits = 0;
        if flags.current {
            bits |= RGB_CURRENT;
        }
        if flags.boot {
            bits |= RGB_BOOT;
        }
        let mut fields = vec![0; SET_RGB_HEAD];
        put_u16(&mut fields, SET_RGB_FLAGS_OFFSET, bits);
        put_u16(&mut fields, SET_RGB_COUNT_OFFSET, count);
        fields.extend(colours.iter().flatten());
        self.cmd(CMD_SET_RGB, &fields).await.map(|_| ())
    }
}

/// An extension image's header, which Airfrog reads.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ExtensionImage {
    pub name: String,
    /// The model the module is compiled for, 0 without a module.
    pub model: u16,
    /// The WAMR version the module is compiled for, 0 without a module.
    pub wamr: [u8; 3],
    metadata: std::ops::Range<usize>,
    end: usize,
}

impl ExtensionImage {
    /// The header of `image`, or `None` when it doesn't have the magic, or
    /// its metadata or module isn't inside it.
    pub fn parse(image: &[u8]) -> Option<Self> {
        let mut f = Fields::new(image);
        if f.take(4).ok()? != EXT_IMAGE_MAGIC.as_bytes() {
            return None;
        }
        let at = |offset: usize| Fields::at(image, offset);
        let model = at(EXT_IMAGE_MODEL_OFFSET).u16().ok()?;
        let wamr = at(EXT_IMAGE_WAMR_OFFSET).take(3).ok()?.try_into().ok()?;
        let range = |start_at: usize, len_at: usize| -> Option<std::ops::Range<usize>> {
            let start = at(start_at).u32().ok()? as usize;
            let end = start.checked_add(at(len_at).u32().ok()? as usize)?;
            (end <= image.len()).then_some(start..end)
        };
        let metadata = range(
            EXT_IMAGE_METADATA_OFFSET_OFFSET,
            EXT_IMAGE_METADATA_LEN_OFFSET,
        )?;
        let module = range(EXT_IMAGE_MODULE_OFFSET_OFFSET, EXT_IMAGE_MODULE_LEN_OFFSET)?;
        let mut f = at(EXT_IMAGE_HEAD);
        let name = f.text().ok()?;
        let end = f.at.max(metadata.end).max(module.end);
        Some(Self {
            name,
            model,
            wamr,
            metadata,
            end,
        })
    }

    /// The image's length: the end of its name, its metadata or its module,
    /// whichever is last.  A signed file's signature block follows it.
    pub fn end(&self) -> usize {
        self.end
    }

    /// The WAMR version as MAJOR.MINOR.PATCH.
    pub fn wamr_text(&self) -> String {
        let [a, b, c] = self.wamr;
        format!("{a}.{b}.{c}")
    }

    /// The extension metadata in `image`.
    pub fn metadata<'a>(&self, image: &'a [u8]) -> &'a [u8] {
        &image[self.metadata.clone()]
    }
}
