// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! The WASM module test/qemu_ws.py installs. Each command's first byte
//! selects a WASM API call, and the reply contains its result. A result is
//! the API's error code as a little-endian i32, 0 for success.
//!
//! - `e` DATA: replies DATA
//! - `h`: replies the client's handle
//! - `n` DATA: notifies every client of DATA, replies the result
//! - `N` CLIENT(4) DATA: notifies CLIENT of DATA, replies the result
//! - `R` LEN(4): replies LEN bytes, or the result when they don't fit
//! - `s`: runs until Airfrog stops it
//! - `w` MS(4) FOREVER(1): notifies the client of `spinning`, then runs until
//!   it hasn't run for MS at once, and replies that time and the
//!   milliseconds from its start (4 each). With FOREVER 1 it then runs until
//!   Airfrog stops it.
//! - `t`: traps
//! - `P`: calls `afx_tcp_connect()` with a socket address outside its memory
//! - `o`: recurses until its stack overflows
//! - `x`: calls `afx_stop()` and replies `bye`
//! - `q`: removes its event handlers, so Airfrog stops it
//! - `v` KEYLEN(1) KEY VALUE: saves VALUE under KEY, replies the result.
//!   The completion notifies the client of `saved` and the result.
//! - `l` KEY: loads KEY, replies the result, the length and 64 bytes at most
//! - `d` KEY: deletes KEY, replies the result. The completion notifies the
//!   client of `deleted` and the result.
//! - `b`: replies the number of times the module has started, from the
//!   saved value `boots`, which `afx_start()` increments
//! - `g` COMMAND(2) FIELDS: AIRFROG_CMD get, replies the result, the length
//!   and 256 bytes at most
//! - `T` MS(4): starts a one-shot timer, replies the result and the handle.
//!   It notifies every client of `tick` and the milliseconds from its start
//!   (4).
//! - `S` HANDLE(4): stops a timer, replies the result
//! - `B` MS(4): starts a repeating timer at the minimum period, whose
//!   callback runs for MS, replies the result and the handle
//! - `r`: replies 16 random bytes
//! - `u`: replies the uptime as 8 bytes
//! - `L` LINE: logs LINE at level INFO, replies the result
//! - `M` COUNT(4) LINE: logs LINE COUNT times, or without end for 0, replies
//!   how many succeeded and the first error (4 each)
//! - `l0`: logs at level 0, replies the result. A key can't be `0`.
//! - `G`: registers the target state event handler, replies the result. The
//!   client is notified of `target` and the `afx_target_t` on each event.
//! - `W`: removes the target state event handler, replies the result
//! - `C`: claims the target, replies the result
//! - `F`: releases the target, replies the result
//! - `X` SERVICE(2) OPERATION(2) FIELDS: sends a target command, replies the
//!   result. The completion notifies the client of `done`, the result and
//!   4,088 bytes of response data at most.
//! - `Y` SERVICE(2) OPERATION(2) FIELDS: as `X` twice, replies both results
//! - `I` FLAGS(2) FIRMWARE(4)...: identifies the target, at most 8 firmware,
//!   replies the result. The completion is as for `X`.
//! - `O` SERVICE(2) OPERATION(2): replies 1 if Airfrog offers the operation,
//!   otherwise 0
//! - `k`: the network commands in `net.rs`
//! - `j` MODE(2): sets the status LED override, replies the result
//! - `J` FLAGS(2) COLOUR(3)...: sets the RGB LED colours, replies the result.
//!   The completion notifies the client of `rgb` and the result.
//! - `K` FLAGS(2) COLOUR(3)...: as `J` twice, replies both results
//!
//! A client that sent a command and disconnects is notified to every client
//! as `gone` and its handle.
//!
//! qemu-idle is this module with IDLE's last byte set to `1` in its image,
//! so its `afx_start()` registers nothing.
#![no_std]

mod net;

use core::ffi::CStr;

