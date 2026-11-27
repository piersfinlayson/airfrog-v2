// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! The [picoboot] [`Transport`] for a target reached through
//! [Airfrog](https://github.com/piersfinlayson/airfrog-v2), using one of
//! Airfrog's PICOBOOT services.
//!
//! ```rust,no_run
//! # use airfrog_client::Airfrog;
//! # use picoboot::{Picoboot, Target, Transport};
//! # use picoboot_airfrog::AirfrogTarget;
//! # async fn example() -> Result<(), Box<dyn std::error::Error>> {
//! let airfrog = Airfrog::connect("airfrog.local", Some("password")).await?;
//! let transport = AirfrogTarget::new(&airfrog)?;
//! let mut picoboot = match transport.target() {
//!     Some(_) => Picoboot::new(transport)?,
//!     // Firmware's PICOBOOT answers as the target its own client uses.
//!     None => Picoboot::with_target(transport, Target::Custom { vid: 0x1209, pid: 0xf542 }),
//! };
//! let data = picoboot.flash_read(picoboot::FLASH_START, 256).await?;
//! # Ok(())
//! # }
//! ```
//!
//! An [`AirfrogTarget`] uses the PICOBOOT service the last TARGET listed when
//! it was made, for its whole life.  A command to that service once TARGET no
//! longer lists it fails without being sent.  After a reboot, make a new
//! `AirfrogTarget`.

mod text;

use std::fmt;
use std::sync::{Arc, Mutex, MutexGuard};
use std::time::Duration;

use airfrog_client::{Airfrog, AirfrogError, Operation, Service};
#[allow(unused_imports)]
use log::{debug, trace, warn};
use picoboot::cmd::PicobootStatusCmd;
use picoboot::{
    BoxFuture, Direction, Error, Target, Timeouts, Transaction, Transport, TransportError,
    TransportErrorKind,
};

type Result<T> = std::result::Result<T, Error>;

/// How much longer than the operation's timeout_ms the client waits for
/// Airfrog's response.  Airfrog fails a command whose target stops responding
/// for 3 s.
const RESPONSE_ALLOWANCE: Duration = Duration::from_secs(5);

const STATUS_LEN: usize = 16;

/// A failure of an [`AirfrogTarget`], the source of picoboot's
/// [`TransportError`].
#[derive(Debug, thiserror::Error)]
#[non_exhaustive]
pub enum AirfrogTargetError {
    /// Airfrog failed.
    #[error(transparent)]
    Airfrog(#[from] AirfrogError),

    /// TARGET doesn't list exactly one PICOBOOT service with COMMAND.
    /// Contains those it lists.
    #[error("{}", text::service_count(.0.len()))]
    PicobootServices(Vec<Service>),

    /// TARGET no longer lists this service and operation.  Nothing is sent.
    #[error("{}", text::TARGET_RESTARTED)]
    NotListed(Service, Operation),

    /// The transport isn't open.
    #[error("{}", text::NOT_OPEN)]
    Closed,

    /// A command's dTransferLength is larger than Airfrog accepts.  Nothing
    /// is sent.
    #[error("{}", AirfrogError::TransferTooLarge(*.0, *.1))]
    TransferTooLarge(usize, u32),

    /// A command's OUT data isn't dTransferLength bytes.  Nothing is sent.
    #[error("{}", text::out_data_length(*.1, *.0))]
    OutDataLength(usize, usize),

    /// A COMMAND response doesn't match the command.
    #[error("{}", text::INVALID_REPLY)]
    InvalidResponse(String),
}

fn failure(kind: TransportErrorKind, e: impl Into<AirfrogTargetError>) -> Error {
    Error::Transport(TransportError::new(kind, e.into()))
}

/// The kind of a failure to claim the target.
fn claim_kind(e: &AirfrogError) -> TransportErrorKind {
    match e {
        AirfrogError::Busy(_) => TransportErrorKind::Access,
        _ => TransportErrorKind::Other,
    }
}

/// A PICOBOOT service's COMMAND and INTERFACE_RESET operations.
fn operations(service: Service) -> (Operation, Operation) {
    match service {
        Service::PICOBOOT_RP2350_SWD => (
            Operation::PICOBOOT_RP2350_SWD_COMMAND,
            Operation::PICOBOOT_RP2350_SWD_INTERFACE_RESET,
        ),
        Service::PICOBOOT_ORICP => (
            Operation::PICOBOOT_ORICP_COMMAND,
            Operation::PICOBOOT_ORICP_INTERFACE_RESET,
        ),
        _ => (
            Operation::PICOBOOT_RP2040_SWD_COMMAND,
            Operation::PICOBOOT_RP2040_SWD_INTERFACE_RESET,
        ),
    }
}

/// The target reached through Airfrog's PICOBOOT service.
///
/// Copies share one open count.  Each open claims the target on the Airfrog
/// connection and each close releases it, so the connection's claim lasts
/// while any open does.
#[derive(Debug, Clone)]
pub struct AirfrogTarget {
    airfrog: Airfrog,
    service: Service,
    command: Operation,
    interface_reset: Operation,
    state: Arc<Mutex<State>>,
}

#[derive(Debug)]
struct State {
    opens: usize,
    /// The target `open` was called with, for errors.
    target: Option<Target>,
    /// The status in the last COMMAND response.
    status: [u8; STATUS_LEN],
}

impl AirfrogTarget {
    /// The target behind `airfrog`, through the one PICOBOOT service in the
    /// last TARGET that supports COMMAND.
    ///
    /// Fails with [`AirfrogTargetError::PicobootServices`] when TARGET lists
    /// none or more than one, for example while Airfrog identifies the
    /// target.
    pub fn new(airfrog: &Airfrog) -> Result<Self> {
        let target = airfrog.target();
        let services: Vec<Service> = Service::PICOBOOT
            .into_iter()
            .filter(|&s| target.supports(s, operations(s).0))
            .collect();
        let [service] = services[..] else {
            return Err(failure(
                TransportErrorKind::Other,
                AirfrogTargetError::PicobootServices(services),
            ));
        };
        Self::with_service(airfrog, service)
    }

