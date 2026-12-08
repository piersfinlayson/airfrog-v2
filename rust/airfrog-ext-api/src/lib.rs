// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! The WASM API for [Airfrog](https://airfrog.org) extensions written in Rust.
//! See [airfrog-extensions](https://github.com/piersfinlayson/airfrog-extensions)
//! for writing an extension.
//!
//! A module is a type that implements [`Module`], passed to [`main!`].
//! [`Module::start`] is called once. After that the module runs only when one
//! of the other `Module` methods is called.
//!
//! A function that starts an operation returns at once. Its result is passed to
//! [`Module::done`] with the function's `tag`. If the function fails, its
//! result isn't passed. Timer and socket events are passed to
//! [`Module::timer`] and [`Module::socket`].
//!
//! One callback runs at a time, across all modules. A callback that runs for
//! more than 100 ms is terminated and its module stopped.
//!
//! A module is stopped when it doesn't have a timer, socket, event handler or
//! operation in progress.

#![no_std]

pub mod awp;

use core::ffi::{CStr, c_void};
use core::fmt;
use core::ptr::addr_of_mut;

/// Maximum size in bytes of a target transfer, client command, reply or
/// notification.
pub const TRANSFER_MAX: usize = awp::MAX_TRANSFER_MIN;

/// Largest UDP datagram, in bytes. One WiFi frame not including the IP and UDP
/// headers.
pub const UDP_DATAGRAM_MAX: usize = 1472;

/// Longest saved value key, in characters.
pub const VALUE_KEY_MAX: usize = 15;

/// Error from an API function or an asynchronous operation.
///
/// Codes -1 to -99 are the AWP ERROR codes, negated, with the same names.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Error(pub i32);

impl Error {
    /// Another client or extension has claimed the target.
    pub const BUSY: Error = Error::from_awp(awp::ErrorCode::BUSY);
    /// The module hasn't claimed the target.
    pub const NOT_CLAIMED: Error = Error::from_awp(awp::ErrorCode::NOT_CLAIMED);
    /// Operation not currently supported on the target.
    pub const NOT_OFFERED: Error = Error::from_awp(awp::ErrorCode::NOT_OFFERED);
    /// No response from the target.
    pub const TRANSFER_FAILED: Error = Error::from_awp(awp::ErrorCode::TRANSFER_FAILED);
    /// Target memory access faulted.
    pub const MEMORY_FAULT: Error = Error::from_awp(awp::ErrorCode::MEMORY_FAULT);
    /// Invalid argument.
    pub const OUT_OF_RANGE: Error = Error::from_awp(awp::ErrorCode::OUT_OF_RANGE);
    /// Internal Airfrog error.
    pub const INTERNAL_ERROR: Error = Error::from_awp(awp::ErrorCode::INTERNAL_ERROR);
    /// Airfrog is waiting to restart.
    pub const RESTARTING: Error = Error::from_awp(awp::ErrorCode::RESTARTING);
    /// Count or quota limit reached.
    pub const LIMIT: Error = Error(-100);
    /// No saved value with that key, host name not found, or no handler
    /// registered.
    pub const NOT_FOUND: Error = Error(-101);
    /// Socket buffer full. Retry after [`net::Event::Writable`].
    pub const AGAIN: Error = Error(-102);
    /// Not enough free memory on Airfrog.
    pub const NO_MEMORY: Error = Error(-103);
    /// Function not allowed in the current state.
    pub const NOT_NOW: Error = Error(-104);
    /// Connection refused or timed out.
    pub const CONNECT_FAILED: Error = Error(-105);
    /// TLS handshake or certificate check failed.
    pub const TLS_FAILED: Error = Error(-106);
    /// Socket closed by the peer or network lost, or client disconnected.
    pub const CLOSED: Error = Error(-107);
    /// The previous operation of the same kind from this module has not
    /// completed.
    pub const IN_PROGRESS: Error = Error(-108);
    /// Not a handle Airfrog returned to this module.
    pub const INVALID_HANDLE: Error = Error(-109);
    /// The timer has fired or been stopped.
    pub const STOPPED: Error = Error(-110);

    const fn from_awp(code: awp::ErrorCode) -> Error {
        Error(-(code.0 as i32))
    }

    /// Name of the error code, for example "BUSY".
    pub fn name(self) -> &'static str {
        match self {
            Error::BUSY => "BUSY",
            Error::NOT_CLAIMED => "NOT_CLAIMED",
            Error::NOT_OFFERED => "NOT_OFFERED",
            Error::TRANSFER_FAILED => "TRANSFER_FAILED",
            Error::MEMORY_FAULT => "MEMORY_FAULT",
            Error::OUT_OF_RANGE => "OUT_OF_RANGE",
            Error::INTERNAL_ERROR => "INTERNAL_ERROR",
            Error::RESTARTING => "RESTARTING",
            Error::LIMIT => "LIMIT",
            Error::NOT_FOUND => "NOT_FOUND",
            Error::AGAIN => "AGAIN",
            Error::NO_MEMORY => "NO_MEMORY",
            Error::NOT_NOW => "NOT_NOW",
            Error::CONNECT_FAILED => "CONNECT_FAILED",
            Error::TLS_FAILED => "TLS_FAILED",
            Error::CLOSED => "CLOSED",
            Error::IN_PROGRESS => "IN_PROGRESS",
            Error::INVALID_HANDLE => "INVALID_HANDLE",
            Error::STOPPED => "STOPPED",
            _ => "unknown",
        }
    }
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        f.write_str(self.name())
    }
}

pub type Result<T> = core::result::Result<T, Error>;

fn check(r: i32) -> Result<()> {
    if r < 0 { Err(Error(r)) } else { Ok(()) }
}

fn ctx(tag: u32) -> *mut c_void {
    tag as usize as *mut c_void
}

/// An extension module. Each method other than `start` is a callback.
pub trait Module: Sized + 'static {
    /// Module entry point.
    ///
    /// Called once when Airfrog starts, and when the extension is installed or
    /// updated. Typically loads saved values, starts timers and registers
    /// event handlers.
    fn start() -> Self;

    /// Timer callback.
    fn timer(&mut self, _tag: u32, _timer: timer::Timer) {}

    /// Target state event handler.
    fn target(&mut self, _target: &target::Target) {}

    /// Completion callback for an operation.
    ///
    /// On success, the result contains the response data. The comment on each
    /// function that starts an operation describes the response data. For an
    /// operation that returns no data, the response data is empty.
    fn done(&mut self, _tag: u32, _result: Result<&[u8]>) {}

    /// Client command event handler.
    ///
    /// Call [`client::reply`] before returning to set the reply data. If
    /// `client::reply` isn't called, the reply is empty.
    fn command(&mut self, _client: client::Client, _data: &[u8]) {}

    /// Client disconnect event handler.
    fn disconnect(&mut self, _client: client::Client) {}

    /// Socket event callback.
    fn socket(&mut self, _tag: u32, _socket: net::Socket, _event: net::Event) {}
}

