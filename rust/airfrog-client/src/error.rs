// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

use crate::schema::text;
use crate::schema::{
    BUSY_HEAD, CLOSE_BAD_COUNTER_OR_HMAC, CLOSE_LOGIN_BLOCKED, CLOSE_LOGIN_FAILED,
    CLOSE_LOGIN_TIMEOUT, CLOSE_NETWORK_SETTINGS_CHANGED, CLOSE_PASSWORD_CHANGED,
    CLOSE_PROTOCOL_ERROR, CLOSE_TOO_MANY_CONNECTIONS, ERROR_BUSY, ERROR_CODE_OFFSET,
    ERROR_EXTENSION_INVALID, ERROR_EXTENSION_UNSUPPORTED, ERROR_HEAD, ERROR_IMAGE_INVALID,
    ERROR_INSTALL_IN_PROGRESS, ERROR_MEMORY_FAULT, ERROR_NO_SPACE, ERROR_NOT_CLAIMED,
    ERROR_NOT_OFFERED, ERROR_NOT_PERMITTED, ERROR_NOT_RUNNING, ERROR_OUT_OF_RANGE,
    ERROR_RESTARTING, ERROR_SIGNATURE_INVALID, ERROR_TRANSFER_FAILED,
};

/// An Airfrog failure.
#[derive(thiserror::Error, Debug, Clone, PartialEq, Eq)]
#[non_exhaustive]
pub enum AirfrogError {
    /// The WebSocket failed to open, and why.
    #[error("{}", text::CONNECT)]
    Connect(String),

    /// Airfrog answered the WebSocket request with this HTTP status.  421 is
    /// a host name Airfrog doesn't accept as its own.
    #[error("{}", text::http_status(*.0))]
    HttpStatus(u16),

    /// Sending or receiving failed after the WebSocket opened.
    #[error("{}", text::IO)]
    Io(String),

    /// Airfrog didn't respond in time.  The connection is closed.
    #[error("{}", text::TIMEOUT)]
    Timeout,

    /// Airfrog has a password and none was provided.
    #[error("{}", text::PASSWORD_REQUIRED)]
    PasswordRequired,

    /// Airfrog closed the connection with 4002 Login failed: the password is
    /// wrong.
    #[error("{}", text::LOGIN_FAILED)]
    LoginFailed,

    /// Airfrog closed the connection with 4007 Login blocked, after failed
    /// logins.  Contains the seconds until logins are accepted again, `None`
    /// where Airfrog's close reason isn't a number.
    #[error("{}", text::login_blocked(*.0))]
    LoginBlocked(Option<u32>),

    /// HELLO's PBKDF2 iterations, contained here, is below airfrog-site's
    /// `MIN_ITERATIONS`, so the client doesn't log in.  The connection is
    /// closed.
    #[error("{}", text::ITERATIONS_TOO_LOW)]
    IterationsTooLow(u32),

    /// Airfrog's LOGIN response doesn't prove it has the password.
    #[error("{}", text::PROOF_MISMATCH)]
    ProofMismatch,

    /// Airfrog closed the connection with 4003 Password changed.
    #[error("{}", text::PASSWORD_CHANGED)]
    PasswordChanged,

    /// Airfrog closed the connection with 4000 Protocol error.
    #[error("{}", text::PROTOCOL_ERROR)]
    ProtocolError,

    /// Airfrog closed the connection with 4001 Bad counter or hmac.
    #[error("{}", text::BAD_COUNTER_OR_HMAC)]
    BadCounterOrHmac,

    /// Airfrog closed the connection with 4004 Too many connections.
    #[error("{}", text::TOO_MANY_CONNECTIONS)]
    TooManyConnections,

    /// Airfrog closed the connection with 4005 Login timeout.
    #[error("{}", text::LOGIN_TIMEOUT)]
    LoginTimeout,

    /// Airfrog closed the connection with 4006 Network settings changed.
    #[error("{}", text::NETWORK_SETTINGS_CHANGED)]
    NetworkSettingsChanged,

    /// Airfrog closed the connection with another code, or without one.
    #[error("{}", text::closed(*.0))]
    Closed(Option<u16>),

    /// Airfrog sent a message the protocol doesn't allow.  The connection is
    /// closed.
    #[error("{}", text::INVALID_MESSAGE)]
    InvalidMessage(String),

    /// ERROR BUSY: another client or an extension holds the claim.  Contains
    /// the extension's name, or is empty for a client.
    #[error("{}", text::busy(.0))]
    Busy(String),

    /// ERROR NOT_CLAIMED: this connection doesn't hold the claim.
    #[error("{}", text::NOT_CLAIMED)]
    NotClaimed,

    /// ERROR NOT_OFFERED: the service or operation isn't supported, or
    /// stopped being supported during the command.
    #[error("{}", text::not_offered(None))]
    NotOffered,

    /// ERROR TRANSFER_FAILED: the target didn't respond, or the operation's
    /// timeout expired.  A command may have run in part.
    #[error("{}", text::TRANSFER_FAILED)]
    TransferFailed,

    /// ERROR NOT_RUNNING: the extension has no WASM module, or the module
    /// isn't running.
    #[error("{}", text::not_running(None))]
    NotRunning,

    /// ERROR MEMORY_FAULT: a memory read faulted.
    #[error("{}", text::MEMORY_FAULT)]
    MemoryFault,

    /// ERROR OUT_OF_RANGE: a field value is out of range.
    #[error("{}", text::OUT_OF_RANGE)]
    OutOfRange,

    /// ERROR INSTALL_IN_PROGRESS: another connection is installing an
    /// extension.
    #[error("{}", text::INSTALL_IN_PROGRESS)]
    InstallInProgress,

