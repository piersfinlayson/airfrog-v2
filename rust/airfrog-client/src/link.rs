// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! One WebSocket connection to Airfrog: framing, counters, HMAC and login.

use hmac::{Hmac, KeyInit, Mac};
#[allow(unused_imports)]
use log::{debug, info, trace, warn};
use sha2::Sha256;
use std::net::{TcpStream, ToSocketAddrs};
use std::time::{Duration, Instant};
use tungstenite::client::IntoClientRequest;
use tungstenite::handshake::HandshakeError;
use tungstenite::http::HeaderValue;
use tungstenite::protocol::CloseFrame;
use tungstenite::protocol::frame::coding::CloseCode;
use tungstenite::{Message, WebSocket};

use crate::error::AirfrogError;
use crate::schema::{
    AIRFROG_CMD, CLAIM, CLOSE_BAD_COUNTER_OR_HMAC, CLOSE_PROTOCOL_ERROR, COUNTER_OFFSET, ERROR,
    EXT_CMD, EXT_NOTIFY, FLAG_PASSWORD, FLAGS_OFFSET, FROM_AIRFROG, FROM_CLIENT, HEADER_LEN,
    HEADER_RESPONSE, HELLO, HELLO_FLAGS_OFFSET, HELLO_HEAD, HELLO_INTERFACE_OFFSET,
    HELLO_ITERATIONS_OFFSET, HELLO_KEY_COUNT_OFFSET, HELLO_MAX_TRANSFER_OFFSET, HELLO_NS_OFFSET,
    HELLO_REVISION_OFFSET, HELLO_SALT_OFFSET, HMAC_LEN, HMAC_OFFSET, IDENTIFY, LOGIN, LOGIN_LABEL,
    MIN_ITERATIONS, NONCE_LEN, PATH, PROOF_LABEL, PROOF_LEN, RELEASE, RELEASE_KEY_LEN, SALT_LEN,
    SESSION_LABEL, SUBPROTOCOL, TARGET, TARGET_CMD, TYPE_OFFSET,
};
use crate::target::TargetInfo;

type Result<T> = std::result::Result<T, AirfrogError>;
type HmacSha256 = Hmac<Sha256>;

const DEFAULT_PORT: u16 = 80;

/// Limit on opening the connection, each message during login, the first
/// TARGET and closing.
pub(crate) const CONNECT_TIMEOUT: Duration = Duration::from_secs(5);

/// The least time a read or write interrupted by a signal has to complete.
const INTERRUPTED_IO: Duration = Duration::from_millis(100);

/// Message types this crate handles.  Other types are ignored.
fn is_known(kind: u16) -> bool {
    matches!(
        kind,
        HELLO
            | LOGIN
            | TARGET
            | ERROR
            | IDENTIFY
            | AIRFROG_CMD
            | CLAIM
            | RELEASE
            | TARGET_CMD
            | EXT_CMD
            | EXT_NOTIFY
    )
}

/// A message from Airfrog.
struct Received {
    kind: u16,
    /// The header's RESPONSE flag.
    response: bool,
    payload: Vec<u8>,
}

fn hmac(key: &[u8], parts: &[&[u8]]) -> HmacSha256 {
    let mut mac = HmacSha256::new_from_slice(key).expect("HMAC accepts any key length");
    for part in parts {
        mac.update(part);
    }
    mac
}

fn hmac_bytes(key: &[u8], parts: &[&[u8]]) -> [u8; HMAC_LEN] {
    hmac(key, parts).finalize().into_bytes().into()
}

pub(crate) struct Hello {
    pub(crate) revision: u16,
    flags: u16,
    pub(crate) max_transfer: u32,
    ns: [u8; NONCE_LEN],
    salt: [u8; SALT_LEN],
    pub(crate) iterations: u32,
    pub(crate) interface: u16,
    pub(crate) keys: Vec<[u8; RELEASE_KEY_LEN]>,
    pub(crate) manifest_url: String,
}

impl Hello {
    pub(crate) fn password(&self) -> bool {
        self.flags & FLAG_PASSWORD != 0
    }