/// Exports `afx_start` and the `afx_call_*` functions for a [`Module`].
#[macro_export]
macro_rules! main {
    ($module:ty) => {
        const _: () = {
            static mut AFX_MODULE: Option<$module> = None;

            fn afx_module() -> &'static mut $module {
                unsafe { (*core::ptr::addr_of_mut!(AFX_MODULE)).as_mut().unwrap() }
            }

            #[unsafe(no_mangle)]
            extern "C" fn afx_start() {
                let module = <$module as $crate::Module>::start();
                unsafe { *core::ptr::addr_of_mut!(AFX_MODULE) = Some(module) };
            }

            #[unsafe(no_mangle)]
            extern "C" fn afx_call_timer(_fn: usize, ctx: usize, timer: i32) {
                $crate::Module::timer(afx_module(), ctx as u32, $crate::timer::Timer::__new(timer))
            }

            #[unsafe(no_mangle)]
            extern "C" fn afx_call_target(
                _fn: usize,
                _ctx: usize,
                target: *const $crate::target::Target,
            ) {
                $crate::Module::target(afx_module(), unsafe { &*target })
            }

            #[unsafe(no_mangle)]
            extern "C" fn afx_call_done(
                _fn: usize,
                ctx: usize,
                status: i32,
                data: *const u8,
                len: u32,
            ) {
                $crate::Module::done(afx_module(), ctx as u32, unsafe {
                    $crate::__result(status, data, len)
                })
            }

            #[unsafe(no_mangle)]
            extern "C" fn afx_call_command(
                _fn: usize,
                _ctx: usize,
                client: i32,
                data: *const u8,
                len: u32,
            ) {
                $crate::Module::command(
                    afx_module(),
                    $crate::client::Client::__new(client),
                    unsafe { $crate::__bytes(data, len) },
                )
            }

            #[unsafe(no_mangle)]
            extern "C" fn afx_call_disconnect(_fn: usize, _ctx: usize, client: i32) {
                $crate::Module::disconnect(afx_module(), $crate::client::Client::__new(client))
            }

            #[unsafe(no_mangle)]
            extern "C" fn afx_call_socket(
                _fn: usize,
                ctx: usize,
                socket: i32,
                event: i32,
                status: i32,
                data: *const u8,
                len: u32,
            ) {
                if let Some(event) = unsafe { $crate::net::Event::__new(event, status, data, len) }
                {
                    $crate::Module::socket(
                        afx_module(),
                        ctx as u32,
                        $crate::net::Socket::__new(socket),
                        event,
                    )
                }
            }
        };
    };
}

/// Stops the module when the current callback returns.
///
/// Airfrog then:
/// - releases the target, if the module has claimed the target
/// - closes every socket the module opened
/// - stops every timer the module started
/// - removes every event handler the module registered
///
/// The module is not run again until Airfrog restarts or the extension is
/// reinstalled.
pub fn stop() -> Result<()> {
    check(unsafe { sys::afx_stop() })
}

/// Milliseconds since Airfrog booted.
pub fn uptime_ms() -> u64 {
    unsafe { sys::afx_uptime_ms() }
}

/// Executes an AWP AIRFROG_CMD get command, for example
/// [`awp::Command::GET_HW_INFO`].
///
/// `fields` contains the request fields, in AWP wire format, and is empty for
/// a command without request fields. Copies up to `response.len()` bytes of
/// the response, in AWP wire format, into `response`. Returns the length of the response, which can be more
/// than `response.len()`.
///
/// Fails with:
/// - [`Error::OUT_OF_RANGE`] if `command` is not an AWP AIRFROG_CMD get
///   command, or `fields` is invalid for it, for example an unknown extension
///   name for [`awp::Command::GET_EXTENSION_METADATA`]
/// - [`Error::NO_MEMORY`]
/// - [`Error::INTERNAL_ERROR`] if the command failed
pub fn airfrog_get(command: awp::Command, fields: &[u8], response: &mut [u8]) -> Result<usize> {
    let mut len = 0;
    check(unsafe {
        sys::afx_airfrog_get(
            command.0,
            fields.as_ptr(),
            fields.len() as u32,
            response.as_mut_ptr(),
            response.len() as u32,
            &mut len,
        )
    })?;
    Ok(len as usize)
}

/// Fills `buf` with random bytes from the ESP32 hardware random number
/// generator.
pub fn random_fill(buf: &mut [u8]) -> Result<()> {
    check(unsafe { sys::afx_random_fill(buf.as_mut_ptr(), buf.len() as u32) })
}

/// Reads a little-endian 16-bit value from response data. Returns `None` if
/// `data` is shorter than 2 bytes.
pub fn u16(data: &[u8]) -> Option<u16> {
    Some(u16::from_le_bytes(data.get(..2)?.try_into().ok()?))
}

/// Reads a little-endian 32-bit value from response data. Returns `None` if
/// `data` is shorter than 4 bytes.
pub fn u32(data: &[u8]) -> Option<u32> {
    Some(u32::from_le_bytes(data.get(..4)?.try_into().ok()?))
}

pub mod timer {
    //! Timers.
    //!
    //! A period under the minimum, 50 ms, is not rejected. Instead, the timer
    //! runs at the minimum. The minimum may change in later firmware releases.

    use super::*;

    /// Timer handle.
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    pub struct Timer(i32);

    /// Starts a timer that calls [`Module::timer`] with `tag` once, after `ms`
    /// milliseconds.
    ///
    /// Fails with [`Error::NO_MEMORY`].
    pub fn once(ms: u32, tag: u32) -> Result<Timer> {
        start(ms, false, tag)
    }

    /// Starts a timer that calls [`Module::timer`] with `tag` every `ms`
    /// milliseconds.
    ///
    /// Fails with [`Error::NO_MEMORY`].
    pub fn every(ms: u32, tag: u32) -> Result<Timer> {
        start(ms, true, tag)
    }

    fn start(ms: u32, repeat: bool, tag: u32) -> Result<Timer> {
        let mut timer = 0;
        check(unsafe { sys::afx_timer_start(ms, repeat, sys::CALL, ctx(tag), &mut timer) })?;
        Ok(Timer(timer))
    }

    impl Timer {
        #[doc(hidden)]
        pub fn __new(handle: i32) -> Timer {
            Timer(handle)
        }

        /// Stops the timer. The timer callback is not called again.
        ///
        /// Fails with [`Error::STOPPED`] if the timer has fired or been
        /// stopped.
        pub fn stop(self) -> Result<()> {
            check(unsafe { sys::afx_timer_stop(self.0) })
        }
    }
}

pub mod target {
    //! Target state, claiming the target and target commands.
    //!
    //! Claiming the target provides exclusive use of the target (AWP CLAIM).
    //! Some target commands require the target to be claimed. Those commands
    //! fail with [`Error::NOT_CLAIMED`] if the module hasn't claimed the
    //! target. A target claimed by a module stays claimed until [`release`]
    //! or the module stops. Unlike a target claimed by an AWP client, the
    //! claim doesn't time out.
    //!
    //! A target service is a set of operations Airfrog performs on the target,
    //! for example reading target memory over SWD (AWP services). Each target
    //! command function sends a command for one operation (AWP TARGET_CMD) and
    //! returns immediately. Airfrog passes the result to [`Module::done`] with
    //! the tag.
    //!
    //! A module can have at most one target command in progress. Each target
    //! command function fails with [`Error::OUT_OF_RANGE`] for an invalid
    //! argument, [`Error::IN_PROGRESS`], or [`Error::NO_MEMORY`]. The error passed to `Module::done`
    //! is the code of any ERROR that AWP TARGET_CMD can return.
    //!
    //! A pin name is an Airfrog connector pin name, for example "J1-4", or a
    //! (target) name from the active pin map, at most 8 characters. The active
    //! pin map is part of the board currently selected in the Airfrog
    //! settings, and contains:
    //! - pin names
    //! - the reset pin and boot pin
    //! - the reset timing

