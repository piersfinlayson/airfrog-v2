// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! A client for the [Airfrog](https://airfrog.org) WebSocket Protocol, specified
//! in [websocket-protocol.md](https://github.com/piersfinlayson/airfrog-v2/blob/main/docs/websocket-protocol.md).
//!
//! ```rust,no_run
//! # use airfrog_client::{Airfrog, AirfrogError, Service, TargetInfo};
//! # use std::time::Duration;
//! # #[tokio::main]
//! # async fn main() -> Result<(), AirfrogError> {
//! let airfrog = Airfrog::connect("airfrog.local", Some("password")).await?;
//! // Held so that no other client takes the target during the reboot.
//! airfrog.claim(Duration::from_secs(5)).await?;
//! let result = async {
//!     airfrog.reset_boot().await?;
//!     let boot_rom = airfrog
//!         .wait_for_target(Duration::from_secs(5), |t| {
//!             t.offers(Service::PICOBOOT_RP2350_SWD)
//!         })
//!         .await?;
//!     program(&airfrog, boot_rom).await
//! }
//! .await;
//! airfrog.release();
//! # result
//! # }
//! # async fn program(_: &Airfrog, _: Option<TargetInfo>) -> Result<(), AirfrogError> {
//! #     Ok(())
//! # }
//! ```

use std::net::{IpAddr, Ipv4Addr};
use std::sync::{Arc, Mutex, MutexGuard, Weak};
use std::time::{Duration, Instant};

#[allow(unused_imports)]
use log::{debug, info, trace, warn};

mod command;
mod error;
mod link;
mod schema;
mod serial;
mod target;

pub use command::{
    BOOT_WINDOW_AUTOMATIC, BOOT_WINDOW_MAX, Board, Extension, ExtensionFlags, ExtensionImage,
    FwInfo, Hostname, HwInfo, Interface, Network, RESCAN_MIN, RESCAN_THRESHOLD_MAX, Rgb, RgbFlags,
    ScanState, Security, SetWifiSta, Settings, StaReason, StaState, StaticIp, WasmState, WifiAp,
    WifiSta,
};
pub use error::AirfrogError;
pub use schema::{
    AUTHORISED_WEBSITE_MAX, AUTHORISED_WEBSITES_MAX, HOST_ALIAS_MAX, HOST_ALIASES_MAX,
    HOSTNAME_MAX, LABEL_MAX, RELEASE_KEY_LEN, SIGNATURE_LEN, SSID_MAX, SWD_RESPONDED,
    SWD_SECURE_ACCESS, SWD_SECURE_STATE, WIFI_PASSWORD_MAX, WIFI_PASSWORD_MIN,
};
pub use schema::{
    Firmware, IdentifyFlag, IdentifyResult, Operation, PinLevel, Service, StatusLedMode,
    TargetState,
};
pub use serial::{LogLine, SerialLines, SerialPort};
pub use target::{ResetPins, TargetInfo};

use link::{CONNECT_TIMEOUT, Link, Transport};
use schema::{
    CLAIM, IDENTIFY, IDENTIFY_COUNT_OFFSET, IDENTIFY_FLAGS_OFFSET, IDENTIFY_HEAD,
    IDENTIFY_RESPONSE_COUNT_OFFSET, IDENTIFY_RESPONSE_HEAD, TARGET_CMD, TARGET_CMD_HEAD,
    TARGET_CMD_OPERATION_OFFSET, TARGET_CMD_SERVICE_OFFSET,
};

type Result<T> = std::result::Result<T, AirfrogError>;

/// The limit on IDENTIFY, which runs identification.
const IDENTIFY_TIMEOUT: Duration = Duration::from_secs(15);

/// The limit on a RESET operation.  Each of its times is at most 10 s.
pub(crate) const RESET_TIMEOUT: Duration = Duration::from_secs(35);

/// How often a wait for a TARGET renews a claim.  Airfrog ends a claim 10 s
/// after it was last renewed.
const CLAIM_RENEWAL: Duration = Duration::from_secs(2);

/// A logged-in connection to Airfrog.  Clones share the connection, which
/// closes when the last clone is dropped.
#[derive(Clone)]
pub struct Airfrog {
    session: Arc<Session>,
}