    /// Trailing bytes from a later revision are ignored.
    pub(crate) fn parse(p: &[u8]) -> Option<Self> {
        let u16_at = |at: usize| Some(u16::from_le_bytes(p.get(at..at + 2)?.try_into().ok()?));
        let u32_at = |at: usize| Some(u32::from_le_bytes(p.get(at..at + 4)?.try_into().ok()?));
        let count = usize::from(u16_at(HELLO_KEY_COUNT_OFFSET)?);
        let url_at = HELLO_HEAD + count * RELEASE_KEY_LEN;
        let keys = p
            .get(HELLO_HEAD..url_at)?
            .as_chunks::<RELEASE_KEY_LEN>()
            .0
            .to_vec();
        let url_len = usize::from(u16_at(url_at)?);
        let manifest_url = std::str::from_utf8(p.get(url_at + 2..url_at + 2 + url_len)?).ok()?;
        Some(Self {
            revision: u16_at(HELLO_REVISION_OFFSET)?,
            flags: u16_at(HELLO_FLAGS_OFFSET)?,
            max_transfer: u32_at(HELLO_MAX_TRANSFER_OFFSET)?,
            ns: p[HELLO_NS_OFFSET..HELLO_NS_OFFSET + NONCE_LEN]
                .try_into()
                .ok()?,
            salt: p[HELLO_SALT_OFFSET..HELLO_SALT_OFFSET + SALT_LEN]
                .try_into()
                .ok()?,
            iterations: u32_at(HELLO_ITERATIONS_OFFSET)?,
            interface: u16_at(HELLO_INTERFACE_OFFSET)?,
            keys,
            manifest_url: manifest_url.to_string(),
        })
    }
}

/// [`AirfrogError::Connect`]'s reason where `host` doesn't resolve.
const HOST_NOT_FOUND: &str = "Host not found";

/// [`AirfrogError::Connect`] for `e`, a failure to open the connection. The
/// reason doesn't contain the operating system's error text.
fn connect_error(e: &std::io::Error) -> AirfrogError {
    let reason = match e.kind() {
        std::io::ErrorKind::TimedOut | std::io::ErrorKind::WouldBlock => {
            "Connection timed out".to_string()
        }
        std::io::ErrorKind::ConnectionRefused => "Connection refused".to_string(),
        kind => {
            let kind = kind.to_string();
            let mut chars = kind.chars();
            chars
                .next()
                .map(|first| first.to_uppercase().chain(chars).collect())
                .unwrap_or(kind)
        }
    };
    AirfrogError::Connect(reason)
}

/// A connection to Airfrog.
pub(crate) trait Transport: Send {
    /// Sends a request and returns the payload of its response.
    fn request(&mut self, kind: u16, payload: &[u8], timeout: Duration) -> Result<Vec<u8>>;

    /// Reads what has arrived without waiting.
    fn read_idle(&mut self);

    /// Sends RELEASE without waiting for its response.
    fn release(&mut self);

    /// The error that closed the connection.
    fn closed(&self) -> Option<&AirfrogError>;

    /// S, the session key from LOGIN.  `None` before login, and when Airfrog
    /// doesn't have a password.
    fn session_key(&self) -> Option<&[u8; HMAC_LEN]>;

    /// The last TARGET.
    fn target(&self) -> TargetInfo;

    /// Records the latest TARGET: the last one Airfrog sent, or the response
    /// to a request where Airfrog doesn't send it unrequested.
    fn update_target(&mut self) -> Result<()>;

    /// How often a wait for a TARGET calls [`Self::update_target()`].
    fn target_interval(&self) -> Duration;

    /// How often an idle connection is read.
    fn idle_read(&self) -> Duration;
}

/// The WebSocket, its counters, its session key and the last TARGET.
pub(crate) struct Link {
    ws: WebSocket<TcpStream>,
    /// Counter of the last message sent.
    tx: u64,
    /// Counter of the last message received.
    rx: u64,
    /// S, from login.  Messages are signed when it is present.
    key: Option<[u8; HMAC_LEN]>,
    target: TargetInfo,
    /// A RELEASE was sent and its response hasn't been read.
    release_pending: bool,
    /// The error that closed the connection.
    closed: Option<AirfrogError>,
}

impl Drop for Link {
    fn drop(&mut self) {
        if self.closed.is_none() {
            self.close(None);
        }
    }
}

impl Link {
    /// Opens the connection, reads HELLO, logs in where Airfrog has a
    /// password and reads the first TARGET.
    pub(crate) fn login(host: &str, password: Option<&str>) -> Result<(Self, Hello)> {
        let (mut link, hello) = Link::open_without_login(host)?;
        let mut deadline = Instant::now() + CONNECT_TIMEOUT;
        if hello.flags & FLAG_PASSWORD != 0 {
            let Some(password) = password else {
                return Err(link.fail(AirfrogError::PasswordRequired));
            };
            link.log_in(&hello, password)?;
        } else if password.is_some() {
            info!("Airfrog doesn't have a password so the one provided isn't used");
        }

        link.first_target(&mut deadline)?;
        Ok((link, hello))
    }

