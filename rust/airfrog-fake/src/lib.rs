// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! A fake Airfrog for testing Airfrog WebSocket Protocol clients.
//!
//! It checks each message it receives as Airfrog does, and closes the
//! connection on an invalid one. Over each [`Config::interface`] it permits the
//! requests Airfrog does.
//!
//! Its target is a PICOBOOT device with flash and RAM that executes READ, WRITE,
//! FLASH_ERASE, REBOOT and REBOOT2.

/// The AWP constants the fake uses.
pub use airfrog_ext_api::awp;

mod device;
mod serial;

pub use serial::SerialDevice;

pub use device::{Device, FakeExtension, FakeNetwork, IMAGE_HEAD_LEN, RGB_MAX_COUNT, parse_image};

use awp::{
    ErrorCode, Firmware, HeaderFlag, HelloFlag, IdentifyResult, Interface, MessageType, Operation,
    Service, TargetFwFlag, TargetState, TargetSwd,
};
use hmac::{Hmac, KeyInit, Mac};
use sha2::Sha256;
use std::collections::BTreeMap;
use std::net::{TcpListener, TcpStream};
use std::sync::{Arc, Mutex, MutexGuard};
use std::thread::JoinHandle;
use std::time::{Duration, Instant};
use tungstenite::handshake::server::{ErrorResponse, Request, Response};
use tungstenite::protocol::CloseFrame;
use tungstenite::protocol::frame::coding::CloseCode;
use tungstenite::{Message, WebSocket};

type HmacSha256 = Hmac<Sha256>;

/// The PICOBOOT status codes the fake returns.
pub const STATUS_OK: u32 = 0;
pub const STATUS_INVALID_ADDRESS: u32 = 4;

const FLASH_START: u32 = 0x1000_0000;
const FLASH_END: u32 = 0x1200_0000;
const SECTOR: u32 = 4096;
const ERASE_BLOCK: u32 = 0x10000;

/// How often a connection waiting for a request checks for a TARGET to send.
const IDLE_INTERVAL: Duration = Duration::from_millis(10);

/// TARGET's fields.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Target {
    pub state: u16,
    pub swd: u16,
    pub targetid: u32,
    pub firmware: u32,
    pub fw_flags: u16,
    /// (service, operation) pairs, ascending.
    pub services: Vec<(u16, u16)>,
}

impl Target {
    /// Identification in progress: RESET and GPIO only.
    pub fn identifying() -> Self {
        Self {
            state: TargetState::IDENTIFYING.0,
            swd: 0,
            targetid: 0,
            firmware: Firmware::NONE.0,
            fw_flags: 0,
            services: vec![
                (Service::RESET.0, Operation::RESET_RESET_PINS.0),
                (Service::GPIO.0, Operation::ALL.0),
            ],
        }
    }

    /// Nothing found on the target.
    pub fn nothing() -> Self {
        Self {
            state: TargetState::IDENTIFIED.0,
            swd: TargetSwd::CHECKED.0,
            ..Self::identifying()
        }
    }

    /// One ROM running, reached over ORICP.
    pub fn one_rom_running() -> Self {
        Self {
            state: TargetState::IDENTIFIED.0,
            swd: swd(TargetSwd::ALL),
            targetid: 0x0004_0927,
            firmware: Firmware::ONE_ROM.0,
            fw_flags: TargetFwFlag::RUNNING.0,
            services: vec![
                (Service::RESET.0, Operation::ALL.0),
                (Service::SWD_MEMORY.0, Operation::ALL.0),
                (Service::PICOBOOT_ORICP.0, Operation::ALL.0),
                (Service::RBCP_ORICP.0, Operation::ALL.0),
                (Service::GPIO.0, Operation::ALL.0),
            ],
        }
    }

    /// One ROM's RP2350 in its boot ROM.
    pub fn rp2350_boot_rom() -> Self {
        Self {
            state: TargetState::IDENTIFIED.0,
            swd: swd(TargetSwd::ALL),
            targetid: 0x0004_0927,
            firmware: Firmware::ONE_ROM.0,
            fw_flags: 0,
            services: vec![
                (Service::RESET.0, Operation::ALL.0),
                (Service::SWD_MEMORY.0, Operation::ALL.0),
                (Service::PICOBOOT_RP2350_SWD.0, Operation::ALL.0),
                (Service::GPIO.0, Operation::ALL.0),
            ],
        }
    }

    /// An RP2040 in its boot ROM.
    pub fn rp2040_boot_rom() -> Self {
        Self {
            state: TargetState::IDENTIFIED.0,
            swd: swd(&[
                TargetSwd::CHECKED,
                TargetSwd::RESPONDED,
                TargetSwd::DEBUG_ENABLED,
                TargetSwd::MEMORY,
            ]),
            targetid: 0x0100_2927,
            firmware: Firmware::NONE.0,
            fw_flags: 0,
            services: vec![
                (Service::RESET.0, Operation::ALL.0),
                (Service::SWD_MEMORY.0, Operation::ALL.0),
                (Service::GPIO.0, Operation::ALL.0),
                (Service::PICOBOOT_RP2040_SWD.0, Operation::ALL.0),
            ],
        }
    }

    fn supports(&self, service: Service, operation: Operation) -> bool {
        self.services
            .iter()
            .any(|&(s, op)| s == service.0 && (op == Operation::ALL.0 || op == operation.0))
    }