impl std::fmt::Debug for Airfrog {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("Airfrog")
            .field("host", &self.session.host)
            .field("max_transfer", &self.session.max_transfer)
            .finish_non_exhaustive()
    }
}

struct Session {
    host: String,
    revision: u16,
    max_transfer: u32,
    /// HELLO's PBKDF2 iterations.
    iterations: u32,
    /// HELLO's PASSWORD flag.
    password: bool,
    interface: Interface,
    release_keys: Vec<[u8; RELEASE_KEY_LEN]>,
    manifest_url: String,
    state: Mutex<SessionState>,
}

struct SessionState {
    link: Box<dyn Transport>,
    /// Claims held through [`Airfrog::claim()`].
    claims: usize,
}

impl Session {
    fn state(&self) -> MutexGuard<'_, SessionState> {
        self.state.lock().unwrap_or_else(|e| e.into_inner())
    }
}

/// Reads `session` every `interval` while no request is in progress, until
/// the connection closes or is dropped.
fn read_while_idle(session: Weak<Session>, interval: Duration) {
    loop {
        std::thread::sleep(interval);
        let Some(session) = session.upgrade() else {
            return;
        };
        let mut state = session.state();
        if state.link.closed().is_some() {
            return;
        }
        state.link.read_idle();
    }
}

impl Airfrog {
    /// Opens a connection to Airfrog, logs in when Airfrog has a password and
    /// reads the first TARGET.
    ///
    /// - `host` - Airfrog's hostname, its hostname with `.local` or its IP
    ///   address, with `:port` when it isn't 80.
    /// - `password` - Airfrog's password.  Ignored when Airfrog doesn't have
    ///   one.
    ///
    /// When Airfrog has a password and `password` is `None` the connection
    /// closes with [`AirfrogError::PasswordRequired`].  When HELLO's PBKDF2
    /// iterations is below airfrog-site's `MIN_ITERATIONS` it closes without
    /// logging in, with [`AirfrogError::IterationsTooLow`].
    pub async fn connect(host: &str, password: Option<&str>) -> Result<Self> {
        let (link, hello) = Link::login(host, password)?;
        let max_transfer = hello.max_transfer;
        Ok(Self::new(host, Box::new(link), &hello, max_transfer))
    }

    /// Opens a connection to Airfrog over serial, which doesn't log in.
    /// HELLO is sent until Airfrog responds, for up to `timeout`.
    ///
    /// - `name` - the port's name, which [`Self::host()`] returns.
    /// - `log` - receives each line of Airfrog's log while the connection is
    ///   open.
    ///
    /// Only [`Self::target()`], [`Self::wait_for_target()`] and the commands
    /// [`Self::airfrog_cmd()`] sends are available, and the other target
    /// requests and the firmware update commands aren't.
    pub async fn serial(
        name: &str,
        port: Box<dyn SerialPort>,
        log: LogLine,
        timeout: Duration,
    ) -> Result<Self> {
        let (link, hello) = serial::Link::open(port, log, timeout)?;
        let max_transfer = serial::Link::max_transfer(hello.max_transfer);
        Ok(Self::new(name, Box::new(link), &hello, max_transfer))
    }

    /// Opens a connection to Airfrog and reads HELLO without logging in, and
    /// the first TARGET when Airfrog doesn't have a password.  Over the
    /// access point started with the recovery button,
    /// [`Self::set_password()`] then sets a new password without the old
    /// one, unencrypted.  Airfrog with a password allows no other request
    /// before LOGIN.
    pub async fn connect_without_login(host: &str) -> Result<Self> {
        let (mut link, hello) = Link::open_without_login(host)?;
        if !hello.password() {
            link.first_target(&mut (Instant::now() + CONNECT_TIMEOUT))?;
        }
        let max_transfer = hello.max_transfer;
        Ok(Self::new(host, Box::new(link), &hello, max_transfer))
    }

    fn new(host: &str, link: Box<dyn Transport>, hello: &link::Hello, max_transfer: u32) -> Self {
        let interval = link.idle_read();
        let session = Arc::new(Session {
            host: host.to_string(),
            revision: hello.revision,
            max_transfer,
            iterations: hello.iterations,
            password: hello.password(),
            interface: Interface::from(hello.interface),
            release_keys: hello.keys.clone(),
            manifest_url: hello.manifest_url.clone(),
            state: Mutex::new(SessionState { link, claims: 0 }),
        });
        let idle = Arc::downgrade(&session);
        std::thread::spawn(move || read_while_idle(idle, interval));
        Self { session }
    }