    /// Reads the TARGET Airfrog sends after HELLO, or after the LOGIN
    /// response.
    pub(crate) fn first_target(&mut self, deadline: &mut Instant) -> Result<()> {
        loop {
            let message = self.recv(deadline)?;
            if message.kind == TARGET && !message.response {
                return self.set_target(&message.payload);
            }
            self.unrequested(&message)?;
        }
    }

    /// Opens the connection and reads HELLO.
    pub(crate) fn open_without_login(host: &str) -> Result<(Self, Hello)> {
        let mut link = Link::open(host)?;
        let mut deadline = Instant::now() + CONNECT_TIMEOUT;
        let Received { kind, payload, .. } = link.recv(&mut deadline)?;
        if kind != HELLO {
            return Err(link.fail_invalid(format!("{kind:#06x} before HELLO")));
        }
        let Some(hello) = Hello::parse(&payload) else {
            return Err(link.fail_invalid(format!("{}-byte HELLO", payload.len())));
        };
        debug!(
            "Airfrog HELLO: revision {}, flags {:#06x}, max_transfer {}, interface {}",
            hello.revision, hello.flags, hello.max_transfer, hello.interface
        );
        Ok((link, hello))
    }

    fn open(host: &str) -> Result<Self> {
        let url = format!("ws://{host}{PATH}");
        let mut request = url
            .as_str()
            .into_client_request()
            .map_err(|e| AirfrogError::Connect(e.to_string()))?;
        request.headers_mut().insert(
            "Sec-WebSocket-Protocol",
            HeaderValue::from_static(SUBPROTOCOL),
        );

        let authority = request.uri().authority().map(|a| a.as_str().to_owned());
        let authority =
            authority.ok_or_else(|| AirfrogError::Connect(format!("invalid host {host}")))?;
        let addrs = if authority.contains(':') {
            authority.to_socket_addrs()
        } else {
            (authority.as_str(), DEFAULT_PORT).to_socket_addrs()
        }
        .map_err(|_| AirfrogError::Connect(HOST_NOT_FOUND.to_string()))?;

        let mut last = None;
        let mut stream = None;
        for addr in addrs {
            match TcpStream::connect_timeout(&addr, CONNECT_TIMEOUT) {
                Ok(s) => {
                    stream = Some(s);
                    break;
                }
                Err(e) => last = Some(e),
            }
        }
        let stream = stream.ok_or_else(|| match last {
            Some(e) => connect_error(&e),
            None => AirfrogError::Connect(HOST_NOT_FOUND.to_string()),
        })?;
        let io = |e: std::io::Error| connect_error(&e);
        stream.set_nodelay(true).map_err(io)?;
        stream.set_read_timeout(Some(CONNECT_TIMEOUT)).map_err(io)?;
        stream
            .set_write_timeout(Some(CONNECT_TIMEOUT))
            .map_err(io)?;

        let (ws, _) = tungstenite::client(request, stream).map_err(|e| match e {
            HandshakeError::Failure(tungstenite::Error::Http(response)) => {
                AirfrogError::HttpStatus(response.status().as_u16())
            }
            HandshakeError::Failure(tungstenite::Error::Io(e)) => connect_error(&e),
            e => AirfrogError::Connect(e.to_string()),
        })?;
        debug!("Connected to Airfrog at {host}");

        Ok(Self {
            ws,
            tx: 0,
            rx: 0,
            key: None,
            target: TargetInfo::default(),
            release_pending: false,
            closed: None,
        })
    }

    fn log_in(&mut self, hello: &Hello, password: &str) -> Result<()> {
        if hello.iterations < MIN_ITERATIONS {
            return Err(self.fail(AirfrogError::IterationsTooLow(hello.iterations)));
        }

        let mut k = [0u8; HMAC_LEN];
        pbkdf2::pbkdf2_hmac::<Sha256>(password.as_bytes(), &hello.salt, hello.iterations, &mut k);
        let mut nc = [0u8; NONCE_LEN];
        getrandom::fill(&mut nc).map_err(|e| AirfrogError::Io(e.to_string()))?;

        let proof = hmac_bytes(&k, &[LOGIN_LABEL.as_bytes(), &hello.ns, &nc]);
        let response = self.request(LOGIN, &[&nc[..], &proof[..]].concat(), CONNECT_TIMEOUT)?;
        if response.len() < PROOF_LEN {
            return Err(self.fail_invalid(format!("{}-byte LOGIN response", response.len())));
        }
        if hmac(&k, &[PROOF_LABEL.as_bytes(), &hello.ns, &nc])
            .verify_slice(&response[..PROOF_LEN])
            .is_err()
        {
            return Err(self.fail_with(AirfrogError::ProofMismatch, None));
        }

        self.key = Some(hmac_bytes(&k, &[SESSION_LABEL.as_bytes(), &hello.ns, &nc]));
        debug!("Logged in to Airfrog");
        Ok(())
    }