    fn payload(&self) -> Vec<u8> {
        let mut p = Vec::new();
        p.extend_from_slice(&self.state.to_le_bytes());
        p.extend_from_slice(&self.swd.to_le_bytes());
        p.extend_from_slice(&self.targetid.to_le_bytes());
        p.extend_from_slice(&self.firmware.to_le_bytes());
        p.extend_from_slice(&self.fw_flags.to_le_bytes());
        p.extend_from_slice(&((self.services.len() * awp::SERVICE_ENTRY_LEN) as u16).to_le_bytes());
        for (s, op) in &self.services {
            p.extend_from_slice(&s.to_le_bytes());
            p.extend_from_slice(&op.to_le_bytes());
        }
        p
    }
}

/// A failure for one TARGET_CMD COMMAND.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Fault {
    /// ERROR with this code.
    Error(u16),
    /// A response with this PICOBOOT status and no IN data.
    Status(u32),
    /// The connection closes without a response.
    Close,
}

/// How the fake behaves.
#[derive(Debug, Clone)]
pub struct Config {
    /// Airfrog's password.  `None` for none.
    pub password: Option<String>,
    pub iterations: u32,
    /// The interface HELLO reports, which sets what Airfrog allows.
    pub interface: Interface,
    pub max_transfer: u32,
    /// The connections the fake accepts.  They share its state and may be
    /// open at the same time.
    pub connections: usize,
    pub target: Target,
    /// CLAIMs answered with BUSY before one succeeds.
    pub busy_claims: usize,
    /// The extension name BUSY reports, empty for a client.
    pub busy_holder: String,
    /// CLAIMs answered with RESTARTING, after any answered with BUSY.
    pub restarting_claims: usize,
    /// Faults for TARGET_CMD COMMANDs, by their index from 0.
    pub faults: Vec<(usize, Fault)>,
    /// The claim ends before the TARGET_CMD with this index from 0, as after
    /// 10 s without a claim request.
    pub claim_ends_before: Option<usize>,
    /// TARGET changes to this after the request with this index from 0 is
    /// answered.
    pub change_target_after: Option<(usize, Target)>,
    /// How long a failed login blocks the next.  A login in that time is
    /// closed with 4007 and the whole seconds left.
    pub login_block: Duration,
    /// The target after a reset into firmware.
    pub running_target: Target,
    /// The target IDENTIFY finds when it lists One ROM, for example a One
    /// ROM built with SWD disabled.  `None` for no response.
    pub identify_finds: Option<Target>,
    /// Whether REBOOT and REBOOT2 reset the target.  When false they succeed
    /// and TARGET doesn't change.
    pub reboots: bool,
    /// Whether responses have RESPONSE set.  False sends them without
    /// RESPONSE.
    pub response_flag: bool,
    /// EXT_NOTIFY from extension `notify` is sent before the response to the
    /// request with this index from 0.
    pub notify_before: Option<usize>,
    /// Airfrog's own state, for AIRFROG_CMD.
    pub device: Device,
    /// SWD_MEMORY's READ and WRITE fault at this address and above.  Memory
    /// that isn't written reads as the low byte of its address.
    pub memory_fault_from: Option<u32>,
    /// The time in milliseconds to erase each 64 KB of flash.  A
    /// FLASH_ERASE whose time passes its request's timeout_ms erases the
    /// blocks done by then and fails with TRANSFER_FAILED, as Airfrog's does.
    /// 0 for instant erases.
    pub erase_block_ms: u32,
    /// How long a claim lasts after the last request that renews it.
    pub claim_lasts: Duration,
    /// How long after a reset or reboot the target is identified.  TARGET
    /// shows identification in progress until then.
    pub boot_delay: Duration,
}

impl Default for Config {
    fn default() -> Self {
        Self {
            password: None,
            iterations: 100_000,
            interface: Interface::STATION,
            max_transfer: awp::MAX_TRANSFER_MIN as u32,
            connections: 1,
            target: Target::rp2350_boot_rom(),
            busy_claims: 0,
            busy_holder: String::new(),
            restarting_claims: 0,
            faults: Vec::new(),
            claim_ends_before: None,
            change_target_after: None,
            login_block: Duration::from_secs(1),
            running_target: Target::one_rom_running(),
            identify_finds: None,
            reboots: true,
            response_flag: true,
            notify_before: None,
            device: Device::default(),
            memory_fault_from: None,
            erase_block_ms: 0,
            claim_lasts: Duration::from_secs(10),
            boot_delay: Duration::ZERO,
        }
    }
}

/// A request the fake received.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Received {
    pub kind: u16,
    /// AIRFROG_CMD's command, otherwise 0.
    pub command: u16,
    /// TARGET_CMD's service and operation, otherwise 0.
    pub service: u16,
    pub operation: u16,
    /// A COMMAND's PICOBOOT bCmdId and dTransferLength.
    pub picoboot: Option<(u8, u32)>,
    /// TARGET_CMD's fields.
    pub fields: Vec<u8>,
}

/// The fake's record, available once every connection has closed.
#[derive(Debug, Clone, Default)]
pub struct Record {
    pub received: Vec<Received>,
    /// The close code the fake sent on each connection it closed.
    pub closes: Vec<u16>,
    /// The target's TARGET at the end.
    pub target: Option<Target>,
    /// Airfrog's own state at the end.
    pub device: Device,
    /// The connection, by its index from 0, each time one claimed the target
    /// while it didn't hold the claim.
    pub claims: Vec<usize>,
    flash: BTreeMap<u32, u8>,
}

impl Record {
    /// The request types received, in order.
    pub fn kinds(&self) -> Vec<u16> {
        self.received.iter().map(|r| r.kind).collect()
    }