    use super::*;
    use core::ops::BitOr;

    macro_rules! bits {
        ($t:ty) => {
            impl $t {
                /// No bits set.
                pub const EMPTY: Self = Self(0);

                /// Returns true if every bit set in `other` is set in `self`.
                pub fn contains(self, other: Self) -> bool {
                    self.0 & other.0 == other.0
                }
            }

            impl BitOr for $t {
                type Output = Self;

                fn bitor(self, other: Self) -> Self {
                    Self(self.0 | other.0)
                }
            }
        };
    }

    bits!(awp::TargetSwd);
    bits!(awp::TargetFwFlag);
    bits!(awp::ReadFlag);
    bits!(awp::IdentifyFlag);

    /// Target state (AWP TARGET).
    #[repr(C)]
    #[derive(Clone, Copy, Debug)]
    pub struct Target {
        /// Size of this structure as provided by the firmware. Fields that
        /// start at or after this offset are not set.
        pub size: u32,
        state: u32,
        swd: u32,
        /// TARGETID register, 0 if not read.
        pub targetid: u32,
        firmware: u32,
        fw_flags: u32,
    }

    impl Target {
        /// [`awp::TargetState::IDENTIFYING`] from a reset or [`identify`]
        /// until identification completes.
        pub fn state(&self) -> awp::TargetState {
            awp::TargetState(self.state as u16)
        }

        pub fn swd(&self) -> awp::TargetSwd {
            awp::TargetSwd(self.swd as u16)
        }

        /// Firmware identified on the target.
        pub fn firmware(&self) -> awp::Firmware {
            awp::Firmware(self.firmware)
        }

        pub fn fw_flags(&self) -> awp::TargetFwFlag {
            awp::TargetFwFlag(self.fw_flags as u16)
        }
    }

    /// Registers [`Module::target`] as the target state event handler.
    ///
    /// `Module::target` is called with the current state after the calling
    /// function returns, then on every target change.
    pub fn on_target() -> Result<()> {
        check(unsafe { sys::afx_on_target(sys::CALL, core::ptr::null_mut()) })
    }

    /// Removes the target state event handler.
    ///
    /// Fails with [`Error::NOT_FOUND`] if no handler is registered.
    pub fn on_target_remove() -> Result<()> {
        check(unsafe { sys::afx_on_target_remove() })
    }

    /// Claims the target. Succeeds if the module has already claimed the
    /// target.
    ///
    /// Fails with:
    /// - [`Error::BUSY`] if another client or extension has claimed the target
    /// - [`Error::RESTARTING`] if Airfrog is waiting to restart
    pub fn claim() -> Result<()> {
        check(unsafe { sys::afx_claim() })
    }

    /// Releases the target and every pin set with [`gpio_set`].
    ///
    /// If a target command that requires the claim is in progress, the target
    /// is released when the command completes.
    ///
    /// Fails with [`Error::NOT_CLAIMED`] if the module hasn't claimed the
    /// target.
    pub fn release() -> Result<()> {
        check(unsafe { sys::afx_release() })
    }

    /// Returns true if Airfrog currently offers the target service operation.
    pub fn offers(service: awp::Service, operation: awp::Operation) -> bool {
        unsafe { sys::afx_target_offers(service.0, operation.0) != 0 }
    }

    /// Sends a target command (AWP TARGET_CMD).
    ///
    /// `fields` are the request fields for the operation, in AWP wire format.
    pub fn cmd(
        service: awp::Service,
        operation: awp::Operation,
        fields: &[u8],
        tag: u32,
    ) -> Result<()> {
        check(unsafe {
            sys::afx_target_cmd(
                service.0,
                operation.0,
                fields.as_ptr(),
                fields.len() as u32,
                sys::CALL,
                ctx(tag),
            )
        })
    }

    /// Resets the target using the reset pin and reset timing from the active
    /// pin map.
    ///
    /// Requires the target to be claimed.
    pub fn reset(tag: u32) -> Result<()> {
        cmd(awp::Service::RESET, awp::Operation::RESET_RESET, &[], tag)
    }

    /// Resets the target into its bootloader using the reset pin, boot pin and
    /// reset timing of the active pin map.
    ///
    /// Requires the target to be claimed.
    pub fn reset_boot(tag: u32) -> Result<()> {
        cmd(
            awp::Service::RESET,
            awp::Operation::RESET_RESET_BOOT,
            &[],
            tag,
        )
    }