    /// The host the connection was opened with.
    pub fn host(&self) -> &str {
        &self.session.host
    }

    /// HELLO's AWP revision.
    pub fn revision(&self) -> u16 {
        self.session.revision
    }

    /// HELLO's max_transfer: the most data a TARGET_CMD request or response
    /// can contain.
    pub fn max_transfer(&self) -> u32 {
        self.session.max_transfer
    }

    /// Whether Airfrog had a password when the connection opened.
    pub fn has_password(&self) -> bool {
        self.session.password
    }

    /// HELLO's interface: how this connection reaches Airfrog.
    pub fn interface(&self) -> Interface {
        self.session.interface
    }

    /// HELLO's release keys, Ed25519 public keys, the release key first.
    pub fn release_keys(&self) -> &[[u8; RELEASE_KEY_LEN]] {
        &self.session.release_keys
    }

    /// HELLO's manifest_url: the address of the Airfrog manifest.
    pub fn manifest_url(&self) -> &str {
        &self.session.manifest_url
    }

    /// Whether the connection is closed.
    pub fn is_closed(&self) -> bool {
        self.session.state().link.closed().is_some()
    }

    /// The last TARGET Airfrog sent, after reading what has arrived.  Over
    /// serial TARGET is requested first, and when that request fails this is
    /// the last TARGET received.
    pub fn target(&self) -> TargetInfo {
        let mut state = self.session.state();
        if let Err(e) = state.link.update_target() {
            debug!("TARGET request failed: {e}");
        }
        state.link.target()
    }

    /// Waits up to `timeout` for a TARGET that meets `condition`, and returns
    /// it.  The last TARGET already sent counts.  `None` when none arrived in
    /// time.  Over serial TARGET is requested until then. Each request is
    /// limited to 5 s whatever `timeout` is, and one Airfrog doesn't answer
    /// fails with `Timeout` and closes the connection.
    ///
    /// The wait renews a claim this connection holds.  It fails with
    /// [`AirfrogError::Busy`] when another client or an extension has taken
    /// the claim.
    pub async fn wait_for_target(
        &self,
        timeout: Duration,
        condition: impl Fn(&TargetInfo) -> bool,
    ) -> Result<Option<TargetInfo>> {
        let deadline = Instant::now() + timeout;
        let mut renewed: Option<Instant> = None;
        loop {
            let interval = {
                let mut state = self.session.state();
                state.link.update_target()?;
                if condition(&state.link.target()) {
                    return Ok(Some(state.link.target()));
                }
                if let Some(e) = state.link.closed() {
                    return Err(e.clone());
                }
                if state.claims > 0
                    && Instant::now() < deadline
                    && renewed.is_none_or(|at| at.elapsed() >= CLAIM_RENEWAL)
                {
                    match state.link.request(CLAIM, &[], CONNECT_TIMEOUT) {
                        // The claim continues while a graceful RESTART waits.
                        Ok(_) | Err(AirfrogError::Restarting) => renewed = Some(Instant::now()),
                        Err(e) => return Err(e),
                    }
                }
                state.link.target_interval()
            };
            let remaining = deadline.saturating_duration_since(Instant::now());
            if remaining.is_zero() {
                return Ok(None);
            }
            std::thread::sleep(remaining.min(interval));
        }
    }

    /// Adds one to this connection's claims.  The first sends CLAIM and waits
    /// up to `timeout` for its response.  Each claim is ended by one
    /// [`Self::release()`].
    pub async fn claim(&self, timeout: Duration) -> Result<()> {
        let mut state = self.session.state();
        if state.claims == 0 {
            state.link.request(CLAIM, &[], timeout)?;
        }
        state.claims += 1;
        Ok(())
    }

    /// Ends one claim.  The last sends RELEASE without waiting for its
    /// response.
    pub fn release(&self) {
        let mut state = self.session.state();
        match state.claims {
            0 => warn!("Airfrog claim released more times than it was claimed"),
            1 => {
                state.claims = 0;
                state.link.release();
            }
            _ => state.claims -= 1,
        }
    }