    /// Flash from `addr`, `len` bytes.  Erased flash is 0xFF.
    pub fn flash(&self, addr: u32, len: u32) -> Vec<u8> {
        (addr..addr + len)
            .map(|a| *self.flash.get(&a).unwrap_or(&0xFF))
            .collect()
    }
}

/// A running fake.
pub struct Fake {
    host: String,
    server: Arc<Mutex<Server>>,
    handle: JoinHandle<()>,
}

impl Fake {
    /// Listens on 127.0.0.1 and serves `config.connections` connections on
    /// a thread.
    pub fn start(config: Config) -> Self {
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let host = listener.local_addr().unwrap().to_string();
        let connections = config.connections;
        let server = Arc::new(Mutex::new(Server::new(config)));
        let shared = server.clone();
        let handle = std::thread::spawn(move || {
            let mut threads = Vec::new();
            for id in 0..connections {
                let Ok((stream, _)) = listener.accept() else {
                    break;
                };
                let server = shared.clone();
                threads.push(std::thread::spawn(move || serve(&server, id, stream)));
            }
            for thread in threads {
                thread.join().unwrap();
            }
        });
        Self {
            host,
            server,
            handle,
        }
    }

    /// `host:port` to connect to.
    pub fn host(&self) -> &str {
        &self.host
    }

    /// The connection, by its index from 0, that holds the claim.
    pub fn claim_holder(&self) -> Option<usize> {
        lock(&self.server).claim_holder()
    }

    /// Answers each later CLAIM with RESTARTING, as while a graceful RESTART
    /// waits.
    pub fn restart_waiting(&self) {
        lock(&self.server).restarting_left = usize::MAX;
    }

    /// Waits for every connection to close and returns what the fake saw.
    pub fn finish(self) -> Record {
        self.handle.join().unwrap();
        let server = lock(&self.server);
        let mut record = server.record.clone();
        record.target = Some(server.target.clone());
        record.device = server.device.clone();
        record.flash = server.memory.clone();
        record
    }
}

fn lock(server: &Mutex<Server>) -> MutexGuard<'_, Server> {
    server.lock().unwrap_or_else(|e| e.into_inner())
}

/// The public half of the Ed25519 key `secret`.
pub fn public_key(secret: &[u8; 32]) -> [u8; awp::RELEASE_KEY_LEN] {
    ed25519_dalek::SigningKey::from_bytes(secret)
        .verifying_key()
        .to_bytes()
}

/// minisign's legacy signature of `data` by the Ed25519 key `secret`: `Ed`,
/// the key ID, which is the public key's first 8 bytes, and the signature.
pub fn signature(secret: &[u8; 32], data: &[u8]) -> [u8; awp::SIGNATURE_LEN] {
    use ed25519_dalek::Signer;
    let key = ed25519_dalek::SigningKey::from_bytes(secret);
    let mut out = [0; awp::SIGNATURE_LEN];
    out[..2].copy_from_slice(b"Ed");
    out[2..10].copy_from_slice(&key.verifying_key().to_bytes()[..8]);
    out[10..].copy_from_slice(&key.sign(data).to_bytes());
    out
}

/// TARGET's swd with these bits set.
fn swd(bits: &[TargetSwd]) -> u16 {
    bits.iter().fold(0, |swd, bit| swd | bit.0)
}

pub(crate) fn mac(key: &[u8], parts: &[&[u8]]) -> [u8; awp::HMAC_LEN] {
    let mut m = HmacSha256::new_from_slice(key).unwrap();
    for p in parts {
        m.update(p);
    }
    m.finalize().into_bytes().into()
}

struct Server {
    config: Config,
    device: Device,
    pending: device::Pending,
    /// The password's salt and key, `None` without a password.
    credential: Option<([u8; awp::SALT_LEN], [u8; awp::KEY_LEN])>,
    target: Target,
    record: Record,
    memory: BTreeMap<u32, u8>,
    busy_left: usize,
    restarting_left: usize,
    login_blocked_until: Option<std::time::Instant>,
    commands: usize,
    target_cmds: usize,
    requests: usize,
    /// The claim's holder and when it was last renewed.
    claim: Option<(usize, Instant)>,
}

/// One connection's state.
struct Conn {
    id: usize,
    ws: WebSocket<TcpStream>,
    rx: u64,
    tx: u64,
    key: Option<[u8; awp::HMAC_LEN]>,
    k: Option<[u8; awp::KEY_LEN]>,
    ns: [u8; awp::NONCE_LEN],
    logged_in: bool,
    /// The target after [`Config::boot_delay`], and when.
    booting: Option<(Instant, Target)>,
    /// The flags a response has: RESPONSE, or 0 without
    /// [`Config::response_flag`].
    response_flag: u16,
}

/// Why a connection ends.
enum End {
    Closed,
    Code(awp::CloseCode),
    /// A close code with its reason text.
    Reason(awp::CloseCode, String),
}

impl Server {
    fn new(config: Config) -> Self {
        let credential = config.password.as_ref().map(|password| {
            let salt = [0x5a; awp::SALT_LEN];
            let mut k = [0u8; awp::KEY_LEN];
            pbkdf2::pbkdf2_hmac::<Sha256>(password.as_bytes(), &salt, config.iterations, &mut k);
            (salt, k)
        });
        Self {
            device: config.device.clone(),
            pending: device::Pending::default(),
            credential,
            target: config.target.clone(),
            busy_left: config.busy_claims,
            restarting_left: config.restarting_claims,
            login_blocked_until: None,
            config,
            record: Record::default(),
            memory: BTreeMap::new(),
            commands: 0,
            target_cmds: 0,
            requests: 0,
            claim: None,
        }
    }

