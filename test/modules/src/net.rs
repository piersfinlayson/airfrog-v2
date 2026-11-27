// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! The `k` commands, which call the network functions. Every socket event is
//! notified to every client as `k`, the socket's handle, the event, the
//! status, the length and 64 bytes of data at most. Each is 4 bytes, little
//! endian. The module also counts each socket's data.
//!
//! - `kc` KIND(1) PORT(2) HOST NUL [CA_PEM NUL]: opens a socket, KIND `t`
//!   TCP, `s` TLS or `u` UDP, replies the result and the handle. An empty
//!   CA_PEM selects the CA certificate bundle.
//! - `kw` HANDLE(4) DATA: sends DATA, replies the result and the bytes sent
//! - `kx` HANDLE(4): closes the socket, replies the result
//! - `ki` HANDLE(4): replies the socket's bytes received, their FNV-1a hash,
//!   the largest DATA event's length, the number of DATA events and the
//!   AFX_SOCKET_OPEN status, or 1 before AFX_SOCKET_OPEN
//!
//! A notification that fails is logged as `k note lost`.
//! - `kz` MS(4): from now, each DATA event waits MS before it returns

use core::ffi::CStr;

use airfrog_ext_api::{self as afx, net};

#[derive(Clone, Copy)]
struct Count {
    total: u32,
    hash: u32,
    max: u32,
    pieces: u32,
    open: i32,
}

const COUNTS: usize = 32;
const FNV_BASIS: u32 = 0x811c_9dc5;
const FNV_PRIME: u32 = 0x0100_0193;
const NOTE_DATA: usize = 64;

// Count's open before AFX_SOCKET_OPEN.
const NOT_OPEN: i32 = 1;

static mut COUNTS_BY_HANDLE: [Count; COUNTS] = [Count {
    total: 0,
    hash: FNV_BASIS,
    max: 0,
    pieces: 0,
    open: NOT_OPEN,
}; COUNTS];
static mut SLOW_MS: u32 = 0;

fn handle(s: net::Socket) -> i32 {
    unsafe { core::mem::transmute::<net::Socket, i32>(s) }
}

fn count(h: i32) -> &'static mut Count {
    let counts = unsafe { &mut *core::ptr::addr_of_mut!(COUNTS_BY_HANDLE) };
    &mut counts[h as usize % COUNTS]
}

// The C string at the start of data, and what follows its NUL.
fn c_str(data: &[u8]) -> (&CStr, &[u8]) {
    match CStr::from_bytes_until_nul(data) {
        Ok(s) => (s, &data[s.to_bytes().len() + 1..]),
        Err(_) => (c"", &[]),
    }
}

fn opened(r: afx::Result<net::Socket>) {
    let mut out = [0u8; 8];
    match r {
        Ok(s) => out[4..].copy_from_slice(&handle(s).to_le_bytes()),
        Err(e) => out[..4].copy_from_slice(&crate::code(Err(e))),
    }
    crate::reply(&out);
}

pub fn command(data: &[u8]) {
    let (op, arg) = match data.split_first() {
        Some((op, arg)) => (*op, arg),
        None => return crate::reply(b"?"),
    };
    let socket = net::Socket::__new(crate::le32(arg) as i32);
    match op {
        b'c' => {
            let kind = *arg.first().unwrap_or(&0);
            let port = afx::u16(arg.get(1..).unwrap_or(&[])).unwrap_or(0);
            let (host, rest) = c_str(arg.get(3..).unwrap_or(&[]));
            let (pem, _) = c_str(rest);
            let r = match kind {
                b't' => net::tcp_connect(host, port, 0),
                b's' => net::tls_connect(host, port, pem, 0),
                _ => net::udp_open(host, port, 0),
            };
            if let Ok(s) = r {
                count(handle(s)).open = NOT_OPEN;
            }
            opened(r);
        }
        b'w' => {
            let mut out = [0u8; 8];
            match socket.send(arg.get(4..).unwrap_or(&[])) {
                Ok(n) => out[4..].copy_from_slice(&(n as u32).to_le_bytes()),
                Err(e) => out[..4].copy_from_slice(&crate::code(Err(e))),
            }
            crate::reply(&out);
        }
        b'x' => crate::reply(&crate::code(socket.close())),
        b'i' => {
            let c = count(handle(socket));
            let mut out = [0u8; 20];
            for (i, v) in [c.total, c.hash, c.max, c.pieces, c.open as u32]
                .iter()
                .enumerate()
            {
                out[4 * i..4 * i + 4].copy_from_slice(&v.to_le_bytes());
            }
            crate::reply(&out);
        }
        b'z' => {
            unsafe { SLOW_MS = crate::le32(arg) };
            crate::reply(&[0; 4]);
        }
        _ => crate::reply(b"?"),
    }
}

pub fn event(socket: net::Socket, event: net::Event) {
    let h = handle(socket);
    let (kind, status, data): (u32, [u8; 4], &[u8]) = match event {
        net::Event::Open(r) => {
            *count(h) = Count {
                total: 0,
                hash: FNV_BASIS,
                max: 0,
                pieces: 0,
                open: i32::from_le_bytes(crate::code(r)),
            };
            (1, crate::code(r), &[])
        }
        net::Event::Data(d) => {
            let c = count(h);
            c.total += d.len() as u32;
            c.max = c.max.max(d.len() as u32);
            c.pieces += 1;
            for b in d {
                c.hash = (c.hash ^ *b as u32).wrapping_mul(FNV_PRIME);
            }
            let slow = unsafe { SLOW_MS } as u64;
            let end = afx::uptime_ms() + slow;
            while afx::uptime_ms() < end {}
            (2, [0; 4], d)
        }
        net::Event::Writable => (3, [0; 4], &[]),
        net::Event::Closed => (4, crate::code(Err(afx::Error::CLOSED)), &[]),
    };
    let mut out = [0u8; 17 + NOTE_DATA];
    out[0] = b'k';
    out[1..5].copy_from_slice(&h.to_le_bytes());
    out[5..9].copy_from_slice(&kind.to_le_bytes());
    out[9..13].copy_from_slice(&status);
    out[13..17].copy_from_slice(&(data.len() as u32).to_le_bytes());
    let n = data.len().min(NOTE_DATA);
    out[17..17 + n].copy_from_slice(&data[..n]);
    if afx::client::Client::ALL.notify(&out[..17 + n]).is_err() {
        let _ = afx::log::log(afx::log::Level::Info, c"k note lost");
    }
}