    /// Pins and timing for [`reset_pins`] (AWP RESET_PINS fields).
    #[derive(Clone, Copy, Debug)]
    pub struct ResetPins<'a> {
        /// Pin name.
        pub reset_pin: &'a CStr,
        /// Level that holds the target in reset.
        pub reset_level: awp::PinLevel,
        /// Time reset is held.
        pub reset_ms: u16,
        /// Pin name, or `None` for no boot pin.
        pub boot_pin: Option<&'a CStr>,
        /// Level that selects the bootloader.
        pub boot_level: awp::PinLevel,
        /// Time from reset starting to setting the boot pin.
        pub boot_delay_ms: u16,
        /// Time the boot pin is held after reset ends.
        pub boot_hold_ms: u16,
    }

    #[inline(always)]
    fn put_pin(f: &mut [u8], pin: &CStr) -> Result<()> {
        let pin = pin.to_bytes();
        if pin.len() > awp::PIN_NAME_LEN {
            return Err(Error::OUT_OF_RANGE);
        }
        f[..pin.len()].copy_from_slice(pin);
        Ok(())
    }

    #[inline(always)]
    fn put16(f: &mut [u8], v: u16) {
        f[..2].copy_from_slice(&v.to_le_bytes());
    }

    #[inline(always)]
    fn put32(f: &mut [u8], v: u32) {
        f[..4].copy_from_slice(&v.to_le_bytes());
    }

    /// Resets the target using the pins and timing in a [`ResetPins`].
    ///
    /// Requires the target to be claimed.
    ///
    /// Fails with [`Error::OUT_OF_RANGE`] if:
    /// - reset_pin or boot_pin is an invalid pin name
    /// - reset_pin or boot_pin doesn't support the requested level
    /// - reset_ms, boot_delay_ms or boot_hold_ms is over 10,000
    /// - reset_ms is 0
    /// - boot_pin is set and boot_delay_ms isn't less than reset_ms
    pub fn reset_pins(pins: &ResetPins, tag: u32) -> Result<()> {
        let mut f = [0u8; awp::RESET_PINS_LEN];
        put_pin(&mut f[awp::RESET_PINS_RESET_PIN_OFFSET..], pins.reset_pin)?;
        if let Some(boot_pin) = pins.boot_pin {
            put_pin(&mut f[awp::RESET_PINS_BOOT_PIN_OFFSET..], boot_pin)?;
        }
        put16(
            &mut f[awp::RESET_PINS_RESET_LEVEL_OFFSET..],
            pins.reset_level.0,
        );
        put16(&mut f[awp::RESET_PINS_RESET_MS_OFFSET..], pins.reset_ms);
        put16(
            &mut f[awp::RESET_PINS_BOOT_LEVEL_OFFSET..],
            pins.boot_level.0,
        );
        put16(
            &mut f[awp::RESET_PINS_BOOT_DELAY_MS_OFFSET..],
            pins.boot_delay_ms,
        );
        put16(
            &mut f[awp::RESET_PINS_BOOT_HOLD_MS_OFFSET..],
            pins.boot_hold_ms,
        );
        cmd(
            awp::Service::RESET,
            awp::Operation::RESET_RESET_PINS,
            &f,
            tag,
        )
    }

    /// [`swd_read`] access size in bytes.
    #[repr(u16)]
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    pub enum Width {
        Byte = 1,
        HalfWord = 2,
        Word = 4,
    }

    /// Reads target memory over SWD.
    ///
    /// - `address`: start address, a multiple of width
    /// - `length`: bytes to read, a multiple of width, at most [`TRANSFER_MAX`]
    /// - `flags`: [`awp::ReadFlag::NON_SECURE`] is required when [`Target::swd`]
    ///   has [`awp::TargetSwd::SECURE_STATE`] set and
    ///   [`awp::TargetSwd::SECURE_ACCESS`] clear
    ///
    /// Doesn't require the target to be claimed. On success, the response data
    /// is the memory contents. A read that faults fails with
    /// [`Error::MEMORY_FAULT`].
    pub fn swd_read(
        address: u32,
        length: u32,
        width: Width,
        flags: awp::ReadFlag,
        tag: u32,
    ) -> Result<()> {
        let mut f = [0u8; awp::SWD_READ_LEN];
        put32(&mut f[awp::SWD_READ_ADDRESS_OFFSET..], address);
        put32(&mut f[awp::SWD_READ_LENGTH_OFFSET..], length);
        put16(&mut f[awp::SWD_READ_WIDTH_OFFSET..], width as u16);
        put16(&mut f[awp::SWD_READ_FLAGS_OFFSET..], flags.0);
        cmd(
            awp::Service::SWD_MEMORY,
            awp::Operation::SWD_MEMORY_READ,
            &f,
            tag,
        )
    }

    /// Sets an Airfrog pin to `level`.
    ///
    /// The pin keeps the level until the pin is set again or the target is
    /// released. Requires the target to be claimed.
    pub fn gpio_set(pin: &CStr, level: awp::PinLevel, tag: u32) -> Result<()> {
        let mut f = [0u8; awp::GPIO_SET_LEN];
        put_pin(&mut f[awp::GPIO_SET_PIN_OFFSET..], pin)?;
        put16(&mut f[awp::GPIO_SET_LEVEL_OFFSET..], level.0);
        cmd(awp::Service::GPIO, awp::Operation::GPIO_SET, &f, tag)
    }

    /// Reads the level of an Airfrog pin.
    ///
    /// Requires the target to be claimed. On success, the response data is
    /// the pin [`awp::PinLevel`], 2 bytes, followed by 2 reserved bytes, as in AWP
    /// GPIO GET. Read the level with [`u16`](crate::u16).
    pub fn gpio_get(pin: &CStr, tag: u32) -> Result<()> {
        let mut f = [0u8; awp::GPIO_GET_LEN];
        put_pin(&mut f[awp::GPIO_GET_PIN_OFFSET..], pin)?;
        cmd(awp::Service::GPIO, awp::Operation::GPIO_GET, &f, tag)
    }

    /// PICOBOOT command status, as GET_COMMAND_STATUS returns it (RP2350
    /// datasheet section 5.6.5.2, AWP PICOBOOT COMMAND response status).
    #[repr(C)]
    #[derive(Clone, Copy, Debug)]
    pub struct PicobootStatus {
        /// dToken.
        pub token: u32,
        /// dStatusCode. 0 is OK.
        pub status_code: u32,
        /// bCmdId.
        pub cmd_id: u8,
        /// bInProgress.
        pub in_progress: u8,
        pub reserved: [u8; 6],
    }

    impl PicobootStatus {
        /// Reads the status from the start of response data. Returns `None` if
        /// `data` is shorter than [`awp::PICOBOOT_STATUS_LEN`].
        pub fn from_bytes(data: &[u8]) -> Option<PicobootStatus> {
            let d = data.get(..awp::PICOBOOT_STATUS_LEN)?;
            Some(PicobootStatus {
                token: crate::u32(d)?,
                status_code: crate::u32(&d[4..])?,
                cmd_id: d[8],
                in_progress: d[9],
                reserved: d[10..].try_into().ok()?,
            })
        }
    }

    /// Fields for the commands with up to [`TRANSFER_MAX`] bytes of data. One
    /// buffer serves every command because Airfrog copies the fields before
    /// the command function returns.
    static mut FIELDS: [u8; awp::PICOBOOT_HEAD + TRANSFER_MAX] =
        [0; awp::PICOBOOT_HEAD + TRANSFER_MAX];

    fn cmd_data(
        service: awp::Service,
        operation: awp::Operation,
        head: &[u8],
        data: &[u8],
        tag: u32,
    ) -> Result<()> {
        if data.len() > TRANSFER_MAX {
            return Err(Error::OUT_OF_RANGE);
        }
        let f = unsafe { &mut *addr_of_mut!(FIELDS) };
        let len = head.len() + data.len();
        f[..head.len()].copy_from_slice(head);
        f[head.len()..len].copy_from_slice(data);
        cmd(service, operation, &f[..len], tag)
    }

    fn picoboot_command(
        service: awp::Service,
        operation: awp::Operation,
        timeout_ms: u32,
        packet: &[u8; awp::PICOBOOT_PACKET_LEN],
        out: &[u8],
        tag: u32,
    ) -> Result<()> {
        let mut head = [0u8; awp::PICOBOOT_HEAD];
        put32(&mut head[awp::PICOBOOT_TIMEOUT_MS_OFFSET..], timeout_ms);
        head[awp::PICOBOOT_PACKET_OFFSET..][..awp::PICOBOOT_PACKET_LEN].copy_from_slice(packet);
        cmd_data(service, operation, &head, out, tag)
    }

    /// Executes a PICOBOOT command on an RP2350.
    ///
    /// - `timeout_ms`: command timeout in milliseconds, or 0 for the Airfrog
    ///   default timeout
    /// - `packet`: PICOBOOT command packet
    /// - `out`: the data phase of a command that sends data to the target, at
    ///   most [`TRANSFER_MAX`] bytes, or empty
    ///
    /// Requires the target to be claimed. On success, the response data is a
    /// [`PicobootStatus`], followed by the data phase of a command that returns
    /// data. If the target rejects the command, the result is `Ok`, and
    /// status_code in the `PicobootStatus` contains the PICOBOOT error.
    pub fn picoboot_rp2350_command(
        timeout_ms: u32,
        packet: &[u8; awp::PICOBOOT_PACKET_LEN],
        out: &[u8],
        tag: u32,
    ) -> Result<()> {
        picoboot_command(
            awp::Service::PICOBOOT_RP2350_SWD,
            awp::Operation::PICOBOOT_RP2350_SWD_COMMAND,
            timeout_ms,
            packet,
            out,
            tag,
        )
    }

    /// Resets the RP2350 PICOBOOT interface (PICOBOOT INTERFACE_RESET).
    ///
    /// Requires the target to be claimed.
    pub fn picoboot_rp2350_interface_reset(tag: u32) -> Result<()> {
        cmd(
            awp::Service::PICOBOOT_RP2350_SWD,
            awp::Operation::PICOBOOT_RP2350_SWD_INTERFACE_RESET,
            &[],
            tag,
        )
    }

    /// Executes a PICOBOOT command on an RP2040.
    ///
    /// Parameters and response data are as for [`picoboot_rp2350_command`].
    pub fn picoboot_rp2040_command(
        timeout_ms: u32,
        packet: &[u8; awp::PICOBOOT_PACKET_LEN],
        out: &[u8],
        tag: u32,
    ) -> Result<()> {
        picoboot_command(
            awp::Service::PICOBOOT_RP2040_SWD,
            awp::Operation::PICOBOOT_RP2040_SWD_COMMAND,
            timeout_ms,
            packet,
            out,
            tag,
        )
    }

    /// Resets the RP2040 PICOBOOT interface (PICOBOOT INTERFACE_RESET).
    ///
    /// Requires the target to be claimed.
    pub fn picoboot_rp2040_interface_reset(tag: u32) -> Result<()> {
        cmd(
            awp::Service::PICOBOOT_RP2040_SWD,
            awp::Operation::PICOBOOT_RP2040_SWD_INTERFACE_RESET,
            &[],
            tag,
        )
    }

    /// Sends a PICOBOOT or One ROM picobootx command to the One ROM firmware.
    ///
    /// Parameters and response data are as for [`picoboot_rp2350_command`].
    pub fn picoboot_oricp_command(
        timeout_ms: u32,
        packet: &[u8; awp::PICOBOOT_PACKET_LEN],
        out: &[u8],
        tag: u32,
    ) -> Result<()> {
        picoboot_command(
            awp::Service::PICOBOOT_ORICP,
            awp::Operation::PICOBOOT_ORICP_COMMAND,
            timeout_ms,
            packet,
            out,
            tag,
        )
    }

    /// Resets the One ROM firmware PICOBOOT interface (PICOBOOT
    /// INTERFACE_RESET).
    ///
    /// Requires the target to be claimed.
    pub fn picoboot_oricp_interface_reset(tag: u32) -> Result<()> {
        cmd(
            awp::Service::PICOBOOT_ORICP,
            awp::Operation::PICOBOOT_ORICP_INTERFACE_RESET,
            &[],
            tag,
        )
    }

    /// Sends an RBCP command frame to the One ROM firmware.
    ///
    /// - `timeout_ms`: command timeout in milliseconds, or 0 for the Airfrog
    ///   default timeout
    /// - `length`: bytes of RBCP response data to return, at most
    ///   [`TRANSFER_MAX`]
    /// - `frame`: the RBCP command frame, at most `TRANSFER_MAX` bytes
    ///
    /// Requires the target to be claimed. On success, the response data is
    /// the 8-byte RBCP response header, followed by `length` bytes of RBCP
    /// response data.
    pub fn rbcp_frame(timeout_ms: u32, length: u32, frame: &[u8], tag: u32) -> Result<()> {
        let mut head = [0u8; awp::RBCP_HEAD];
        put32(&mut head[awp::RBCP_TIMEOUT_MS_OFFSET..], timeout_ms);
        put32(&mut head[awp::RBCP_LENGTH_OFFSET..], length);
        cmd_data(
            awp::Service::RBCP_ORICP,
            awp::Operation::RBCP_ORICP_FRAME,
            &head,
            frame,
            tag,
        )
    }

    /// Re-identifies the target (AWP IDENTIFY).
    ///
    /// `firmware` is the firmware to check, in order, over the protocol of
    /// each firmware.
    ///
    /// Requires the target to be claimed. On success, the response data is a
    /// 2-byte count, followed by a 2-byte [`awp::IdentifyResult`] per firmware.
    pub fn identify(flags: awp::IdentifyFlag, firmware: &[awp::Firmware], tag: u32) -> Result<()> {
        check(unsafe {
            sys::afx_identify(
                flags.0,
                firmware.as_ptr().cast(),
                firmware.len() as u32,
                sys::CALL,
                ctx(tag),
            )
        })
    }
}