    fn claim_holder(&self) -> Option<usize> {
        self.claim
            .filter(|(_, at)| at.elapsed() < self.config.claim_lasts)
            .map(|(id, _)| id)
    }

    fn holds(&self, c: &Conn) -> bool {
        self.claim_holder() == Some(c.id)
    }

    /// Opens a connection: sends HELLO, and TARGET without a password.
    fn open(&mut self, id: usize, stream: TcpStream) -> Option<Conn> {
        #[allow(clippy::result_large_err)]
        let callback = |req: &Request, mut resp: Response| -> Result<Response, ErrorResponse> {
            let offered = req
                .headers()
                .get("Sec-WebSocket-Protocol")
                .and_then(|v| v.to_str().ok())
                .is_some_and(|v| v.split(',').any(|p| p.trim() == awp::SUBPROTOCOL));
            if !offered {
                let mut e = ErrorResponse::new(None);
                *e.status_mut() = tungstenite::http::StatusCode::BAD_REQUEST;
                return Err(e);
            }
            resp.headers_mut()
                .insert("Sec-WebSocket-Protocol", awp::SUBPROTOCOL.parse().unwrap());
            Ok(resp)
        };
        let ws = tungstenite::accept_hdr(stream, callback).ok()?;
        let mut ns = [0u8; awp::NONCE_LEN];
        ns.iter_mut()
            .enumerate()
            .for_each(|(i, b)| *b = (i as u8).wrapping_mul(37).wrapping_add(self.requests as u8));
        let mut c = Conn {
            id,
            ws,
            rx: 0,
            tx: 0,
            key: None,
            k: None,
            ns,
            logged_in: false,
            booting: None,
            response_flag: if self.config.response_flag {
                HeaderFlag::RESPONSE.0
            } else {
                0
            },
        };

        let (flags, ns_salt) = match self.credential {
            Some((salt, k)) => {
                c.k = Some(k);
                (HelloFlag::PASSWORD.0, (c.ns, salt))
            }
            // ns and salt are zero without a password, and iterations isn't.
            None => {
                c.logged_in = true;
                (0, ([0; awp::NONCE_LEN], [0; awp::SALT_LEN]))
            }
        };
        let hello = self.device.hello(
            flags,
            self.config.max_transfer,
            ns_salt,
            self.config.iterations,
            self.config.interface,
        );
        c.send(MessageType::HELLO, &hello).ok()?;
        if c.logged_in {
            c.send(MessageType::TARGET, &self.target.payload()).ok()?;
        }
        Some(c)
    }

    /// Sends the TARGET due after [`Config::boot_delay`].
    fn booted(&mut self, c: &mut Conn) -> Result<(), End> {
        if c.booting
            .as_ref()
            .is_none_or(|(at, _)| Instant::now() < *at)
        {
            return Ok(());
        }
        if let Some((_, target)) = c.booting.take() {
            self.target = target;
            c.send(MessageType::TARGET, &self.target.payload())?;
        }
        Ok(())
    }

    /// Starts identification of `target`, the target after a reset or reboot.
    fn boot(&mut self, c: &mut Conn, target: Target) -> Result<(), End> {
        c.booting = Some((Instant::now() + self.config.boot_delay, target));
        self.booted(c)
    }