    fn set_target(&mut self, payload: &[u8]) -> Result<()> {
        let Some(target) = TargetInfo::parse(payload) else {
            return Err(self.fail_invalid(format!("{}-byte TARGET", payload.len())));
        };
        debug!("Airfrog TARGET: {target:?}");
        self.target = target;
        Ok(())
    }

    /// Handles a message that isn't a response to a request in progress.
    fn unrequested(&mut self, message: &Received) -> Result<()> {
        let Received {
            kind,
            response,
            payload,
        } = message;
        match (*kind, *response) {
            (TARGET, false) => self.set_target(payload),
            (EXT_NOTIFY, false) => {
                debug!("Ignoring EXT_NOTIFY");
                Ok(())
            }
            (RELEASE | ERROR, true) if self.release_pending => {
                self.release_pending = false;
                if *kind == ERROR {
                    debug!(
                        "RELEASE failed: {:?}",
                        AirfrogError::from_error_payload(payload)
                    );
                }
                Ok(())
            }
            (kind, true) if is_known(kind) => {
                Err(self.fail_invalid(format!("unrequested response {kind:#06x}")))
            }
            (kind, false) if is_known(kind) => {
                Err(self.fail_invalid(format!("unrequested message type {kind:#06x}")))
            }
            (kind, _) => {
                debug!("Ignoring Airfrog message type {kind:#06x}");
                Ok(())
            }
        }
    }

    /// Reads the response to a RELEASE sent without waiting.  A client sends
    /// a request only after the response to the last one.
    fn finish_pending(&mut self, deadline: &mut Instant) -> Result<()> {
        while self.release_pending {
            let message = self.recv(deadline)?;
            self.unrequested(&message)?;
        }
        Ok(())
    }

    fn send(&mut self, kind: u16, payload: &[u8], deadline: Instant) -> Result<()> {
        if let Some(e) = &self.closed {
            return Err(e.clone());
        }
        self.tx += 1;
        let mut message = vec![0; HMAC_OFFSET];
        message[TYPE_OFFSET..TYPE_OFFSET + 2].copy_from_slice(&kind.to_le_bytes());
        message[COUNTER_OFFSET..HMAC_OFFSET].copy_from_slice(&self.tx.to_le_bytes());
        message.reserve(HMAC_LEN + payload.len());
        let mac = match &self.key {
            Some(key) => hmac_bytes(key, &[&[FROM_CLIENT], &message, payload]),
            None => [0; HMAC_LEN],
        };
        message.extend_from_slice(&mac);
        message.extend_from_slice(payload);
        trace!(
            "Airfrog <- {kind:#06x} #{} {} bytes",
            self.tx,
            payload.len()
        );

        self.set_timeout(deadline)?;
        let mut sent = self.ws.send(Message::binary(message));
        // A blocking write fails with EINTR as a read does (see `recv`). The
        // message stays queued, so the rest of it is flushed.
        let mut deadline = deadline;
        while let Err(tungstenite::Error::Io(e)) = &sent
            && e.kind() == std::io::ErrorKind::Interrupted
        {
            deadline = deadline.max(Instant::now() + INTERRUPTED_IO);
            self.set_timeout(deadline)?;
            sent = self.ws.flush();
        }
        sent.map_err(|e| self.io_error(e))
    }