pub mod client {
    //! Clients.
    //!
    //! A client is a program connected to Airfrog over AWP, for example the
    //! extension UI. A client sends the module a command (AWP EXT_CMD) and
    //! waits for the reply, which the module sets with [`reply`] before
    //! returning from [`Module::command`]. The module can send a notification
    //! (AWP EXT_NOTIFY) to a client at any time.

    use super::*;

    /// Identifies a client connection.
    ///
    /// After the client disconnects, [`Client::notify`] fails with
    /// [`Error::CLOSED`], even if another client has connected since.
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    pub struct Client(i32);

    impl Client {
        /// Every logged-in client, or every client when Airfrog has no
        /// password. Use with [`Client::notify`].
        pub const ALL: Client = Client(0);

        #[doc(hidden)]
        pub fn __new(handle: i32) -> Client {
            Client(handle)
        }

        /// Sends a notification of at most [`TRANSFER_MAX`] bytes.
        ///
        /// Fails with:
        /// - [`Error::CLOSED`] if the client has disconnected
        /// - [`Error::OUT_OF_RANGE`] if `data` is longer than `TRANSFER_MAX`
        /// - [`Error::NO_MEMORY`]
        pub fn notify(self, data: &[u8]) -> Result<()> {
            check(unsafe { sys::afx_notify(self.0, data.as_ptr(), data.len() as u32) })
        }
    }

    /// Registers [`Module::command`] as the client command event handler.
    ///
    /// Without a registered handler, client commands fail with AWP ERROR
    /// NOT_OFFERED.
    pub fn on_command() -> Result<()> {
        check(unsafe { sys::afx_on_command(sys::CALL, core::ptr::null_mut()) })
    }

    /// Removes the client command event handler.
    ///
    /// Fails with [`Error::NOT_FOUND`] if no handler is registered.
    pub fn on_command_remove() -> Result<()> {
        check(unsafe { sys::afx_on_command_remove() })
    }

    /// Registers [`Module::disconnect`] as the client disconnect event handler.
    ///
    /// The handler is called when a client that has sent a command to the
    /// module disconnects.
    pub fn on_disconnect() -> Result<()> {
        check(unsafe { sys::afx_on_disconnect(sys::CALL, core::ptr::null_mut()) })
    }

    /// Removes the client disconnect event handler.
    ///
    /// Fails with [`Error::NOT_FOUND`] if no handler is registered.
    pub fn on_disconnect_remove() -> Result<()> {
        check(unsafe { sys::afx_on_disconnect_remove() })
    }