    /// Answers one request.
    fn next(&mut self, c: &mut Conn, bytes: &[u8]) -> Result<(), End> {
        if bytes.len() < awp::HEADER_LEN {
            return Err(End::Code(awp::CloseCode::PROTOCOL_ERROR));
        }
        let kind = MessageType(u16::from_le_bytes([
            bytes[awp::TYPE_OFFSET],
            bytes[awp::TYPE_OFFSET + 1],
        ]));
        let counter = u64::from_le_bytes(
            bytes[awp::COUNTER_OFFSET..awp::HMAC_OFFSET]
                .try_into()
                .unwrap(),
        );
        let payload = &bytes[awp::HEADER_LEN..];
        if counter != c.rx + 1 {
            return Err(End::Code(awp::CloseCode::BAD_COUNTER_OR_HMAC));
        }
        if let Some(key) = &c.key
            && mac(
                key,
                &[
                    &[awp::DIRECTION_CLIENT],
                    &bytes[..awp::HMAC_OFFSET],
                    payload,
                ],
            )[..]
                != bytes[awp::HMAC_OFFSET..awp::HEADER_LEN]
        {
            return Err(End::Code(awp::CloseCode::BAD_COUNTER_OR_HMAC));
        }
        c.rx = counter;

        let mut received = Received {
            kind: kind.0,
            command: 0,
            service: 0,
            operation: 0,
            picoboot: None,
            fields: Vec::new(),
        };
        if kind == MessageType::IDENTIFY {
            received.fields = payload.to_vec();
        }
        if kind == MessageType::AIRFROG_CMD && payload.len() >= awp::AIRFROG_CMD_HEAD {
            received.command = u16::from_le_bytes([payload[0], payload[1]]);
            received.fields = payload[awp::AIRFROG_CMD_HEAD..].to_vec();
        }
        if kind == MessageType::TARGET_CMD && payload.len() >= awp::TARGET_CMD_HEAD {
            let (service, operation) = target_cmd_ids(payload);
            received.service = service.0;
            received.operation = operation.0;
            received.fields = payload[awp::TARGET_CMD_HEAD..].to_vec();
            if received.fields.len() >= awp::PICOBOOT_HEAD {
                let packet = picoboot_packet(&received.fields);
                let len = u32::from_le_bytes(packet[12..16].try_into().unwrap());
                received.picoboot = Some((packet[8], len));
            }
        }
        self.record.received.push(received);

        if !c.logged_in {
            let set_password = kind == MessageType::AIRFROG_CMD
                && payload.len() >= awp::AIRFROG_CMD_HEAD
                && payload[..2] == awp::Command::SET_PASSWORD.0.to_le_bytes();
            return match kind {
                MessageType::LOGIN => self.login(c, payload),
                // Over the recovery button's access point SET_PASSWORD is
                // allowed before LOGIN.
                _ if set_password && self.config.interface == Interface::AP_BUTTON => {
                    self.airfrog_cmd(c, payload)
                }
                _ if set_password => c.send_error(ErrorCode::NOT_PERMITTED),
                _ => Err(End::Code(awp::CloseCode::PROTOCOL_ERROR)),
            };
        }

        let index = self.requests;
        self.requests += 1;
        if self.config.notify_before == Some(index) {
            let mut notify = 6u16.to_le_bytes().to_vec();
            notify.extend_from_slice(b"notify\x01\x02");
            c.send(MessageType::EXT_NOTIFY, &notify)?;
        }
        match kind {
            MessageType::TARGET if payload.is_empty() => {
                c.respond(MessageType::TARGET, &self.target.payload())?
            }
            MessageType::CLAIM if payload.is_empty() => {
                if self.busy_left > 0 {
                    self.busy_left -= 1;
                    let extension = self.config.busy_holder.as_bytes();
                    let mut detail = ErrorCode::BUSY.0.to_le_bytes().to_vec();
                    detail.extend_from_slice(&(extension.len() as u16).to_le_bytes());
                    detail.extend_from_slice(extension);
                    c.respond(MessageType::ERROR, &detail)?;
                } else if self.restarting_left > 0 {
                    self.restarting_left -= 1;
                    c.send_error(ErrorCode::RESTARTING)?;
                } else if self.claim_holder().is_some_and(|id| id != c.id) {
                    let mut detail = ErrorCode::BUSY.0.to_le_bytes().to_vec();
                    detail.extend_from_slice(&0u16.to_le_bytes());
                    c.respond(MessageType::ERROR, &detail)?;
                } else {
                    if !self.holds(c) {
                        self.record.claims.push(c.id);
                    }
                    self.claim = Some((c.id, Instant::now()));
                    c.respond(MessageType::CLAIM, &[])?;
                }
            }
            MessageType::RELEASE if payload.is_empty() => {
                if self.claim.is_some_and(|(id, _)| id == c.id) {
                    self.claim = None;
                }
                // A client sends its next request only after this response.
                std::thread::sleep(Duration::from_millis(30));
                if c.message_waiting() {
                    return Err(End::Code(awp::CloseCode::PROTOCOL_ERROR));
                }
                c.respond(MessageType::RELEASE, &[])?;
            }
            MessageType::TARGET_CMD => self.target_cmd(c, payload)?,
            MessageType::IDENTIFY => self.identify(c, payload)?,
            MessageType::AIRFROG_CMD => self.airfrog_cmd(c, payload)?,
            _ => return Err(End::Code(awp::CloseCode::PROTOCOL_ERROR)),
        }

        if let Some((after, target)) = &self.config.change_target_after
            && *after == index
        {
            self.target = target.clone();
            c.send(MessageType::TARGET, &self.target.payload())?;
        }
        Ok(())
    }

    fn login(&mut self, c: &mut Conn, payload: &[u8]) -> Result<(), End> {
        if payload.len() != awp::LOGIN_LEN {
            return Err(End::Code(awp::CloseCode::PROTOCOL_ERROR));
        }
        let k = c.k.expect("a password is set");
        let nc = &payload[awp::LOGIN_NC_OFFSET..awp::LOGIN_PROOF_OFFSET];
        let now = std::time::Instant::now();
        if let Some(until) = self.login_blocked_until
            && now < until
        {
            let seconds = (until - now).as_millis().div_ceil(1000);
            return Err(End::Reason(
                awp::CloseCode::LOGIN_BLOCKED,
                seconds.to_string(),
            ));
        }
        if mac(&k, &[awp::LOGIN_LABEL.as_bytes(), &c.ns, nc])[..]
            != payload[awp::LOGIN_PROOF_OFFSET..]
        {
            self.login_blocked_until = Some(now + self.config.login_block);
            return Err(End::Code(awp::CloseCode::LOGIN_FAILED));
        }
        c.respond(
            MessageType::LOGIN,
            &mac(&k, &[awp::PROOF_LABEL.as_bytes(), &c.ns, nc]),
        )?;
        c.key = Some(mac(&k, &[awp::SESSION_LABEL.as_bytes(), &c.ns, nc]));
        c.logged_in = true;
        c.send(MessageType::TARGET, &self.target.payload())
    }