    /// Receives the next binary message and checks its counter and hmac. A
    /// read interrupted by a signal moves `deadline` to at least
    /// [`INTERRUPTED_IO`] from then.
    fn recv(&mut self, deadline: &mut Instant) -> Result<Received> {
        if let Some(e) = &self.closed {
            return Err(e.clone());
        }
        loop {
            self.set_timeout(*deadline)?;
            let message = match self.ws.read() {
                Ok(message) => message,
                // A blocking read fails with EINTR when the process handles a
                // signal or is stopped and continued. On Linux a read with a
                // timeout fails even where the handler restarts calls. A
                // stopped process can be continued after the deadline, with
                // the response already arrived.
                Err(tungstenite::Error::Io(e)) if e.kind() == std::io::ErrorKind::Interrupted => {
                    *deadline = (*deadline).max(Instant::now() + INTERRUPTED_IO);
                    continue;
                }
                Err(e) => return Err(self.io_error(e)),
            };
            match message {
                Message::Binary(bytes) => return self.open_message(&bytes),
                Message::Close(frame) => {
                    let e = AirfrogError::from_close(frame.as_ref());
                    debug!("Airfrog closed the connection: {e:?}");
                    self.closed = Some(e.clone());
                    return Err(e);
                }
                Message::Text(_) => return Err(self.fail_invalid("text message".into())),
                _ => {}
            }
        }
    }

    fn open_message(&mut self, bytes: &[u8]) -> Result<Received> {
        if bytes.len() < HEADER_LEN {
            return Err(self.fail_invalid(format!("{}-byte message", bytes.len())));
        }
        let kind = u16::from_le_bytes([bytes[TYPE_OFFSET], bytes[TYPE_OFFSET + 1]]);
        let flags = u16::from_le_bytes([bytes[FLAGS_OFFSET], bytes[FLAGS_OFFSET + 1]]);
        let value = u64::from_le_bytes(
            bytes[COUNTER_OFFSET..HMAC_OFFSET]
                .try_into()
                .expect("8 bytes"),
        );
        let mac = &bytes[HMAC_OFFSET..HEADER_LEN];
        let payload = &bytes[HEADER_LEN..];

        if Some(value) != self.rx.checked_add(1) {
            let e = AirfrogError::InvalidMessage(format!("counter {value} after {}", self.rx));
            return Err(self.fail_with(e, Some(CLOSE_BAD_COUNTER_OR_HMAC)));
        }
        if let Some(key) = &self.key
            && hmac(key, &[&[FROM_AIRFROG], &bytes[..HMAC_OFFSET], payload])
                .verify_slice(mac)
                .is_err()
        {
            let e = AirfrogError::InvalidMessage(format!("bad hmac on {kind:#06x} #{value}"));
            return Err(self.fail_with(e, Some(CLOSE_BAD_COUNTER_OR_HMAC)));
        }
        self.rx = value;
        trace!(
            "Airfrog -> {kind:#06x} flags {flags:#06x} #{value} {} bytes",
            payload.len()
        );
        Ok(Received {
            kind,
            response: flags & HEADER_RESPONSE != 0,
            payload: payload.to_vec(),
        })
    }

    fn set_timeout(&mut self, deadline: Instant) -> Result<()> {
        let remaining = deadline.saturating_duration_since(Instant::now());
        if remaining.is_zero() {
            return Err(self.fail(AirfrogError::Timeout));
        }
        let stream = self.ws.get_ref();
        stream
            .set_read_timeout(Some(remaining))
            .and_then(|()| stream.set_write_timeout(Some(remaining)))
            .map_err(|e| self.fail(AirfrogError::Io(e.to_string())))
    }

    fn io_error(&mut self, e: tungstenite::Error) -> AirfrogError {
        match e {
            tungstenite::Error::Io(e)
                if matches!(
                    e.kind(),
                    std::io::ErrorKind::WouldBlock | std::io::ErrorKind::TimedOut
                ) =>
            {
                self.fail(AirfrogError::Timeout)
            }
            tungstenite::Error::ConnectionClosed | tungstenite::Error::AlreadyClosed => {
                let e = AirfrogError::Closed(None);
                self.closed = Some(e.clone());
                e
            }
            e => self.fail(AirfrogError::Io(e.to_string())),
        }
    }

    /// Closes the connection with 4000 and returns an
    /// [`AirfrogError::InvalidMessage`].
    fn fail_invalid(&mut self, what: String) -> AirfrogError {
        debug!("Invalid message from Airfrog: {what}");
        self.fail_with(
            AirfrogError::InvalidMessage(what),
            Some(CLOSE_PROTOCOL_ERROR),
        )
    }

    /// Closes the connection without a code and records `e` as the reason.
    fn fail(&mut self, e: AirfrogError) -> AirfrogError {
        self.fail_with(e, None)
    }

    /// Closes the connection with `code`, if it is open, and records `e` as
    /// the reason.
    fn fail_with(&mut self, e: AirfrogError, code: Option<u16>) -> AirfrogError {
        if self.closed.is_none() {
            self.close(code);
            self.closed = Some(e.clone());
        }
        e
    }