    /// Sets the reply data for the command being handled, replacing any reply
    /// data set before.
    ///
    /// Fails with:
    /// - [`Error::NOT_NOW`] if called outside [`Module::command`]
    /// - [`Error::OUT_OF_RANGE`] if `data` is longer than [`TRANSFER_MAX`]
    /// - [`Error::NO_MEMORY`]
    pub fn reply(data: &[u8]) -> Result<()> {
        check(unsafe { sys::afx_reply(data.as_ptr(), data.len() as u32) })
    }
}

pub mod net {
    //! Network.
    //!
    //! A module can open TCP connections, TLS connections and UDP sockets to
    //! other hosts over IPv4. Airfrog passes each socket event to
    //! [`Module::socket`] with the tag.
    //!
    //! Airfrog has a limited number of sockets for all extensions to use, first
    //! come first served. TLS sockets have a separate limit. Opening a socket
    //! fails with [`Error::LIMIT`] when there is no socket free.

    use super::*;

    /// Socket handle.
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    pub struct Socket(i32);

    /// Socket event.
    pub enum Event<'a> {
        /// Connection result. On failure, the socket is closed and the error
        /// is one of:
        /// - [`Error::NOT_FOUND`]
        /// - [`Error::CONNECT_FAILED`]
        /// - [`Error::TLS_FAILED`]
        /// - [`Error::NO_MEMORY`]
        Open(Result<()>),
        /// Data received. For TCP, the data is the next part of the stream.
        /// For UDP, the data is one datagram.
        Data(&'a [u8]),
        /// The socket is ready for more data, after [`Socket::send`] failed
        /// with [`Error::AGAIN`] or sent only part of the data.
        Writable,
        /// Closed by the peer, or the network was lost.
        Closed,
    }

    impl Event<'_> {
        #[doc(hidden)]
        pub unsafe fn __new(
            event: i32,
            status: i32,
            data: *const u8,
            len: u32,
        ) -> Option<Event<'static>> {
            match event {
                1 => Some(Event::Open(check(status))),
                2 => Some(Event::Data(unsafe { __bytes(data, len) })),
                3 => Some(Event::Writable),
                4 => Some(Event::Closed),
                _ => None,
            }
        }
    }

    fn socket(r: i32, socket: i32) -> Result<Socket> {
        check(r)?;
        Ok(Socket(socket))
    }

    /// Opens a TCP connection to `host`, a host name or IPv4 address.
    ///
    /// Airfrog passes each socket event to [`Module::socket`] with `tag`,
    /// starting with [`Event::Open`].
    ///
    /// Fails with:
    /// - [`Error::LIMIT`] if no socket is free
    /// - [`Error::NO_MEMORY`]
    pub fn tcp_connect(host: &CStr, port: u16, tag: u32) -> Result<Socket> {
        let mut s = 0;
        socket(
            unsafe { sys::afx_tcp_connect(host.as_ptr(), port, sys::CALL, ctx(tag), &mut s) },
            s,
        )
    }

    /// [`tls_connect`] `ca_pem` value that selects the built-in CA certificate
    /// bundle.
    pub const CA_BUNDLE: &CStr = c"";

    /// Opens a TLS connection.
    ///
    /// Parameters are as for [`tcp_connect`], plus `ca_pem`, a PEM CA
    /// certificate to verify the server certificate against, or
    /// [`CA_BUNDLE`].
    ///
    /// The server certificate must match `host`. Certificate validity dates are
    /// not checked.
    ///
    /// Airfrog sets aside the memory of the TLS handshake when the connection
    /// is opened, before the host name is looked up.
    ///
    /// Fails with:
    /// - [`Error::LIMIT`] if no socket, or no TLS socket, is free
    /// - [`Error::NO_MEMORY`] if there isn't enough memory for the socket and
    ///   its TLS handshake
    pub fn tls_connect(host: &CStr, port: u16, ca_pem: &CStr, tag: u32) -> Result<Socket> {
        let mut s = 0;
        socket(
            unsafe {
                sys::afx_tls_connect(
                    host.as_ptr(),
                    port,
                    ca_pem.as_ptr(),
                    sys::CALL,
                    ctx(tag),
                    &mut s,
                )
            },
            s,
        )
    }

    /// Opens a UDP socket that sends to and receives from a single host and
    /// port. Parameters and errors are as for [`tcp_connect`].
    pub fn udp_open(host: &CStr, port: u16, tag: u32) -> Result<Socket> {
        let mut s = 0;
        socket(
            unsafe { sys::afx_udp_open(host.as_ptr(), port, sys::CALL, ctx(tag), &mut s) },
            s,
        )
    }

    impl Socket {
        #[doc(hidden)]
        pub fn __new(handle: i32) -> Socket {
            Socket(handle)
        }

        /// Sends data on the socket. Returns the number of bytes sent.
        ///
        /// - TCP: sends as many bytes as fit in the socket buffer, so the
        ///   number sent can be less than `data.len()`.
        /// - UDP: sends `data` as one datagram of at most [`UDP_DATAGRAM_MAX`]
        ///   bytes.
        ///
        /// Fails with:
        /// - [`Error::NOT_NOW`] if the socket hasn't connected yet
        /// - [`Error::AGAIN`] if the socket buffer is full
        /// - [`Error::CLOSED`] if the socket has closed
        /// - [`Error::OUT_OF_RANGE`] if a UDP datagram is longer than
        ///   `UDP_DATAGRAM_MAX`
        pub fn send(self, data: &[u8]) -> Result<usize> {
            let mut sent = 0;
            check(unsafe {
                sys::afx_socket_send(self.0, data.as_ptr(), data.len() as u32, &mut sent)
            })?;
            Ok(sent as usize)
        }

        /// Closes the socket. No more events for the socket are reported after
        /// this call.
        ///
        /// Fails with [`Error::CLOSED`] if the socket has already closed.
        pub fn close(self) -> Result<()> {
            check(unsafe { sys::afx_socket_close(self.0) })
        }
    }
}

pub mod value {
    //! Saved values.
    //!
    //! Saved values are stored in Airfrog non-volatile storage. They are
    //! referenced by key, and the same key name can be used by different
    //! extension modules. A module can only access its own saved keys.
    //!
    //! Saved values survive Airfrog restarts and extension updates, and are
    //! deleted when the extension is removed.
    //!
    //! A key is 1 to [`VALUE_KEY_MAX`] characters long, using ASCII letters,
    //! digits, '-' and '_'.
    //!
    //! Each extension has a 4,096-byte quota for saved values. Each saved value
    //! uses the value length rounded up to a multiple of 32 bytes, plus 96
    //! bytes of overhead. The quota may change up or down in later firmware
    //! releases.
    //!
    //! Saving and deleting write to flash, which can take tens of milliseconds,
    //! so both are operations with a completion callback. A module can have one
    //! save or delete in progress at a time.

    use super::*;

    /// Loads a saved value.
    ///
    /// Copies up to `value.len()` bytes of the saved value into `value`.
    /// Returns the length of the saved value, which can be more than
    /// `value.len()`. While a save or delete of the key is in progress, the
    /// value loaded is the value from before the save or delete.
    ///
    /// Fails with:
    /// - [`Error::NOT_FOUND`] if no value is saved under `key`
    /// - [`Error::OUT_OF_RANGE`] if the key is invalid
    /// - [`Error::NO_MEMORY`]
    /// - [`Error::INTERNAL_ERROR`] if the value couldn't be read from flash
    pub fn load(key: &CStr, value: &mut [u8]) -> Result<usize> {
        let mut len = 0;
        check(unsafe {
            sys::afx_value_load(
                key.as_ptr(),
                value.as_mut_ptr(),
                value.len() as u32,
                &mut len,
            )
        })?;
        Ok(len as usize)
    }