use airfrog_ext_api::client::{self, Client};
use airfrog_ext_api::{self as afx, Error, Module, awp, led, target, timer, value};

#[link(wasm_import_module = "afx")]
unsafe extern "C" {
    #[cfg(feature = "unknown-import")]
    fn afx_nothing() -> i32;
    // airfrog-ext-api accepts only valid levels.
    #[link_name = "afx_log"]
    fn log_raw(level: i32, line: *const core::ffi::c_char) -> i32;
    // airfrog-ext-api accepts only valid addresses.
    #[link_name = "afx_tcp_connect"]
    fn tcp_connect_raw(
        host: *const core::ffi::c_char,
        port: u16,
        f: extern "C" fn(),
        ctx: *mut core::ffi::c_void,
        socket: *mut i32,
    ) -> i32;
}

extern "C" fn no_callback() {}

static IDLE: [u8; 16] = *b"QEMU-IDLE-FLAG:0";

// Read from memory, so qemu-idle's code is qemu-module's.
fn idle() -> bool {
    unsafe { core::ptr::read_volatile(&IDLE[15]) == b'1' }
}

// The handles airfrog-ext-api doesn't expose.
fn client_handle(c: Client) -> i32 {
    unsafe { core::mem::transmute::<Client, i32>(c) }
}

fn timer_handle(t: timer::Timer) -> i32 {
    unsafe { core::mem::transmute::<timer::Timer, i32>(t) }
}

const BOOTS: &CStr = c"boots";
const TAG_BOOT: u32 = 1;
const TAG_SAVE: u32 = 2;
const TAG_DELETE: u32 = 3;
const TAG_TICK: u32 = 4;
const TAG_TARGET: u32 = 5;
const TAG_BUSY: u32 = 6;
const TAG_RGB: u32 = 7;

static mut BUSY_MS: u32 = 0;

static mut BUF: [u8; afx::TRANSFER_MAX + 1] = [0; afx::TRANSFER_MAX + 1];

struct Test {
    // The client that started the save or delete in progress.
    client: Client,
    // The uptime when the last `T` timer started.
    tick_start: u64,
    // The client that registered the target state event handler or started
    // the target command in progress.
    target_client: Client,
}

fn code(r: afx::Result<()>) -> [u8; 4] {
    match r {
        Ok(()) => 0i32,
        Err(Error(e)) => e,
    }
    .to_le_bytes()
}

// Not a loop the compiler can make of it.
#[inline(never)]
fn deep(n: u32) -> u32 {
    if n == 0 {
        return 0;
    }
    (n % 7) ^ deep(n - 1).rotate_left(n)
}

fn reply(data: &[u8]) {
    let _ = client::reply(data);
}

fn le32(data: &[u8]) -> u32 {
    afx::u32(data).unwrap_or(0)
}

// A key from the command, terminated in buf.
fn key<'a>(data: &[u8], buf: &'a mut [u8; 32]) -> &'a CStr {
    let n = data.len().min(buf.len() - 1);
    buf[..n].copy_from_slice(&data[..n]);
    buf[n] = 0;
    CStr::from_bytes_until_nul(&buf[..]).unwrap_or(c"")
}

fn boots() -> u32 {
    let mut b = [0; 4];
    value::load(BOOTS, &mut b)
        .map(|_| u32::from_le_bytes(b))
        .unwrap_or(0)
}

impl Module for Test {
    fn start() -> Self {
        #[cfg(feature = "unknown-import")]
        unsafe {
            afx_nothing();
        }
        if !idle() {
            let _ = client::on_command();
            let _ = client::on_disconnect();
            let _ = value::save(BOOTS, &(boots() + 1).to_le_bytes(), TAG_BOOT);
        }
        afx::info!("started");
        Test {
            client: Client::ALL,
            tick_start: 0,
            target_client: Client::ALL,
        }
    }