    /// Sends TARGET_CMD to `service`'s `operation` with `fields`, and returns
    /// the response's fields.  `timeout` limits the wait for the response.
    ///
    /// Where this connection holds a claim and Airfrog has ended it, CLAIM
    /// and the command are sent again, once.
    pub async fn target_cmd(
        &self,
        service: Service,
        operation: Operation,
        fields: &[u8],
        timeout: Duration,
    ) -> Result<Vec<u8>> {
        let mut request = vec![0; TARGET_CMD_HEAD];
        put_u16(&mut request, TARGET_CMD_SERVICE_OFFSET, service.0);
        put_u16(&mut request, TARGET_CMD_OPERATION_OFFSET, operation.0);
        request.extend_from_slice(fields);

        let mut state = self.session.state();
        match state.link.request(TARGET_CMD, &request, timeout) {
            Err(AirfrogError::NotClaimed) if state.claims > 0 => {
                debug!("Airfrog ended the claim, claiming again");
                state.link.request(CLAIM, &[], timeout)?;
                state.link.request(TARGET_CMD, &request, timeout)
            }
            response => response,
        }
    }

    /// Resets the target into its bootloader with RESET's RESET_BOOT, which
    /// uses the active pin map's reset and boot pins.  It claims the target
    /// for the operation.
    ///
    /// Airfrog sends TARGET with state IDENTIFYING before the response, and
    /// TARGET again once identification completes.  See
    /// [`Self::wait_for_target()`].
    pub async fn reset_boot(&self) -> Result<()> {
        self.claim(CONNECT_TIMEOUT).await?;
        let result = self
            .target_cmd(
                Service::RESET,
                Operation::RESET_RESET_BOOT,
                &[],
                RESET_TIMEOUT,
            )
            .await;
        self.release();
        result.map(|_| ())
    }

    /// Makes Airfrog identify the target at once with IDENTIFY, checking each
    /// of `firmware` over its own protocol, in order, and returns a result for
    /// each.  `flags` are [`IdentifyFlag`]'s bits.  It claims the target for
    /// the request.
    ///
    /// Airfrog sends the new TARGET before the response.
    pub async fn identify(
        &self,
        flags: IdentifyFlag,
        firmware: &[Firmware],
    ) -> Result<Vec<IdentifyResult>> {
        let count = u16::try_from(firmware.len()).map_err(|_| AirfrogError::OutOfRange)?;
        let mut request = vec![0; IDENTIFY_HEAD];
        put_u16(&mut request, IDENTIFY_FLAGS_OFFSET, flags.0);
        put_u16(&mut request, IDENTIFY_COUNT_OFFSET, count);
        for id in firmware {
            request.extend_from_slice(&id.0.to_le_bytes());
        }

        self.claim(CONNECT_TIMEOUT).await?;
        let response = self
            .session
            .state()
            .link
            .request(IDENTIFY, &request, IDENTIFY_TIMEOUT);
        self.release();
        let response = response?;

        let count_at = IDENTIFY_RESPONSE_COUNT_OFFSET..IDENTIFY_RESPONSE_COUNT_OFFSET + 2;
        let results = response
            .get(IDENTIFY_RESPONSE_HEAD..IDENTIFY_RESPONSE_HEAD + 2 * firmware.len())
            .filter(|_| response[count_at] == count.to_le_bytes())
            .ok_or_else(|| {
                AirfrogError::InvalidMessage(format!("{}-byte IDENTIFY response", response.len()))
            })?;
        Ok(results
            .as_chunks::<2>()
            .0
            .iter()
            .map(|r| IdentifyResult(u16::from_le_bytes(*r)))
            .collect())
    }

    /// Resets the target with RESET's RESET_PINS, using the pins, levels and
    /// timings in `pins`.  It claims the target for the operation.  RESET_PINS
    /// is supported whatever Airfrog's pin map.
    ///
    /// Airfrog sends TARGET as for [`Self::reset_boot()`].
    pub async fn reset_pins(&self, pins: &ResetPins) -> Result<()> {
        let fields = pins.fields()?;
        self.claim(CONNECT_TIMEOUT).await?;
        let result = self
            .target_cmd(
                Service::RESET,
                Operation::RESET_RESET_PINS,
                &fields,
                RESET_TIMEOUT,
            )
            .await;
        self.release();
        result.map(|_| ())
    }
}