    /// Saves a value, replacing any existing using the same key.
    ///
    /// Airfrog passes the result to [`Module::done`] with `tag` once the value
    /// is written to flash. The error passed to `Module::done` is one of:
    /// - [`Error::LIMIT`] if the Airfrog saved-value flash is full
    /// - [`Error::INTERNAL_ERROR`] if the flash write fails
    ///
    /// Fails with:
    /// - [`Error::IN_PROGRESS`] if another save or delete is in progress
    /// - [`Error::LIMIT`] if the value would exceed the extension quota
    /// - [`Error::OUT_OF_RANGE`] if the key is invalid
    /// - [`Error::NO_MEMORY`]
    pub fn save(key: &CStr, value: &[u8], tag: u32) -> Result<()> {
        check(unsafe {
            sys::afx_value_save(
                key.as_ptr(),
                value.as_ptr(),
                value.len() as u32,
                sys::CALL,
                ctx(tag),
            )
        })
    }

    /// Deletes a saved value.
    ///
    /// Airfrog passes the result to [`Module::done`] with `tag` once the value
    /// is deleted from flash. The error passed to `Module::done` is
    /// [`Error::INTERNAL_ERROR`] if the flash write fails.
    ///
    /// Fails with:
    /// - [`Error::IN_PROGRESS`] if another save or delete is in progress
    /// - [`Error::NOT_FOUND`] if no value is saved under `key`
    /// - [`Error::OUT_OF_RANGE`] if the key is invalid
    /// - [`Error::NO_MEMORY`]
    pub fn delete(key: &CStr, tag: u32) -> Result<()> {
        check(unsafe { sys::afx_value_delete(key.as_ptr(), sys::CALL, ctx(tag)) })
    }
}

pub mod led {
    //! The status LED and the RGB LED.
    //!
    //! Each function does the same as its AWP AIRFROG_CMD command. Read the
    //! status LED override with [`airfrog_get`] and
    //! [`awp::Command::GET_STATUS_LED`], and the RGB LED colours with
    //! [`awp::Command::GET_RGB`].

    use super::*;

    /// Sets or clears the status LED override, as
    /// [`awp::Command::SET_STATUS_LED`]. [`awp::StatusLedMode::AUTO`] clears
    /// it.
    ///
    /// Fails with [`Error::OUT_OF_RANGE`] if `mode` isn't one of
    /// [`awp::StatusLedMode::ALL`].
    pub fn status_set(mode: awp::StatusLedMode) -> Result<()> {
        check(unsafe { sys::afx_status_led_set(mode.0 as u32) })
    }

    /// Sets the RGB LED colours, as [`awp::Command::SET_RGB`]. Each colour is
    /// red, green and blue, starting with the on-board LED.
    ///
    /// `flags` is [`awp::RgbFlag::CURRENT`], [`awp::RgbFlag::BOOT`] or both.
    /// `colours` has 1 to GET_RGB's max_count colours.
    ///
    /// Airfrog passes the result to [`Module::done`] with `tag` once the
    /// colours are set or stored, as `flags` selects. The error passed to
    /// `Module::done` is one of:
    /// - [`Error::LIMIT`] if Airfrog's settings storage is full
    /// - [`Error::INTERNAL_ERROR`] for any other failure
    ///
    /// Fails with:
    /// - [`Error::OUT_OF_RANGE`] in the cases where SET_RGB fails with
    ///   OUT_OF_RANGE
    /// - [`Error::IN_PROGRESS`] if the previous `rgb_set` hasn't completed
    /// - [`Error::NO_MEMORY`]
    pub fn rgb_set(flags: awp::RgbFlag, colours: &[[u8; 3]], tag: u32) -> Result<()> {
        check(unsafe {
            sys::afx_rgb_set(
                flags.0,
                colours.as_ptr().cast(),
                colours.len() as u32,
                sys::CALL,
                ctx(tag),
            )
        })
    }
}

pub mod log {
    //! Logging.
    //!
    //! Log lines are written to the Airfrog log including the name of the
    //! extension. Strings longer than 128 characters are truncated. This limit
    //! may change in later firmware releases.
    //!
    //! The [`log!`](crate::log!), [`error!`](crate::error!),
    //! [`warn!`](crate::warn!), [`info!`](crate::info!) and
    //! [`debug!`](crate::debug!) macros take `format!` arguments.

    use super::*;

    /// Log level.
    #[repr(i32)]
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    pub enum Level {
        Error = 1,
        Warn = 2,
        Info = 3,
        Debug = 4,
    }

    /// Writes a string to the Airfrog log.
    ///
    /// Fails with [`Error::NO_MEMORY`] if the line wasn't written, because too
    /// many lines wait to be written or Airfrog is short of memory.
    pub fn log(level: Level, line: &CStr) -> Result<()> {
        check(unsafe { sys::afx_log(level as i32, line.as_ptr()) })
    }

    const LINE: usize = 128;

    #[doc(hidden)]
    pub fn __format(level: Level, args: fmt::Arguments) {
        let mut line = Line {
            buf: [0; LINE + 1],
            len: 0,
        };
        let _ = fmt::write(&mut line, args);
        unsafe { sys::afx_log(level as i32, line.buf.as_ptr() as *const _) };
    }

    struct Line {
        buf: [u8; LINE + 1],
        len: usize,
    }

    // NUL bytes are dropped.
    impl fmt::Write for Line {
        fn write_str(&mut self, s: &str) -> fmt::Result {
            for &b in s.as_bytes() {
                if self.len < LINE && b != 0 {
                    self.buf[self.len] = b;
                    self.len += 1;
                }
            }
            Ok(())
        }
    }
}

/// Writes a formatted line to the Airfrog log at a [`log::Level`].
#[macro_export]
macro_rules! log {
    ($level:expr, $($arg:tt)*) => { $crate::log::__format($level, format_args!($($arg)*)) };
}

/// Writes a formatted line to the Airfrog log at [`log::Level::Error`].
#[macro_export]
macro_rules! error {
    ($($arg:tt)*) => { $crate::log::__format($crate::log::Level::Error, format_args!($($arg)*)) };
}

/// Writes a formatted line to the Airfrog log at [`log::Level::Warn`].
#[macro_export]
macro_rules! warn {
    ($($arg:tt)*) => { $crate::log::__format($crate::log::Level::Warn, format_args!($($arg)*)) };
}

/// Writes a formatted line to the Airfrog log at [`log::Level::Info`].
#[macro_export]
macro_rules! info {
    ($($arg:tt)*) => { $crate::log::__format($crate::log::Level::Info, format_args!($($arg)*)) };
}

/// Writes a formatted line to the Airfrog log at [`log::Level::Debug`].
#[macro_export]
macro_rules! debug {
    ($($arg:tt)*) => { $crate::log::__format($crate::log::Level::Debug, format_args!($($arg)*)) };
}