    fn command(&mut self, c: Client, data: &[u8]) {
        let (op, arg) = match data.split_first() {
            Some((op, arg)) => (*op, arg),
            None => return,
        };
        let buf = unsafe { &mut *core::ptr::addr_of_mut!(BUF) };
        let mut k = [0; 32];
        match op {
            b'e' => reply(arg),
            b'h' => reply(&client_handle(c).to_le_bytes()),
            b'n' => reply(&code(Client::ALL.notify(arg))),
            b'N' => {
                let to = Client::__new(le32(arg) as i32);
                reply(&code(to.notify(arg.get(4..).unwrap_or(&[]))));
            }
            b'R' => {
                let n = (le32(arg) as usize).min(buf.len());
                if let Err(e) = client::reply(&buf[..n]) {
                    reply(&code(Err(e)));
                }
            }
            b's' => {
                let mut n: u32 = 0;
                loop {
                    n = unsafe { core::ptr::read_volatile(&n) }.wrapping_add(1);
                }
            }
            b'w' => {
                // Before the notification, as the client can hold the module off
                // as soon as it arrives.
                let start = afx::uptime_ms();
                let _ = c.notify(b"spinning");
                let mut last = start;
                let mut gap = 0;
                while gap < le32(arg) as u64 {
                    let now = afx::uptime_ms();
                    gap = gap.max(now - last);
                    last = now;
                }
                if arg.get(4) == Some(&1) {
                    let mut n: u32 = 0;
                    loop {
                        n = unsafe { core::ptr::read_volatile(&n) }.wrapping_add(1);
                    }
                }
                let mut out = [0u8; 8];
                out[..4].copy_from_slice(&(gap as u32).to_le_bytes());
                out[4..].copy_from_slice(&((last - start) as u32).to_le_bytes());
                reply(&out);
            }
            b't' => core::arch::wasm32::unreachable(),
            b'P' => {
                let socket = 0xFFFF_FFF0usize as *mut i32;
                let r = unsafe {
                    tcp_connect_raw(
                        c"localhost".as_ptr(),
                        1,
                        no_callback,
                        core::ptr::null_mut(),
                        socket,
                    )
                };
                reply(&r.to_le_bytes());
            }
            b'o' => reply(&deep(u32::MAX).to_le_bytes()),
            b'x' => {
                let _ = afx::stop();
                reply(b"bye");
            }
            b'q' => {
                let _ = client::on_command_remove();
                let _ = client::on_disconnect_remove();
                reply(b"quiet");
            }
            b'v' => {
                let n = *arg.first().unwrap_or(&0) as usize;
                let rest = arg.get(1..).unwrap_or(&[]);
                let (kb, v) = rest.split_at(n.min(rest.len()));
                self.client = c;
                reply(&code(value::save(key(kb, &mut k), v, TAG_SAVE)));
            }
            b'l' if arg == b"0" => {
                reply(&match unsafe { log_raw(0, c"level 0".as_ptr()) } {
                    0 => [0; 4],
                    e => e.to_le_bytes(),
                });
            }
            b'l' => {
                let mut v = [0u8; 64];
                let mut out = [0u8; 72];
                match value::load(key(arg, &mut k), &mut v) {
                    Ok(len) => {
                        out[4..8].copy_from_slice(&(len as u32).to_le_bytes());
                        let n = len.min(v.len());
                        out[8..8 + n].copy_from_slice(&v[..n]);
                        reply(&out[..8 + n]);
                    }
                    Err(e) => reply(&code(Err(e))),
                }
            }
            b'd' => {
                self.client = c;
                reply(&code(value::delete(key(arg, &mut k), TAG_DELETE)));
            }
            b'b' => reply(&boots().to_le_bytes()),
            b'g' => {
                let cmd = awp::Command(afx::u16(arg).unwrap_or(0));
                let resp = &mut buf[8..8 + 256];
                match afx::airfrog_get(cmd, arg.get(2..).unwrap_or(&[]), resp) {
                    Ok(len) => {
                        buf[..4].copy_from_slice(&0i32.to_le_bytes());
                        buf[4..8].copy_from_slice(&(len as u32).to_le_bytes());
                        reply(&buf[..8 + len.min(256)]);
                    }
                    Err(e) => reply(&code(Err(e))),
                }
            }
            b'T' => match {
                // Before the timer starts, so the time measured isn't short.
                self.tick_start = afx::uptime_ms();
                timer::once(le32(arg), TAG_TICK)
            } {
                Ok(t) => {
                    let mut out = [0u8; 8];
                    out[4..].copy_from_slice(&timer_handle(t).to_le_bytes());
                    reply(&out);
                }
                Err(e) => reply(&code(Err(e))),
            },
            b'S' => reply(&code(timer::Timer::__new(le32(arg) as i32).stop())),
            b'B' => match timer::every(0, TAG_BUSY) {
                Ok(t) => {
                    unsafe { BUSY_MS = le32(arg) };
                    let mut out = [0u8; 8];
                    out[4..].copy_from_slice(&timer_handle(t).to_le_bytes());
                    reply(&out);
                }
                Err(e) => reply(&code(Err(e))),
            },
            b'r' => {
                let mut r = [0u8; 16];
                let _ = afx::random_fill(&mut r);
                reply(&r);
            }
            b'u' => reply(&afx::uptime_ms().to_le_bytes()),
            b'L' => {
                let n = arg.len().min(buf.len() - 1);
                buf[..n].copy_from_slice(&arg[..n]);
                buf[n] = 0;
                let line = CStr::from_bytes_until_nul(&buf[..]).unwrap_or(c"");
                reply(&code(afx::log::log(afx::log::Level::Info, line)));
            }
            b'M' => {
                let count = le32(arg);
                let text = arg.get(4..).unwrap_or(&[]);
                let n = text.len().min(buf.len() - 1);
                buf[..n].copy_from_slice(&text[..n]);
                buf[n] = 0;
                let line = CStr::from_bytes_until_nul(&buf[..]).unwrap_or(c"");
                let (mut ok, mut first, mut i) = (0u32, 0i32, 0u32);
                while count == 0 || i < count {
                    match afx::log::log(afx::log::Level::Info, line) {
                        Ok(()) => ok += 1,
                        Err(Error(e)) if first == 0 => first = e,
                        Err(_) => {}
                    }
                    i = i.wrapping_add(1);
                }
                let mut out = [0u8; 8];
                out[..4].copy_from_slice(&ok.to_le_bytes());
                out[4..].copy_from_slice(&first.to_le_bytes());
                reply(&out);
            }
            b'G' => {
                self.target_client = c;
                reply(&code(target::on_target()));
            }
            b'W' => reply(&code(target::on_target_remove())),
            b'C' => reply(&code(target::claim())),
            b'F' => reply(&code(target::release())),
            b'X' | b'Y' => {
                self.target_client = c;
                let service = awp::Service(afx::u16(arg).unwrap_or(0));
                let operation = awp::Operation(afx::u16(arg.get(2..).unwrap_or(&[])).unwrap_or(0));
                let fields = arg.get(4..).unwrap_or(&[]);
                let start = || code(target::cmd(service, operation, fields, TAG_TARGET));
                let mut out = [0u8; 8];
                out[..4].copy_from_slice(&start());
                if op == b'Y' {
                    out[4..].copy_from_slice(&start());
                    reply(&out);
                } else {
                    reply(&out[..4]);
                }
            }
            b'I' => {
                self.target_client = c;
                let flags = awp::IdentifyFlag(afx::u16(arg).unwrap_or(0));
                let mut fw = [awp::Firmware(0); 8];
                let mut n = 0;
                let (list, _) = arg.get(2..).unwrap_or(&[]).as_chunks::<4>();
                for f in list.iter().take(fw.len()) {
                    fw[n] = awp::Firmware(u32::from_le_bytes(*f));
                    n += 1;
                }
                reply(&code(target::identify(flags, &fw[..n], TAG_TARGET)));
            }
            b'O' => {
                let service = awp::Service(afx::u16(arg).unwrap_or(0));
                let operation = awp::Operation(afx::u16(arg.get(2..).unwrap_or(&[])).unwrap_or(0));
                reply(&[target::offers(service, operation) as u8]);
            }
            b'k' => net::command(arg),
            b'j' => {
                let mode = awp::StatusLedMode(afx::u16(arg).unwrap_or(0));
                reply(&code(led::status_set(mode)));
            }
            b'J' | b'K' => {
                self.client = c;
                let flags = awp::RgbFlag(afx::u16(arg).unwrap_or(0));
                let (colours, _) = arg.get(2..).unwrap_or(&[]).as_chunks::<3>();
                let start = || code(led::rgb_set(flags, colours, TAG_RGB));
                let mut out = [0u8; 8];
                out[..4].copy_from_slice(&start());
                if op == b'K' {
                    out[4..].copy_from_slice(&start());
                    reply(&out);
                } else {
                    reply(&out[..4]);
                }
            }
            _ => reply(b"?"),
        }
    }