    /// The target behind `airfrog`, through `service`, a PICOBOOT service.
    /// Where TARGET doesn't list `service` with COMMAND it fails with
    /// [`AirfrogTargetError::PicobootServices`] and the PICOBOOT services
    /// TARGET lists.
    pub fn with_service(airfrog: &Airfrog, service: Service) -> Result<Self> {
        let target = airfrog.target();
        if !Service::PICOBOOT.contains(&service) || !target.supports(service, operations(service).0)
        {
            let services = Service::PICOBOOT
                .into_iter()
                .filter(|&s| target.supports(s, operations(s).0))
                .collect();
            return Err(failure(
                TransportErrorKind::Other,
                AirfrogTargetError::PicobootServices(services),
            ));
        }
        debug!("Using Airfrog's {service}");
        let (command, interface_reset) = operations(service);
        Ok(Self {
            airfrog: airfrog.clone(),
            service,
            command,
            interface_reset,
            state: Arc::new(Mutex::new(State {
                opens: 0,
                target: None,
                status: [0; STATUS_LEN],
            })),
        })
    }

    /// The PICOBOOT service in use.
    pub fn service(&self) -> Service {
        self.service
    }

    /// The Airfrog connection.
    pub fn airfrog(&self) -> &Airfrog {
        &self.airfrog
    }

    fn state(&self) -> MutexGuard<'_, State> {
        self.state.lock().unwrap_or_else(|e| e.into_inner())
    }

    /// The target `open` was called with.  `Closed` when the transport isn't
    /// open.
    fn open_target(&self) -> Result<Target> {
        let state = self.state();
        match (&state.target, state.opens) {
            (Some(target), opens) if opens > 0 => Ok(target.clone()),
            _ => Err(failure(
                TransportErrorKind::Closed,
                AirfrogTargetError::Closed,
            )),
        }
    }

    /// `Other` without sending, where the connection is closed or TARGET no
    /// longer lists `operation`.
    fn check_listed(&self, operation: Operation) -> Result<()> {
        if self.airfrog.is_closed() {
            let e = AirfrogError::Closed(None);
            return Err(failure(TransportErrorKind::Other, e));
        }
        if !self.airfrog.target().supports(self.service, operation) {
            let e = AirfrogTargetError::NotListed(self.service, operation);
            return Err(failure(TransportErrorKind::Other, e));
        }
        Ok(())
    }