#[doc(hidden)]
pub unsafe fn __bytes(data: *const u8, len: u32) -> &'static [u8] {
    if len == 0 {
        &[]
    } else {
        unsafe { core::slice::from_raw_parts(data, len as usize) }
    }
}

#[doc(hidden)]
pub unsafe fn __result(status: i32, data: *const u8, len: u32) -> Result<&'static [u8]> {
    check(status).map(|()| unsafe { __bytes(data, len) })
}

#[cfg(target_arch = "wasm32")]
#[panic_handler]
fn panic(_: &core::panic::PanicInfo) -> ! {
    core::arch::wasm32::unreachable()
}

mod sys {
    use core::ffi::{c_char, c_void};

    pub type Fn = extern "C" fn();
    type Ctx = *mut c_void;

    extern "C" fn unused() {}

    /// Callback argument to every import. Airfrog passes it back to an
    /// `afx_call_*` export, which calls the `Module` method instead.
    pub const CALL: Fn = unused;

    // A host build, for example of airfrog-fake, has to link without
    // Airfrog's imports. An MSVC link fails on an unresolved import even in a
    // function nothing calls.
    macro_rules! imports {
        ($(pub fn $name:ident($($arg:ident: $ty:ty),* $(,)?) -> $ret:ty;)*) => {
            #[cfg(target_arch = "wasm32")]
            #[link(wasm_import_module = "afx")]
            unsafe extern "C" {
                $(pub fn $name($($arg: $ty),*) -> $ret;)*
            }

            $(
                #[cfg(not(target_arch = "wasm32"))]
                #[allow(unused_variables)]
                pub unsafe fn $name($($arg: $ty),*) -> $ret {
                    unreachable!()
                }
            )*
        };
    }

    imports! {
        pub fn afx_stop() -> i32;
        pub fn afx_timer_start(ms: u32, repeat: bool, f: Fn, ctx: Ctx, timer: *mut i32) -> i32;
        pub fn afx_timer_stop(timer: i32) -> i32;
        pub fn afx_uptime_ms() -> u64;
        pub fn afx_on_target(f: Fn, ctx: Ctx) -> i32;
        pub fn afx_on_target_remove() -> i32;
        pub fn afx_claim() -> i32;
        pub fn afx_release() -> i32;
        pub fn afx_identify(
            flags: u16,
            firmware: *const u32,
            count: u32,
            done: Fn,
            ctx: Ctx,
        ) -> i32;
        pub fn afx_target_cmd(
            service: u16,
            operation: u16,
            fields: *const u8,
            len: u32,
            done: Fn,
            ctx: Ctx,
        ) -> i32;
        pub fn afx_target_offers(service: u16, operation: u16) -> i32;
        pub fn afx_on_command(f: Fn, ctx: Ctx) -> i32;
        pub fn afx_on_command_remove() -> i32;
        pub fn afx_on_disconnect(f: Fn, ctx: Ctx) -> i32;
        pub fn afx_on_disconnect_remove() -> i32;
        pub fn afx_reply(data: *const u8, len: u32) -> i32;
        pub fn afx_notify(client: i32, data: *const u8, len: u32) -> i32;
        pub fn afx_tcp_connect(
            host: *const c_char,
            port: u16,
            f: Fn,
            ctx: Ctx,
            socket: *mut i32,
        ) -> i32;
        pub fn afx_tls_connect(
            host: *const c_char,
            port: u16,
            ca_pem: *const c_char,
            f: Fn,
            ctx: Ctx,
            socket: *mut i32,
        ) -> i32;
        pub fn afx_udp_open(
            host: *const c_char,
            port: u16,
            f: Fn,
            ctx: Ctx,
            socket: *mut i32,
        ) -> i32;
        pub fn afx_socket_send(socket: i32, data: *const u8, len: u32, sent: *mut u32) -> i32;
        pub fn afx_socket_close(socket: i32) -> i32;
        pub fn afx_value_load(key: *const c_char, value: *mut u8, size: u32, len: *mut u32) -> i32;
        pub fn afx_value_save(
            key: *const c_char,
            value: *const u8,
            len: u32,
            done: Fn,
            ctx: Ctx,
        ) -> i32;
        pub fn afx_value_delete(key: *const c_char, done: Fn, ctx: Ctx) -> i32;
        pub fn afx_airfrog_get(
            command: u16,
            fields: *const u8,
            fields_len: u32,
            response: *mut u8,
            size: u32,
            len: *mut u32,
        ) -> i32;
        pub fn afx_random_fill(buf: *mut u8, len: u32) -> i32;
        pub fn afx_status_led_set(mode: u32) -> i32;
        pub fn afx_rgb_set(flags: u16, colours: *const u8, count: u32, done: Fn, ctx: Ctx) -> i32;
        pub fn afx_log(level: i32, line: *const c_char) -> i32;
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use core::mem::{offset_of, size_of};

    #[test]
    fn error_codes() {
        for code in awp::ErrorCode::ALL {
            let name = code.name().unwrap();
            let err = Error(-(code.0 as i32));
            assert!(err.name() == name || err.name() == "unknown", "{name}");
        }
        assert_eq!(Error::BUSY, Error(-(awp::ErrorCode::BUSY.0 as i32)));
        assert_eq!(Error::RESTARTING.name(), "RESTARTING");
        assert_eq!(Error::STOPPED.name(), "STOPPED");
        let not_running = Error(-(awp::ErrorCode::NOT_RUNNING.0 as i32));
        assert_eq!(not_running.name(), "unknown");
    }

    // Target's size, its public fields' offsets and its accessors.
    #[test]
    fn target_layout() {
        use target::Target;
        assert_eq!(size_of::<Target>(), 24);
        assert_eq!(offset_of!(Target, size), 0);
        assert_eq!(offset_of!(Target, targetid), 12);
        let words: [u32; 6] = [24, 1, 0x29, 0x1234, 2, 1];
        let t: Target = unsafe { core::mem::transmute(words) };
        assert_eq!(t.state(), awp::TargetState::IDENTIFIED);
        assert!(
            t.swd()
                .contains(awp::TargetSwd::CHECKED | awp::TargetSwd::MEMORY)
        );
        assert!(!t.swd().contains(awp::TargetSwd::RESPONDED));
        assert_eq!(t.targetid, 0x1234);
        assert_eq!(t.firmware(), awp::Firmware::ONE_ROM_LAB);
        assert!(t.fw_flags().contains(awp::TargetFwFlag::RUNNING));
    }

    #[test]
    fn response_data() {
        assert_eq!(u16(&[0x34, 0x12]), Some(0x1234));
        assert_eq!(u32(&[0x78, 0x56, 0x34, 0x12, 0]), Some(0x1234_5678));
        assert_eq!(u32(&[1, 2, 3]), None);
        let mut d = [0u8; awp::PICOBOOT_STATUS_LEN];
        d[0] = 7;
        d[4] = 1;
        d[8] = 3;
        let s = target::PicobootStatus::from_bytes(&d).unwrap();
        assert_eq!((s.token, s.status_code, s.cmd_id), (7, 1, 3));
        assert!(target::PicobootStatus::from_bytes(&d[1..]).is_none());
    }
}