/// Writes `value` little-endian at `at`.
pub(crate) fn put_u16(buf: &mut [u8], at: usize, value: u16) {
    buf[at..at + 2].copy_from_slice(&value.to_le_bytes());
}

/// The mDNS service Airfrog advertises.
const MDNS_SERVICE: &str = "_http._tcp.local.";

/// The start of Airfrog's mDNS instance name, in lower case.
const MDNS_INSTANCE: &str = "airfrog";

/// The TXT item of Airfrog's mDNS service with its configured hostname.
const MDNS_TXT_HOSTNAME: &str = "hostname";

/// An Airfrog found on the local network.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct FoundAirfrog {
    /// Airfrog's hostname in use, ending `.local`.
    pub hostname: String,
    /// The hostname Airfrog advertises as configured, without `.local`.
    /// None from firmware that doesn't advertise it.
    pub configured_hostname: Option<String>,
    /// Airfrog's IP address.
    pub address: IpAddr,
}

/// Finds Airfrogs on the local network through mDNS, listening for `time`.
/// Sorted by hostname.
pub fn discover(time: Duration) -> Result<Vec<FoundAirfrog>> {
    use mdns_sd::{ServiceDaemon, ServiceEvent};

    let mdns = ServiceDaemon::new().map_err(|e| AirfrogError::Discover(e.to_string()))?;
    let events = mdns
        .browse(MDNS_SERVICE)
        .map_err(|e| AirfrogError::Discover(e.to_string()))?;

    let deadline = Instant::now() + time;
    let mut found: Vec<FoundAirfrog> = Vec::new();
    loop {
        let remaining = deadline.saturating_duration_since(Instant::now());
        if remaining.is_zero() {
            break;
        }
        let Ok(event) = events.recv_timeout(remaining) else {
            break;
        };
        let ServiceEvent::ServiceResolved(service) = event else {
            continue;
        };
        if !service.fullname.to_lowercase().starts_with(MDNS_INSTANCE) {
            continue;
        }
        // Airfrog's addresses are IPv4.
        let Some(address) = service
            .addresses
            .iter()
            .map(|ip| ip.to_ip_addr())
            .find(IpAddr::is_ipv4)
        else {
            continue;
        };
        debug!("mDNS found {} at {address}", service.fullname);
        if found.iter().all(|f| f.address != address) {
            found.push(FoundAirfrog {
                hostname: service.host.trim_end_matches('.').to_string(),
                configured_hostname: service
                    .get_property_val_str(MDNS_TXT_HOSTNAME)
                    .map(str::to_string),
                address,
            });
        }
    }
    if let Err(e) = mdns.shutdown() {
        debug!("mDNS shutdown failed: {e}");
    }

    found.sort_by(|a, b| a.hostname.cmp(&b.hostname));
    Ok(found)
}

/// Looks up `hostname.local` over mDNS, waiting up to `time`. Returns the
/// device's IPv4 address, or None if no device answers.
pub fn resolve_hostname(hostname: &str, time: Duration) -> Result<Option<Ipv4Addr>> {
    use mdns_sd::{HostnameResolutionEvent, ServiceDaemon};

    let mdns = ServiceDaemon::new().map_err(|e| AirfrogError::Discover(e.to_string()))?;
    let events = mdns
        .resolve_hostname(&format!("{hostname}.local."), Some(time.as_millis() as u64))
        .map_err(|e| AirfrogError::Discover(e.to_string()))?;

    let deadline = Instant::now() + time;
    let mut address = None;
    while address.is_none() {
        let remaining = deadline.saturating_duration_since(Instant::now());
        let Ok(event) = events.recv_timeout(remaining) else {
            break;
        };
        match event {
            HostnameResolutionEvent::AddressesFound(_, found) => {
                address = found.iter().find_map(|ip| match ip.to_ip_addr() {
                    IpAddr::V4(v4) => Some(v4),
                    IpAddr::V6(_) => None,
                });
            }
            HostnameResolutionEvent::SearchTimeout(_) => break,
            _ => {}
        }
    }
    if let Err(e) = mdns.shutdown() {
        debug!("mDNS shutdown failed: {e}");
    }
    Ok(address)
}