    fn target_cmd(&mut self, c: &mut Conn, payload: &[u8]) -> Result<(), End> {
        if payload.len() < awp::TARGET_CMD_HEAD {
            return Err(End::Code(awp::CloseCode::PROTOCOL_ERROR));
        }
        let (service, operation) = target_cmd_ids(payload);
        let fields = &payload[awp::TARGET_CMD_HEAD..];

        let cmd_index = self.target_cmds;
        self.target_cmds += 1;
        if self.config.claim_ends_before == Some(cmd_index) {
            self.claim = None;
        }

        if !self.target.supports(service, operation) {
            return c.send_error(ErrorCode::NOT_OFFERED);
        }
        if (service, operation) != (Service::SWD_MEMORY, Operation::SWD_MEMORY_READ) {
            if !self.holds(c) {
                return c.send_error(ErrorCode::NOT_CLAIMED);
            }
            self.claim = Some((c.id, Instant::now()));
        }
        match (service, operation) {
            (Service::RESET, Operation::RESET_RESET | Operation::RESET_RESET_BOOT)
                if fields.is_empty() =>
            {
                self.reset(c, operation == Operation::RESET_RESET_BOOT)
            }
            // A boot pin is set unless its 8 bytes are zero.
            (Service::RESET, Operation::RESET_RESET_PINS)
                if fields.len() == awp::RESET_PINS_LEN =>
            {
                let boot_pin = &fields[awp::RESET_PINS_BOOT_PIN_OFFSET..][..awp::PIN_NAME_LEN];
                self.reset(c, boot_pin.iter().any(|&b| b != 0))
            }
            (Service::SWD_MEMORY, Operation::SWD_MEMORY_READ)
                if fields.len() == awp::SWD_READ_LEN =>
            {
                self.swd_read(c, fields)
            }
            (Service::SWD_MEMORY, Operation::SWD_MEMORY_WRITE)
                if fields.len() >= awp::SWD_WRITE_HEAD =>
            {
                self.swd_write(c, fields)
            }
            (Service::PICOBOOT_RP2350_SWD, Operation::PICOBOOT_RP2350_SWD_COMMAND)
            | (Service::PICOBOOT_ORICP, Operation::PICOBOOT_ORICP_COMMAND)
            | (Service::PICOBOOT_RP2040_SWD, Operation::PICOBOOT_RP2040_SWD_COMMAND) => {
                self.command(c, fields)
            }
            (Service::PICOBOOT_RP2350_SWD, Operation::PICOBOOT_RP2350_SWD_INTERFACE_RESET)
            | (Service::PICOBOOT_ORICP, Operation::PICOBOOT_ORICP_INTERFACE_RESET)
            | (Service::PICOBOOT_RP2040_SWD, Operation::PICOBOOT_RP2040_SWD_INTERFACE_RESET)
                if fields.is_empty() =>
            {
                c.respond(MessageType::TARGET_CMD, &[])
            }
            _ => Err(End::Code(awp::CloseCode::PROTOCOL_ERROR)),
        }
    }

    fn airfrog_cmd(&mut self, c: &mut Conn, payload: &[u8]) -> Result<(), End> {
        if payload.len() < awp::AIRFROG_CMD_HEAD {
            return Err(End::Code(awp::CloseCode::PROTOCOL_ERROR));
        }
        let command = awp::Command(u16::from_le_bytes([payload[0], payload[1]]));
        let access = device::Access {
            interface: self.config.interface,
            session_key: c.key,
            password: self.credential.is_some(),
        };
        match self.device.command(
            &mut self.pending,
            access,
            command,
            &payload[awp::AIRFROG_CMD_HEAD..],
        ) {
            Ok((response, after)) => {
                c.respond(MessageType::AIRFROG_CMD, &response)?;
                match after {
                    device::After::Nothing => Ok(()),
                    device::After::Close(code) => Err(End::Code(code)),
                    device::After::Password(salt, key) => {
                        self.credential = if key == [0; awp::KEY_LEN] {
                            None
                        } else {
                            Some((salt, key))
                        };
                        Err(End::Code(awp::CloseCode::PASSWORD_CHANGED))
                    }
                }
            }
            Err(device::Failed::Error(code)) => c.send_error(code),
            Err(device::Failed::Protocol) => Err(End::Code(awp::CloseCode::PROTOCOL_ERROR)),
        }
    }

    /// SWD_MEMORY's READ of the target's memory, which faults from
    /// [`Config::memory_fault_from`].
    fn swd_read(&mut self, c: &mut Conn, fields: &[u8]) -> Result<(), End> {
        let u32_at = |at: usize| u32::from_le_bytes(fields[at..at + 4].try_into().unwrap());
        let address = u32_at(awp::SWD_READ_ADDRESS_OFFSET);
        let length = u32_at(awp::SWD_READ_LENGTH_OFFSET);
        let at = awp::SWD_READ_WIDTH_OFFSET;
        let width = u32::from(u16::from_le_bytes([fields[at], fields[at + 1]]));
        if !matches!(width, 1 | 2 | 4)
            || address % width != 0
            || length % width != 0
            || length == 0
            || length > self.config.max_transfer
        {
            return c.send_error(ErrorCode::OUT_OF_RANGE);
        }
        if self
            .config
            .memory_fault_from
            .is_some_and(|f| address.saturating_add(length) > f)
        {
            return c.send_error(ErrorCode::MEMORY_FAULT);
        }
        let data: Vec<u8> = (address..address + length)
            .map(|a| *self.memory.get(&a).unwrap_or(&(a as u8)))
            .collect();
        c.respond(MessageType::TARGET_CMD, &data)
    }

    /// SWD_MEMORY's WRITE to the target's memory, which faults from
    /// [`Config::memory_fault_from`].  The bytes before the fault are written.
    fn swd_write(&mut self, c: &mut Conn, fields: &[u8]) -> Result<(), End> {
        let address = u32::from_le_bytes(
            fields[awp::SWD_WRITE_ADDRESS_OFFSET..][..4]
                .try_into()
                .unwrap(),
        );
        let at = awp::SWD_WRITE_WIDTH_OFFSET;
        let width = u32::from(u16::from_le_bytes([fields[at], fields[at + 1]]));
        let data = &fields[awp::SWD_WRITE_HEAD..];
        let length = data.len() as u32;
        if !matches!(width, 1 | 2 | 4)
            || !address.is_multiple_of(width)
            || !length.is_multiple_of(width)
            || length == 0
            || length > self.config.max_transfer
        {
            return c.send_error(ErrorCode::OUT_OF_RANGE);
        }
        let fault = self.config.memory_fault_from;
        for (a, b) in (address..).zip(data) {
            if fault.is_some_and(|f| a >= f) {
                return c.send_error(ErrorCode::MEMORY_FAULT);
            }
            self.memory.insert(a, *b);
        }
        c.respond(MessageType::TARGET_CMD, &[])
    }