    async fn run(&self, transaction: Transaction<'_>, timeouts: &Timeouts) -> Result<Vec<u8>> {
        let target = self.open_target()?;
        let max = self.airfrog.max_transfer();
        if transaction.transfer_len > max as usize {
            let e = AirfrogTargetError::TransferTooLarge(transaction.transfer_len, max);
            return Err(failure(TransportErrorKind::Other, e));
        }
        let out_len = match transaction.direction {
            Direction::Out => transaction.transfer_len,
            Direction::In => 0,
        };
        if transaction.out.len() != out_len {
            let e = AirfrogTargetError::OutDataLength(out_len, transaction.out.len());
            return Err(failure(TransportErrorKind::Other, e));
        }
        self.check_listed(self.command)?;

        let timeout_ms = u32::try_from(timeouts.endpoint.as_millis()).unwrap_or(u32::MAX);
        let mut fields = Vec::with_capacity(36 + transaction.out.len());
        fields.extend_from_slice(&timeout_ms.to_le_bytes());
        fields.extend_from_slice(transaction.packet);
        fields.extend_from_slice(transaction.out);

        let after = |e: AirfrogTargetError| failure(TransportErrorKind::AfterSend, e);
        let response = self
            .airfrog
            .target_cmd(
                self.service,
                self.command,
                &fields,
                timeouts.endpoint + RESPONSE_ALLOWANCE,
            )
            .await
            .map_err(|e| match e {
                AirfrogError::Busy(_) => failure(TransportErrorKind::Access, e),
                e => after(e.into()),
            })?;

        let Some((status_bytes, data)) = response.split_first_chunk::<STATUS_LEN>() else {
            let what = format!("{}-byte COMMAND response", response.len());
            return Err(after(AirfrogTargetError::InvalidResponse(what)));
        };
        let status = PicobootStatusCmd::from(*status_bytes);
        self.state().status = *status_bytes;

        let expected = match transaction.direction {
            Direction::In if status.is_ok() => transaction.transfer_len,
            _ => 0,
        };
        if data.len() != expected {
            let what = format!("{} bytes of IN data, expected {expected}", data.len());
            return Err(after(AirfrogTargetError::InvalidResponse(what)));
        }
        if !status.is_ok() {
            debug!("Command failed: {status:?}");
            return Err(Error::PicobootCmdFailure(target, status));
        }
        Ok(data.to_vec())
    }

    async fn reset_interface(&self, timeouts: &Timeouts) -> Result<()> {
        self.open_target()?;
        self.check_listed(self.interface_reset)?;
        self.airfrog
            .target_cmd(
                self.service,
                self.interface_reset,
                &[],
                timeouts.reset + RESPONSE_ALLOWANCE,
            )
            .await
            .map_err(|e| failure(claim_kind(&e), e))?;
        self.state().status = [0; STATUS_LEN];
        Ok(())
    }
}

impl Transport for AirfrogTarget {
    /// From the service: the RP2350 or RP2040 boot ROM, and `None` for
    /// firmware.
    fn target(&self) -> Option<Target> {
        match self.service {
            Service::PICOBOOT_RP2350_SWD => Some(Target::Rp2350),
            Service::PICOBOOT_RP2040_SWD => Some(Target::Rp2040),
            _ => None,
        }
    }

    fn open<'a>(&'a self, target: &'a Target, timeouts: &'a Timeouts) -> BoxFuture<'a, Result<()>> {
        Box::pin(async move {
            self.airfrog
                .claim(timeouts.endpoint)
                .await
                .map_err(|e| failure(claim_kind(&e), e))?;
            let mut state = self.state();
            state.opens += 1;
            state.target = Some(target.clone());
            Ok(())
        })
    }

    fn close(&self) {
        {
            let mut state = self.state();
            if state.opens == 0 {
                warn!("{self} closed more times than it was opened");
                return;
            }
            state.opens -= 1;
        }
        self.airfrog.release();
    }

    fn command<'a>(
        &'a self,
        transaction: Transaction<'a>,
        timeouts: &'a Timeouts,
    ) -> BoxFuture<'a, Result<Vec<u8>>> {
        Box::pin(self.run(transaction, timeouts))
    }

    fn command_status<'a>(
        &'a self,
        _timeouts: &'a Timeouts,
    ) -> BoxFuture<'a, Result<PicobootStatusCmd>> {
        Box::pin(async move {
            self.open_target()?;
            Ok(PicobootStatusCmd::from(self.state().status))
        })
    }

    fn reset<'a>(&'a self, timeouts: &'a Timeouts) -> BoxFuture<'a, Result<()>> {
        Box::pin(self.reset_interface(timeouts))
    }

    fn max_transfer(&self) -> Option<usize> {
        Some(self.airfrog.max_transfer() as usize)
    }
}

/// `airfrog HOST`.
impl fmt::Display for AirfrogTarget {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "airfrog {}", self.airfrog.host())
    }
}