    fn target(&mut self, t: &target::Target) {
        let mut out = [0u8; 30];
        out[..6].copy_from_slice(b"target");
        let fields = [
            t.size,
            t.state().0 as u32,
            t.swd().0 as u32,
            t.targetid,
            t.firmware().0,
            t.fw_flags().0 as u32,
        ];
        for (i, v) in fields.iter().enumerate() {
            out[6 + 4 * i..10 + 4 * i].copy_from_slice(&v.to_le_bytes());
        }
        let _ = self.target_client.notify(&out);
    }

    fn done(&mut self, tag: u32, result: afx::Result<&[u8]>) {
        if tag == TAG_TARGET {
            let buf = unsafe { &mut *core::ptr::addr_of_mut!(BUF) };
            buf[..4].copy_from_slice(b"done");
            buf[4..8].copy_from_slice(&code(result.map(|_| ())));
            let data = result.unwrap_or(&[]);
            let n = data.len().min(afx::TRANSFER_MAX - 8);
            buf[8..8 + n].copy_from_slice(&data[..n]);
            let _ = self.target_client.notify(&buf[..8 + n]);
            return;
        }
        let what: &[u8] = match tag {
            TAG_SAVE => b"saved",
            TAG_DELETE => b"deleted",
            TAG_RGB => b"rgb",
            _ => return,
        };
        let mut out = [0u8; 11];
        out[..what.len()].copy_from_slice(what);
        out[what.len()..what.len() + 4].copy_from_slice(&code(result.map(|_| ())));
        let _ = self.client.notify(&out[..what.len() + 4]);
    }

    fn timer(&mut self, tag: u32, _timer: timer::Timer) {
        if tag == TAG_BUSY {
            let end = afx::uptime_ms() + unsafe { BUSY_MS } as u64;
            while afx::uptime_ms() < end {}
        }
        if tag == TAG_TICK {
            let mut out = *b"tick\0\0\0\0";
            let ms = afx::uptime_ms().saturating_sub(self.tick_start) as u32;
            out[4..].copy_from_slice(&ms.to_le_bytes());
            let _ = Client::ALL.notify(&out);
        }
    }

    fn disconnect(&mut self, c: Client) {
        let mut out = *b"gone\0\0\0\0";
        out[4..].copy_from_slice(&client_handle(c).to_le_bytes());
        let _ = Client::ALL.notify(&out);
    }

    fn socket(&mut self, _tag: u32, socket: afx::net::Socket, event: afx::net::Event) {
        net::event(socket, event);
    }
}

afx::main!(Test);