    fn identify(&mut self, c: &mut Conn, payload: &[u8]) -> Result<(), End> {
        if payload.len() < awp::IDENTIFY_HEAD {
            return Err(End::Code(awp::CloseCode::PROTOCOL_ERROR));
        }
        let at = awp::IDENTIFY_COUNT_OFFSET;
        let count = usize::from(u16::from_le_bytes([payload[at], payload[at + 1]]));
        if payload.len() != awp::IDENTIFY_HEAD + size_of::<Firmware>() * count {
            return Err(End::Code(awp::CloseCode::PROTOCOL_ERROR));
        }
        if !self.holds(c) {
            return c.send_error(ErrorCode::NOT_CLAIMED);
        }
        self.claim = Some((c.id, Instant::now()));
        let listed: Vec<u32> = payload[awp::IDENTIFY_HEAD..]
            .chunks(size_of::<Firmware>())
            .map(|f| u32::from_le_bytes(f.try_into().unwrap()))
            .collect();
        // One ROM is the only firmware with an own-protocol check.
        if listed.iter().any(|&f| f != Firmware::ONE_ROM.0) || listed.len() > 1 {
            return c.send_error(ErrorCode::OUT_OF_RANGE);
        }
        let mut results = Vec::new();
        results.extend_from_slice(&(count as u16).to_le_bytes());
        if count == 1 {
            let found = self.config.identify_finds.clone();
            let result = if found.is_some() {
                IdentifyResult::MATCHED
            } else {
                IdentifyResult::NO_RESPONSE
            };
            results.extend_from_slice(&result.0.to_le_bytes());
            if let Some(target) = found {
                self.target = target;
            }
        }
        c.send(MessageType::TARGET, &self.target.payload())?;
        c.respond(MessageType::IDENTIFY, &results)
    }

    /// A reset through RESET, into the boot ROM where `boot`.
    fn reset(&mut self, c: &mut Conn, boot: bool) -> Result<(), End> {
        self.target = Target::identifying();
        c.send(MessageType::TARGET, &self.target.payload())?;
        c.respond(MessageType::TARGET_CMD, &[])?;
        let target = if boot {
            Target::rp2350_boot_rom()
        } else {
            self.config.running_target.clone()
        };
        self.boot(c, target)
    }

    fn command(&mut self, c: &mut Conn, fields: &[u8]) -> Result<(), End> {
        if fields.len() < awp::PICOBOOT_HEAD {
            return Err(End::Code(awp::CloseCode::PROTOCOL_ERROR));
        }
        let packet = picoboot_packet(fields);
        let out = &fields[awp::PICOBOOT_HEAD..];
        let token = u32::from_le_bytes(packet[4..8].try_into().unwrap());
        let cmd_id = packet[8];
        let len = u32::from_le_bytes(packet[12..16].try_into().unwrap());
        let args = &packet[16..32];
        let arg = |i: usize| u32::from_le_bytes(args[i * 4..i * 4 + 4].try_into().unwrap());
        let is_in = cmd_id & 0x80 != 0;
        let expected_out = if is_in { 0 } else { len as usize };
        if out.len() != expected_out {
            return Err(End::Code(awp::CloseCode::PROTOCOL_ERROR));
        }
        if len > self.config.max_transfer {
            return c.send_error(ErrorCode::OUT_OF_RANGE);
        }

        let index = self.commands;
        self.commands += 1;
        let fault = self
            .config
            .faults
            .iter()
            .find(|(i, _)| *i == index)
            .map(|(_, f)| f.clone());
        let status = |code: u32| {
            let mut s = Vec::with_capacity(awp::PICOBOOT_STATUS_LEN);
            s.extend_from_slice(&token.to_le_bytes());
            s.extend_from_slice(&code.to_le_bytes());
            s.push(cmd_id);
            s.extend_from_slice(&[0; 7]);
            s
        };
        match fault {
            Some(Fault::Error(code)) => return c.send_error(ErrorCode(code)),
            Some(Fault::Status(code)) => return c.respond(MessageType::TARGET_CMD, &status(code)),
            Some(Fault::Close) => return Err(End::Closed),
            None => {}
        }

        let mut response = status(STATUS_OK);
        let mut reboot = None;
        match cmd_id {
            // FLASH_ERASE
            0x03 => {
                let (addr, size) = (arg(0), arg(1));
                if addr % SECTOR != 0 || size % SECTOR != 0 || !in_flash(addr, size) {
                    return c.respond(MessageType::TARGET_CMD, &status(STATUS_INVALID_ADDRESS));
                }
                let timeout_ms = u32::from_le_bytes(fields[..4].try_into().unwrap());
                let mut done = size;
                if self.config.erase_block_ms > 0 && timeout_ms > 0 {
                    let blocks = (timeout_ms / self.config.erase_block_ms) as u64;
                    done = done.min((blocks * ERASE_BLOCK as u64).min(u32::MAX as u64) as u32);
                }
                for a in addr..addr + done {
                    self.memory.remove(&a);
                }
                if done < size {
                    return c.send_error(ErrorCode::TRANSFER_FAILED);
                }
            }
            // WRITE
            0x05 => {
                let addr = arg(0);
                for (i, b) in out.iter().enumerate() {
                    self.memory.insert(addr + i as u32, *b);
                }
            }
            // READ
            0x84 => {
                let addr = arg(0);
                let default = if in_flash(addr, len) { 0xFF } else { 0 };
                response
                    .extend((addr..addr + len).map(|a| *self.memory.get(&a).unwrap_or(&default)));
            }
            // REBOOT, REBOOT2
            0x02 => reboot = Some(self.config.running_target.clone()),
            0x0A => {
                reboot = Some(if arg(0) & 0xf == 0x2 {
                    Target::rp2350_boot_rom()
                } else {
                    self.config.running_target.clone()
                })
            }
            id if id & 0x80 != 0 => response.extend(std::iter::repeat_n(0, len as usize)),
            _ => {}
        }
        c.respond(MessageType::TARGET_CMD, &response)?;
        if let Some(target) = reboot.filter(|_| self.config.reboots) {
            self.target = Target::identifying();
            c.send(MessageType::TARGET, &self.target.payload())?;
            self.boot(c, target)?;
        }
        Ok(())
    }
}