    /// Sends a close frame without waiting for Airfrog's.
    fn close(&mut self, code: Option<u16>) {
        self.closed = Some(AirfrogError::Closed(code));
        let frame = code.map(|code| CloseFrame {
            code: CloseCode::from(code),
            reason: "".into(),
        });
        let _ = self.ws.get_ref().set_write_timeout(Some(CONNECT_TIMEOUT));
        if let Err(e) = self.ws.close(frame).and_then(|()| self.ws.flush()) {
            trace!("Closing Airfrog connection: {e}");
        }
    }
}

impl Transport for Link {
    /// Sends a request and returns the payload of its response, the next
    /// message with RESPONSE set.
    fn request(&mut self, kind: u16, payload: &[u8], timeout: Duration) -> Result<Vec<u8>> {
        let mut deadline = Instant::now() + timeout;
        self.finish_pending(&mut deadline)?;
        self.send(kind, payload, deadline)?;
        loop {
            let message = self.recv(&mut deadline)?;
            if !message.response {
                self.unrequested(&message)?;
                continue;
            }
            match message.kind {
                response if response == kind => {
                    if kind == TARGET {
                        self.set_target(&message.payload)?;
                    }
                    return Ok(message.payload);
                }
                ERROR => {
                    return Err(match AirfrogError::from_error_payload(&message.payload) {
                        Some(e) => e,
                        None => self.fail_invalid(format!("{}-byte ERROR", message.payload.len())),
                    });
                }
                response if is_known(response) => {
                    return Err(
                        self.fail_invalid(format!("{response:#06x} in response to {kind:#06x}"))
                    );
                }
                response => debug!("Ignoring Airfrog message type {response:#06x}"),
            }
        }
    }

    /// Reads what has arrived without waiting.  A ping's pong is sent, TARGET
    /// is recorded, a pending RELEASE's response is read and a close frame
    /// closes the connection.
    fn read_idle(&mut self) {
        if self.closed.is_some() {
            return;
        }
        if let Err(e) = self.ws.get_ref().set_nonblocking(true) {
            debug!("Can't read Airfrog's connection while idle: {e}");
            return;
        }
        loop {
            match self.ws.read() {
                Ok(Message::Binary(bytes)) => match self.open_message(&bytes) {
                    Ok(message) => {
                        if self.unrequested(&message).is_err() {
                            break;
                        }
                    }
                    Err(_) => break,
                },
                Ok(Message::Close(frame)) => {
                    let e = AirfrogError::from_close(frame.as_ref());
                    debug!("Airfrog closed the connection: {e:?}");
                    self.closed = Some(e);
                    break;
                }
                Ok(Message::Text(_)) => {
                    self.fail_invalid("text message".into());
                    break;
                }
                Ok(_) => {}
                Err(tungstenite::Error::Io(e)) if e.kind() == std::io::ErrorKind::WouldBlock => {
                    break;
                }
                Err(e) => {
                    let e = self.io_error(e);
                    debug!("Airfrog connection failed while idle: {e}");
                    break;
                }
            }
        }
        if self.closed.is_none() {
            // Sends a pong queued by a ping.
            if let Err(e) = self.ws.flush() {
                trace!("Flushing Airfrog connection: {e}");
            }
        }
        if let Err(e) = self.ws.get_ref().set_nonblocking(false) {
            self.fail(AirfrogError::Io(e.to_string()));
        }
    }

    /// Sends RELEASE without waiting for its response, which is read before
    /// the next request.
    fn release(&mut self) {
        if self.closed.is_some() {
            return;
        }
        let mut deadline = Instant::now() + CONNECT_TIMEOUT;
        if let Err(e) = self
            .finish_pending(&mut deadline)
            .and_then(|()| self.send(RELEASE, &[], deadline))
        {
            debug!("RELEASE failed: {e}");
            return;
        }
        self.release_pending = true;
    }

    fn closed(&self) -> Option<&AirfrogError> {
        self.closed.as_ref()
    }

    fn session_key(&self) -> Option<&[u8; HMAC_LEN]> {
        self.key.as_ref()
    }

    fn target(&self) -> TargetInfo {
        self.target.clone()
    }

    fn update_target(&mut self) -> Result<()> {
        self.read_idle();
        Ok(())
    }

    fn target_interval(&self) -> Duration {
        Duration::from_millis(50)
    }

    /// Answers Airfrog's pings.  Airfrog closes a connection that is silent
    /// for 15 s.
    fn idle_read(&self) -> Duration {
        Duration::from_secs(1)
    }
}