    /// ERROR EXTENSION_INVALID: the extension image's SHA-256, header,
    /// metadata length or name is invalid.
    #[error("{}", text::EXTENSION_INVALID)]
    ExtensionInvalid,

    /// ERROR EXTENSION_UNSUPPORTED: the extension image is built for another
    /// model or WAMR version.
    #[error("{}", text::EXTENSION_UNSUPPORTED)]
    ExtensionUnsupported,

    /// ERROR NO_SPACE: no free gap in Airfrog's flash fits the extension
    /// image, or Airfrog's settings storage is full.
    #[error("{}", text::NO_SPACE)]
    NoSpace,

    /// ERROR RESTARTING: Airfrog is waiting for the claim to be released
    /// before it restarts.
    #[error("{}", text::RESTARTING)]
    Restarting,

    /// ERROR IMAGE_INVALID: the firmware image's size, SHA-256, model or image
    /// checks failed.
    #[error("{}", text::IMAGE_INVALID)]
    ImageInvalid,

    /// ERROR NOT_PERMITTED: the request isn't allowed over this connection's
    /// interface.  Nothing changed.
    #[error("{}", text::NOT_PERMITTED)]
    NotPermitted,

    /// ERROR SIGNATURE_INVALID: the image's signature isn't one of Airfrog's
    /// release keys' signatures of the image.  Nothing is installed.
    #[error("{}", text::SIGNATURE_INVALID)]
    SignatureInvalid,

    /// ERROR with another code.
    #[error("{}", text::code(*.0))]
    Code(u16),

    /// A request's data is larger than HELLO's max_transfer.  Nothing is
    /// sent.
    #[error("{}", text::transfer_too_large(*.0, *.1))]
    TransferTooLarge(usize, u32),

    /// A pin's name is longer than 8 bytes.  Nothing is sent.
    #[error("{}", text::pin_name(.0))]
    PinName(String),

    /// The mDNS search for Airfrogs failed.
    #[error("{}", text::discover(.0))]
    Discover(String),
}

impl AirfrogError {
    /// Whether this is ERROR EXISTS: the item is already in the list.
    pub fn exists(&self) -> bool {
        *self == AirfrogError::Code(crate::schema::ERROR_EXISTS)
    }

    /// Whether this is ERROR NO_ENTRY: the item isn't in the list.
    pub fn no_entry(&self) -> bool {
        *self == AirfrogError::Code(crate::schema::ERROR_NO_ENTRY)
    }

    pub(crate) fn from_close(frame: Option<&tungstenite::protocol::CloseFrame>) -> Self {
        let code = frame.map(|f| u16::from(f.code));
        match code {
            Some(CLOSE_LOGIN_BLOCKED) => {
                let reason = frame.map(|f| f.reason.as_str()).unwrap_or_default();
                AirfrogError::LoginBlocked(reason.trim().parse().ok())
            }
            Some(CLOSE_PROTOCOL_ERROR) => AirfrogError::ProtocolError,
            Some(CLOSE_BAD_COUNTER_OR_HMAC) => AirfrogError::BadCounterOrHmac,
            Some(CLOSE_LOGIN_FAILED) => AirfrogError::LoginFailed,
            Some(CLOSE_PASSWORD_CHANGED) => AirfrogError::PasswordChanged,
            Some(CLOSE_TOO_MANY_CONNECTIONS) => AirfrogError::TooManyConnections,
            Some(CLOSE_LOGIN_TIMEOUT) => AirfrogError::LoginTimeout,
            Some(CLOSE_NETWORK_SETTINGS_CHANGED) => AirfrogError::NetworkSettingsChanged,
            code => AirfrogError::Closed(code),
        }
    }

    /// `None` for a payload too short for its fields.  Detail this crate
    /// doesn't use is ignored.
    pub(crate) fn from_error_payload(payload: &[u8]) -> Option<Self> {
        let code = u16::from_le_bytes(
            payload
                .get(ERROR_CODE_OFFSET..ERROR_HEAD)?
                .try_into()
                .ok()?,
        );
        Some(match code {
            ERROR_BUSY => {
                let len =
                    u16::from_le_bytes(payload.get(BUSY_HEAD..BUSY_HEAD + 2)?.try_into().ok()?);
                let start = BUSY_HEAD + 2;
                let extension = payload.get(start..start + usize::from(len))?;
                AirfrogError::Busy(String::from_utf8_lossy(extension).into_owned())
            }
            ERROR_NOT_CLAIMED => AirfrogError::NotClaimed,
            ERROR_NOT_OFFERED => AirfrogError::NotOffered,
            ERROR_TRANSFER_FAILED => AirfrogError::TransferFailed,
            ERROR_NOT_RUNNING => AirfrogError::NotRunning,
            ERROR_MEMORY_FAULT => AirfrogError::MemoryFault,
            ERROR_OUT_OF_RANGE => AirfrogError::OutOfRange,
            ERROR_INSTALL_IN_PROGRESS => AirfrogError::InstallInProgress,
            ERROR_EXTENSION_INVALID => AirfrogError::ExtensionInvalid,
            ERROR_EXTENSION_UNSUPPORTED => AirfrogError::ExtensionUnsupported,
            ERROR_NO_SPACE => AirfrogError::NoSpace,
            ERROR_RESTARTING => AirfrogError::Restarting,
            ERROR_IMAGE_INVALID => AirfrogError::ImageInvalid,
            ERROR_NOT_PERMITTED => AirfrogError::NotPermitted,
            ERROR_SIGNATURE_INVALID => AirfrogError::SignatureInvalid,
            code => AirfrogError::Code(code),
        })
    }
}