/// Serves connection `id` until it ends.  `server` is locked while a request
/// is answered, not while one is waited for.
fn serve(server: &Mutex<Server>, id: usize, stream: TcpStream) {
    let Some(mut c) = lock(server).open(id, stream) else {
        return;
    };
    let idle = c.ws.get_ref().set_read_timeout(Some(IDLE_INTERVAL));
    idle.unwrap();
    let end = loop {
        let result = match c.ws.read() {
            Ok(Message::Binary(bytes)) => lock(server).next(&mut c, &bytes),
            Ok(Message::Text(_)) => Err(End::Code(awp::CloseCode::PROTOCOL_ERROR)),
            Ok(Message::Close(_)) => Err(End::Closed),
            Ok(_) => Ok(()),
            Err(tungstenite::Error::Io(e))
                if matches!(
                    e.kind(),
                    std::io::ErrorKind::WouldBlock | std::io::ErrorKind::TimedOut
                ) =>
            {
                lock(server).booted(&mut c)
            }
            Err(_) => Err(End::Closed),
        };
        if let Err(end) = result {
            break end;
        }
    };
    let close = match end {
        End::Closed => None,
        End::Code(code) => Some((code, String::new())),
        End::Reason(code, reason) => Some((code, reason)),
    };
    {
        let mut server = lock(server);
        if server.claim.is_some_and(|(holder, _)| holder == id) {
            server.claim = None;
        }
        if let Some((code, _)) = &close {
            server.record.closes.push(code.0);
        }
    }
    if let Some((code, reason)) = close {
        let _ = c.ws.get_ref().set_read_timeout(None);
        let _ = c.ws.close(Some(CloseFrame {
            code: CloseCode::from(code.0),
            reason: reason.into(),
        }));
        let _ = c.ws.flush();
        // Reads until the client's close frame or the socket ends.
        while c.ws.read().is_ok() {}
    }
}

/// TARGET_CMD's service and operation.
fn target_cmd_ids(payload: &[u8]) -> (Service, Operation) {
    let (s, op) = (
        awp::TARGET_CMD_SERVICE_OFFSET,
        awp::TARGET_CMD_OPERATION_OFFSET,
    );
    (
        Service(u16::from_le_bytes([payload[s], payload[s + 1]])),
        Operation(u16::from_le_bytes([payload[op], payload[op + 1]])),
    )
}

/// A PICOBOOT COMMAND's packet.
fn picoboot_packet(fields: &[u8]) -> &[u8] {
    &fields[awp::PICOBOOT_PACKET_OFFSET..][..awp::PICOBOOT_PACKET_LEN]
}

fn in_flash(addr: u32, len: u32) -> bool {
    addr >= FLASH_START && addr.saturating_add(len) <= FLASH_END
}

impl Conn {
    /// Sends a message that isn't a response.
    fn send(&mut self, kind: MessageType, payload: &[u8]) -> Result<(), End> {
        self.message(kind, 0, payload)
    }

    fn respond(&mut self, kind: MessageType, payload: &[u8]) -> Result<(), End> {
        self.message(kind, self.response_flag, payload)
    }

    fn message(&mut self, kind: MessageType, flags: u16, payload: &[u8]) -> Result<(), End> {
        self.tx += 1;
        let mut m = vec![0; awp::HEADER_LEN];
        m[awp::TYPE_OFFSET..][..2].copy_from_slice(&kind.0.to_le_bytes());
        m[awp::FLAGS_OFFSET..][..2].copy_from_slice(&flags.to_le_bytes());
        m[awp::COUNTER_OFFSET..awp::HMAC_OFFSET].copy_from_slice(&self.tx.to_le_bytes());
        if let Some(key) = &self.key {
            let hmac = mac(
                key,
                &[&[awp::DIRECTION_AIRFROG], &m[..awp::HMAC_OFFSET], payload],
            );
            m[awp::HMAC_OFFSET..].copy_from_slice(&hmac);
        }
        m.extend_from_slice(payload);
        self.ws.send(Message::binary(m)).map_err(|_| End::Closed)
    }

    fn send_error(&mut self, code: ErrorCode) -> Result<(), End> {
        self.respond(MessageType::ERROR, &code.0.to_le_bytes())
    }

    /// Whether a message has arrived and not been read.  One that has is
    /// read and discarded.
    fn message_waiting(&mut self) -> bool {
        if self.ws.get_ref().set_nonblocking(true).is_err() {
            return false;
        }
        let waiting = matches!(self.ws.read(), Ok(Message::Binary(_)));
        let _ = self.ws.get_ref().set_nonblocking(false);
        waiting
    }
}
