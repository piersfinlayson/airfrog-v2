// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! The ESP32 ROM loader's serial protocol, which installs firmware on an
//! Airfrog in download mode through a USB serial adapter connected to J2.

use std::io::{self, Read, Write};
use std::thread::sleep;
use std::time::{Duration, Instant};

use flate2::Compression;
use flate2::write::ZlibEncoder;
use md5::{Digest, Md5};

use crate::schema::text;

const ROM_BAUD: u32 = 115_200;
/// The baud rate Airfrog is written at.
pub const BAUD: u32 = 921_600;
const BLOCK: usize = 1024;
const SECTOR: u32 = 0x1000;

const SLIP_END: u8 = 0xC0;
const SLIP_ESC: u8 = 0xDB;

const CMD_FLASH_BEGIN: u8 = 0x02;
const CMD_SYNC: u8 = 0x08;
const CMD_WRITE_REG: u8 = 0x09;
const CMD_READ_REG: u8 = 0x0A;
const CMD_SPI_SET_PARAMS: u8 = 0x0B;
const CMD_SPI_ATTACH: u8 = 0x0D;
const CMD_CHANGE_BAUDRATE: u8 = 0x0F;
const CMD_FLASH_DEFL_BEGIN: u8 = 0x10;
const CMD_FLASH_DEFL_DATA: u8 = 0x11;
const CMD_SPI_FLASH_MD5: u8 = 0x13;
const CMD_GET_SECURITY_INFO: u8 = 0x14;

const CHECKSUM_SEED: u32 = 0xEF;
// The ROM loader's error for a FLASH_DEFL_DATA with the seq of a block it has
// already written.
const ERR_INVALID: u8 = 0x05;

// esptool's timeouts.
const TIMEOUT: Duration = Duration::from_secs(3);
const SYNC_TIMEOUT: Duration = Duration::from_millis(100);
const ERASE_US_PER_MB: u64 = 40_000_000;
const MD5_US_PER_MB: u64 = 8_000_000;
// A deflate block can expand to far more than BLOCK bytes of flash.
const BLOCK_TIMEOUT: Duration = Duration::from_secs(10);
// Attempts at each request, as a response can be lost on the way back.
const ATTEMPTS: usize = 3;
// How long a write to the port may take.
const WRITE_TIMEOUT: Duration = Duration::from_secs(3);
// A longer frame isn't a response.
const RESPONSE_MAX: usize = 64;

// The chips that have the registers below, from GET_SECURITY_INFO's chip ID.
const ESP32C3: u32 = 5;
const ESP32S3: u32 = 9;

/// Every other chip's ID and name.
const OTHER_CHIPS: &[(u32, &str)] = &[
    (12, "ESP32-C2"),
    (13, "ESP32-C6"),
    (16, "ESP32-H2"),
    (18, "ESP32-P4"),
    (20, "ESP32-C61"),
    (23, "ESP32-C5"),
];
// The register that identifies a chip whose GET_SECURITY_INFO doesn't contain
// its ID.
const CHIP_MAGIC: u32 = 0x4000_1000;
const MAGIC_CHIPS: &[(u32, &str)] = &[
    (0x00F0_1D83, "ESP32"),
    (0x0000_07C6, "ESP32-S2"),
    (0xFFF0_C101, "ESP8266"),
];

// The SPI flash controller's registers, the same on both chips.
const SPI_CMD: u32 = 0x6000_2000;
const SPI_USR: u32 = SPI_CMD + 0x18;
const SPI_USR1: u32 = SPI_CMD + 0x1C;
const SPI_USR2: u32 = SPI_CMD + 0x20;
const SPI_MISO_DLEN: u32 = SPI_CMD + 0x28;
const SPI_W0: u32 = SPI_CMD + 0x58;
const SPI_CMD_USR: u32 = 1 << 18;
const SPI_USR_COMMAND: u32 = 1 << 31;
const SPI_USR_MISO: u32 = 1 << 28;
const FLASH_READ_ID: u32 = 0x9F;

/// A failure of the ROM loader.
#[derive(Debug, thiserror::Error)]
pub enum Error {
    #[error("{}", text::commission::NO_RESPONSE)]
    NoSync,
    #[error("{}", text::commission::NO_RESPONSE)]
    Timeout,
    #[error("{}", write_failed(*.0, *.1))]
    Failed(u8, u8),
    /// The chip isn't an ESP32-C3 or an ESP32-S3.
    #[error("{}", text::commission::unsupported_mcu(.0))]
    Chip(String),
    #[error("{}", text::commission::FLASH_UNKNOWN)]
    FlashSize,
    /// The file at this offset differs from the flash.
    #[error("{}", verify_failed(*.0))]
    Verify(u32),
    /// The files can't be written to the flash.
    #[error("{}", text::commission::INVALID_FILES)]
    Files,
    #[error("{0}")]
    Port(#[from] io::Error),
}

/// A ROM loader status or error byte as the texts display it.
pub(crate) fn hex(byte: u8) -> String {
    format!("{byte:02X}")
}

/// Displays a failure after the connection, as a failed write is the usual one.
fn write_failed(status: u8, error: u8) -> String {
    text::commission::write_failed(&hex(status), &hex(error))
}

fn verify_failed(offset: u32) -> String {
    text::commission::verify_failed(&format!("{offset:#010x}"))
}

/// The serial link to Airfrog.
pub trait Port {
    fn write_all(&mut self, data: &[u8]) -> io::Result<()>;
    /// Reads the bytes received, waiting up to timeout for the first.
    /// Returns 0 when none arrived.
    fn read(&mut self, buf: &mut [u8], timeout: Duration) -> io::Result<usize>;
    fn set_baud(&mut self, baud: u32) -> io::Result<()>;
    /// Sets J2's DTR and RTS, true for high.
    fn set_lines(&mut self, dtr: bool, rts: bool) -> io::Result<()>;
}

#[cfg(unix)]
type Native = serialport::TTYPort;
#[cfg(windows)]
type Native = serialport::COMPort;

/// A USB serial adapter wired to J2. A set DTR or RTS drives its line low.
pub struct Serial(Native);

impl Serial {
    pub fn open(path: &str) -> Result<Self, Error> {
        let port = serialport::new(path, ROM_BAUD)
            .open_native()
            .map_err(io::Error::from)?;
        let mut serial = Serial(port);
        // A write to a port that isn't read would otherwise block.
        #[cfg(unix)]
        serial.set_nonblocking()?;
        serial.set_lines(true, true)?;
        Ok(serial)
    }

    #[cfg(unix)]
    fn set_nonblocking(&self) -> io::Result<()> {
        use std::os::fd::AsRawFd;
        let fd = self.0.as_raw_fd();
        // SAFETY: F_GETFL and F_SETFL read and write the flags of an open file.
        let set = unsafe {
            let flags = libc::fcntl(fd, libc::F_GETFL);
            flags >= 0 && libc::fcntl(fd, libc::F_SETFL, flags | libc::O_NONBLOCK) >= 0
        };
        if set {
            Ok(())
        } else {
            Err(io::Error::last_os_error())
        }
    }
}

// Whether a read or write can be tried again before its deadline.
fn again(e: &io::Error) -> bool {
    matches!(
        e.kind(),
        io::ErrorKind::TimedOut | io::ErrorKind::Interrupted | io::ErrorKind::WouldBlock
    )
}

impl Port for Serial {
    fn write_all(&mut self, data: &[u8]) -> io::Result<()> {
        let deadline = Instant::now() + WRITE_TIMEOUT;
        let mut left = data;
        while !left.is_empty() {
            let time = deadline.saturating_duration_since(Instant::now());
            if time.is_zero() {
                // Closing the port would otherwise wait for what isn't sent.
                let _ = serialport::SerialPort::clear(&self.0, serialport::ClearBuffer::Output);
                return Err(io::ErrorKind::TimedOut.into());
            }
            serialport::SerialPort::set_timeout(&mut self.0, time)?;
            match self.0.write(left) {
                Ok(n) => left = &left[n..],
                Err(e) if again(&e) => {}
                Err(e) => return Err(e),
            }
        }
        Ok(())
    }

    fn read(&mut self, buf: &mut [u8], timeout: Duration) -> io::Result<usize> {
        // Windows doesn't define a timeout of 0 with serialport's others.
        let timeout = timeout.max(Duration::from_millis(1));
        serialport::SerialPort::set_timeout(&mut self.0, timeout)?;
        match self.0.read(buf) {
            Err(e) if again(&e) => Ok(0),
            // The port is gone. A read that times out fails with TimedOut.
            Ok(0) => Err(io::ErrorKind::BrokenPipe.into()),
            r => r,
        }
    }

    fn set_baud(&mut self, baud: u32) -> io::Result<()> {
        Ok(serialport::SerialPort::set_baud_rate(&mut self.0, baud)?)
    }

    // Both lines change in one request, as in esptool's UnixTightReset.
    #[cfg(unix)]
    fn set_lines(&mut self, dtr: bool, rts: bool) -> io::Result<()> {
        use std::os::fd::AsRawFd;
        let fd = self.0.as_raw_fd();
        let mut bits: libc::c_int = 0;
        // SAFETY: TIOCMGET and TIOCMSET read and write one c_int.
        if unsafe { libc::ioctl(fd, libc::TIOCMGET, &mut bits) } < 0 {
            return Err(io::Error::last_os_error());
        }
        for (high, bit) in [(dtr, libc::TIOCM_DTR), (rts, libc::TIOCM_RTS)] {
            if high {
                bits &= !bit;
            } else {
                bits |= bit;
            }
        }
        if unsafe { libc::ioctl(fd, libc::TIOCMSET, &bits) } < 0 {
            return Err(io::Error::last_os_error());
        }
        Ok(())
    }

    // Windows' usbser.sys sends RTS to the adapter only with a change of
    // DTR, so DTR is set again after RTS, as esptool does.
    #[cfg(windows)]
    fn set_lines(&mut self, dtr: bool, rts: bool) -> io::Result<()> {
        use serialport::SerialPort;
        self.0.write_data_terminal_ready(!dtr)?;
        self.0.write_request_to_send(!rts)?;
        Ok(self.0.write_data_terminal_ready(!dtr)?)
    }
}

/// Counts and times of an install.
#[derive(Clone, Debug, Default)]
pub struct Stats {
    /// Attempts at requests other than SYNC that timed out.
    pub timeouts: u32,
    /// The request and error of each failure the ROM loader returned.
    pub errors: Vec<(u8, u8)>,
    /// The longest a block took, its repeats included.
    pub slowest_block: Duration,
    /// Time taken to connect, to erase (erases and write starts), to write
    /// the blocks and to check the MD5s.
    pub connect: Duration,
    pub erase: Duration,
    pub blocks: Duration,
    pub md5: Duration,
}

/// A file and the flash offset it is written at.
#[derive(Debug, Clone)]
pub struct Image {
    pub offset: u32,
    pub name: String,
    pub data: Vec<u8>,
}

/// The connected board.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Board {
    /// GET_HW_INFO's chip.
    pub chip: u16,
    /// Major, minor.
    pub revision: (u8, u8),
    /// In bytes.
    pub flash_size: u32,
    /// Whether the MCU contains PSRAM.
    pub psram: bool,
    pub mac: [u8; 6],
}

/// A step of [`Rom::write()`].
#[derive(Debug, Clone, Copy)]
pub enum Step<'a> {
    /// Erasing from the first address to the second.
    Erase(u32, u32),
    Write(&'a Image),
}

/// Checks that each of `images` starts on a sector and fits in
/// `flash_size`, and that they don't overlap.
pub fn check_images(images: &[Image], flash_size: u32) -> Result<(), Error> {
    let mut spans = Vec::new();
    for image in images {
        let end = u32::try_from(image.data.len())
            .ok()
            .and_then(|len| image.offset.checked_add(len))
            .filter(|&end| end <= flash_size);
        match end {
            Some(end) if end > image.offset && image.offset % SECTOR == 0 => {
                spans.push((image.offset, end));
            }
            _ => return Err(Error::Files),
        }
    }
    spans.sort();
    let overlap = spans
        .windows(2)
        .any(|w| w[0].1.div_ceil(SECTOR) * SECTOR > w[1].0);
    if spans.is_empty() || overlap {
        return Err(Error::Files);
    }
    Ok(())
}

// The size in bytes of a flash chip whose JEDEC ID ends in size.
fn flash_size(size: u8) -> Option<u32> {
    match size {
        0x12..=0x1C => Some(1 << size),
        0x20..=0x22 => Some(1 << (size - 0x20 + 0x1A)),
        0x32..=0x3A => Some(1 << (size - 0x20)),
        _ => None,
    }
}

fn per_mb(us_per_mb: u64, size: u32) -> Duration {
    Duration::from_micros(us_per_mb * u64::from(size) / 1_000_000).max(TIMEOUT)
}

fn slip(out: &mut Vec<u8>, data: &[u8]) {
    for &b in data {
        match b {
            SLIP_END => out.extend_from_slice(&[SLIP_ESC, 0xDC]),
            SLIP_ESC => out.extend_from_slice(&[SLIP_ESC, 0xDD]),
            _ => out.push(b),
        }
    }
}

fn get32(p: &[u8]) -> u32 {
    u32::from_le_bytes([p[0], p[1], p[2], p[3]])
}

// Whether a request can be tried again after r.
fn retry<T>(r: &Result<T, Error>) -> bool {
    matches!(r, Err(Error::Timeout | Error::Failed(..)))
}

/// Airfrog's ROM loader on a serial port.
pub struct Rom<'a, P: ?Sized> {
    port: &'a mut P,
    // Bytes received and not yet parsed, from at.
    input: Vec<u8>,
    at: usize,
    resp: Vec<u8>,
    seq: u32,
    stats: Stats,
}

impl<'a, P: Port + ?Sized> Rom<'a, P> {
    /// Resets Airfrog into download mode, identifies the board and changes to
    /// `baud`.
    ///
    /// Each attempt resets Airfrog, so it starts at ROM_BAUD whatever the last
    /// attempt changed.
    pub fn connect(port: &'a mut P, baud: u32) -> Result<(Self, Board), Error> {
        let mut rom = Rom {
            port,
            input: Vec::new(),
            at: 0,
            resp: Vec::with_capacity(RESPONSE_MAX),
            seq: 0,
            stats: Stats::default(),
        };
        let start = Instant::now();
        let mut r = Err(Error::Timeout);
        for _ in 0..ATTEMPTS {
            r = rom.try_connect(baud);
            if !retry(&r) {
                break;
            }
        }
        rom.stats.connect = start.elapsed();
        // Airfrog's firmware runs again after a failure.
        if !matches!(r, Ok(_) | Err(Error::Port(_))) {
            let _ = rom.run();
        }
        r.map(|board| (rom, board))
    }

    /// Erases the flash and writes `images`, and with `verify` checks each by
    /// its MD5. `progress` is called before each step.
    pub fn write(
        &mut self,
        images: &[Image],
        flash_size: u32,
        verify: bool,
        progress: &mut dyn FnMut(Step<'_>),
    ) -> Result<(), Error> {
        check_images(images, flash_size)?;
        // Writing a file erases its sectors, so only the rest is erased here.
        let mut sorted: Vec<(u32, u32)> = images
            .iter()
            .map(|i| (i.offset, i.data.len() as u32))
            .collect();
        sorted.sort();
        sorted.push((flash_size, 0));
        let mut erased = 0;
        for (offset, len) in sorted {
            if offset > erased {
                progress(Step::Erase(erased, offset));
                let start = Instant::now();
                self.erase(erased, offset - erased)?;
                self.stats.erase += start.elapsed();
            }
            erased = (offset + len).div_ceil(SECTOR) * SECTOR;
        }

        for image in images {
            progress(Step::Write(image));
            let mut encoder = ZlibEncoder::new(Vec::new(), Compression::best());
            encoder.write_all(&image.data)?;
            let deflated = encoder.finish()?;
            let size = image.data.len() as u32;
            let start = Instant::now();
            self.write_begin(image.offset, size, deflated.len() as u32)?;
            self.stats.erase += start.elapsed();
            for block in deflated.chunks(BLOCK) {
                let start = Instant::now();
                self.write_block(block)?;
                let took = start.elapsed();
                self.stats.blocks += took;
                self.stats.slowest_block = self.stats.slowest_block.max(took);
            }
            if verify {
                let start = Instant::now();
                let md5 = self.md5(image.offset, size)?;
                self.stats.md5 += start.elapsed();
                if md5 != Md5::digest(&image.data).as_slice() {
                    return Err(Error::Verify(image.offset));
                }
            }
        }
        Ok(())
    }

    /// Resets Airfrog into its firmware.
    pub fn run(&mut self) -> Result<(), Error> {
        self.port.set_baud(ROM_BAUD)?;
        Ok(self.reset(None)?)
    }

    pub fn stats(&self) -> &Stats {
        &self.stats
    }

    // Returns the next byte received before deadline.
    fn next_byte(&mut self, deadline: Instant) -> io::Result<Option<u8>> {
        while self.at == self.input.len() {
            let now = Instant::now();
            if now >= deadline {
                return Ok(None);
            }
            self.input.resize(4096, 0);
            let n = self.port.read(&mut self.input, deadline - now)?;
            self.input.truncate(n);
            self.at = 0;
        }
        self.at += 1;
        Ok(Some(self.input[self.at - 1]))
    }

    // Reads one SLIP frame into resp before deadline. Returns false if none
    // arrived.
    fn read_frame(&mut self, deadline: Instant) -> io::Result<bool> {
        let mut inside = false;
        let mut esc = false;
        self.resp.clear();
        while let Some(c) = self.next_byte(deadline)? {
            let room = self.resp.len() < RESPONSE_MAX;
            if c == SLIP_END {
                if inside && !self.resp.is_empty() {
                    return Ok(true);
                }
                inside = true;
                esc = false;
                self.resp.clear();
            } else if !inside {
                continue;
            } else if esc {
                esc = false;
                if room {
                    self.resp.push(match c {
                        0xDC => SLIP_END,
                        0xDD => SLIP_ESC,
                        _ => c,
                    });
                }
            } else if c == SLIP_ESC {
                esc = true;
            } else if room {
                self.resp.push(c);
            } else {
                inside = false;
            }
        }
        Ok(false)
    }

    // Discards what has been received and anything more that arrives in wait.
    fn discard(&mut self, wait: Duration) -> io::Result<()> {
        self.input.clear();
        self.at = 0;
        let end = Instant::now() + wait;
        let mut buf = [0u8; 1024];
        loop {
            let left = end.saturating_duration_since(Instant::now());
            if self.port.read(&mut buf, left)? == 0 && left.is_zero() {
                return Ok(());
            }
        }
    }

    // Sends a request whose data is a then b, and waits for its response.
    // want is the length of the response's data before its status bytes.
    fn command(
        &mut self,
        op: u8,
        a: &[u8],
        b: &[u8],
        chk: u32,
        timeout: Duration,
        want: usize,
    ) -> Result<(), Error> {
        let len = a.len() + b.len();
        let mut hdr = [0, op, len as u8, (len >> 8) as u8, 0, 0, 0, 0];
        hdr[4..].copy_from_slice(&chk.to_le_bytes());
        let mut out = vec![SLIP_END];
        slip(&mut out, &hdr);
        slip(&mut out, a);
        slip(&mut out, b);
        out.push(SLIP_END);
        // A response that arrived after its request timed out isn't this one's.
        self.discard(Duration::ZERO)?;
        match self.port.write_all(&out) {
            Err(e) if e.kind() == io::ErrorKind::TimedOut => return Err(Error::Timeout),
            r => r?,
        }

        let deadline = Instant::now() + timeout;
        loop {
            if !self.read_frame(deadline)? {
                if op != CMD_SYNC {
                    self.stats.timeouts += 1;
                }
                return Err(Error::Timeout);
            }
            let r = &self.resp;
            if r.len() < 8 || r[0] != 1 || r[1] != op {
                continue;
            }
            let dlen = usize::from(u16::from_le_bytes([r[2], r[3]]));
            if dlen + 8 > r.len() {
                continue;
            }
            let d = &r[8..];
            let at = if dlen >= want + 2 { want } else { 0 };
            if dlen < want + 2 || d[at] != 0 {
                let (status, error) = if dlen >= 2 {
                    (d[at], d[at + 1])
                } else {
                    (0, 0)
                };
                self.stats.errors.push((op, error));
                return Err(Error::Failed(status, error));
            }
            return Ok(());
        }
    }

    fn simple(&mut self, op: u8, data: &[u8], timeout: Duration) -> Result<(), Error> {
        self.command(op, data, &[], 0, timeout, 0)
    }

    // Sends a request that the ROM loader handles the same way when repeated.
    fn repeat(&mut self, op: u8, data: &[u8], timeout: Duration, want: usize) -> Result<(), Error> {
        let mut r = Err(Error::Timeout);
        for _ in 0..ATTEMPTS {
            r = self.command(op, data, &[], 0, timeout, want);
            if !retry(&r) {
                break;
            }
        }
        r
    }

    // Holds EN low, then releases it with BOOT low when boot is set. Airfrog's
    // auto-program circuit pulls EN low for DTR high and RTS low, and BOOT low
    // for DTR low and RTS high.
    fn reset(&mut self, boot: Option<Duration>) -> io::Result<()> {
        self.port.set_lines(true, false)?;
        sleep(Duration::from_millis(100));
        if let Some(hold) = boot {
            self.port.set_lines(false, true)?;
            sleep(hold);
        }
        self.port.set_lines(true, true)
    }

    fn sync(&mut self) -> Result<bool, Error> {
        let mut sync = [0x55u8; 36];
        sync[..4].copy_from_slice(&[0x07, 0x07, 0x12, 0x20]);
        // As esptool, the longer time is for a slow EN rise.
        for ms in [50, 550, 50, 550] {
            self.reset(Some(Duration::from_millis(ms)))?;
            for _ in 0..5 {
                let r = self.simple(CMD_SYNC, &sync, SYNC_TIMEOUT);
                if r.is_ok() {
                    // The ROM answers a SYNC eight times.
                    self.discard(Duration::from_millis(100))?;
                    return Ok(true);
                }
                if !retry(&r) {
                    return r.map(|_| false);
                }
            }
        }
        Ok(false)
    }

    fn try_connect(&mut self, baud: u32) -> Result<Board, Error> {
        self.port.set_baud(ROM_BAUD)?;
        if !self.sync()? {
            return Err(Error::NoSync);
        }
        let chip = self.chip()?;

        // Default SPI pins, then is_legacy 0 and reserved bytes.
        self.simple(CMD_SPI_ATTACH, &[0; 8], TIMEOUT)?;
        let board = self.board(chip)?;

        let mut params = Vec::with_capacity(24);
        for v in [0, board.flash_size, 64 * 1024, SECTOR, 256, 0xFFFF] {
            params.extend_from_slice(&u32::to_le_bytes(v));
        }
        self.simple(CMD_SPI_SET_PARAMS, &params, TIMEOUT)?;
        if baud == ROM_BAUD {
            return Ok(board);
        }

        // The ROM answers at the old rate and then changes.
        let mut rate = baud.to_le_bytes().to_vec();
        rate.extend_from_slice(&[0; 4]);
        self.simple(CMD_CHANGE_BAUDRATE, &rate, TIMEOUT)?;
        self.port.set_baud(baud)?;
        self.discard(Duration::from_millis(50))?;
        Ok(board)
    }

    // The chip's ID, ESP32C3 or ESP32S3.
    fn chip(&mut self) -> Result<u32, Error> {
        // Flags, flash_crypt_cnt and key purposes, then the chip ID.
        match self.command(CMD_GET_SECURITY_INFO, &[], &[], 0, TIMEOUT, 20) {
            Ok(()) => {}
            Err(Error::Failed(status, error)) => {
                let magic = self.read_reg(CHIP_MAGIC)?;
                return Err(match MAGIC_CHIPS.iter().find(|c| c.0 == magic) {
                    Some((_, name)) => Error::Chip(name.to_string()),
                    None => Error::Failed(status, error),
                });
            }
            Err(e) => return Err(e),
        }
        match get32(&self.resp[8 + 12..]) {
            chip @ (ESP32C3 | ESP32S3) => Ok(chip),
            chip => Err(Error::Chip(
                OTHER_CHIPS
                    .iter()
                    .find(|c| c.0 == chip)
                    .map(|c| c.1.to_string())
                    .unwrap_or_else(|| chip.to_string()),
            )),
        }
    }

    fn read_reg(&mut self, addr: u32) -> Result<u32, Error> {
        self.repeat(CMD_READ_REG, &addr.to_le_bytes(), TIMEOUT, 0)?;
        Ok(get32(&self.resp[4..]))
    }

    fn write_reg(&mut self, addr: u32, value: u32) -> Result<(), Error> {
        // The mask is every bit and the delay 0.
        let mut params = Vec::with_capacity(16);
        for v in [addr, value, u32::MAX, 0] {
            params.extend_from_slice(&v.to_le_bytes());
        }
        self.repeat(CMD_WRITE_REG, &params, TIMEOUT, 0)
    }

    // The flash chip's JEDEC ID, manufacturer in the low byte.
    fn flash_id(&mut self) -> Result<u32, Error> {
        let (usr, usr1, usr2) = (
            self.read_reg(SPI_USR)?,
            self.read_reg(SPI_USR1)?,
            self.read_reg(SPI_USR2)?,
        );
        self.write_reg(SPI_MISO_DLEN, 23)?;
        self.write_reg(SPI_USR1, 0)?;
        self.write_reg(SPI_USR, SPI_USR_COMMAND | SPI_USR_MISO)?;
        self.write_reg(SPI_USR2, 7 << 28 | FLASH_READ_ID)?;
        self.write_reg(SPI_W0, 0)?;
        self.write_reg(SPI_CMD, SPI_CMD_USR)?;
        let mut done = false;
        for _ in 0..10 {
            done = self.read_reg(SPI_CMD)? & SPI_CMD_USR == 0;
            if done {
                break;
            }
        }
        let id = self.read_reg(SPI_W0)?;
        self.write_reg(SPI_USR, usr)?;
        self.write_reg(SPI_USR1, usr1)?;
        self.write_reg(SPI_USR2, usr2)?;
        if done { Ok(id) } else { Err(Error::FlashSize) }
    }

    fn board(&mut self, chip: u32) -> Result<Board, Error> {
        let efuse = if chip == ESP32S3 {
            0x6000_7000
        } else {
            0x6000_8800
        };
        // eFuse block 1's words and block 2's word 4.
        let mut w = [0; 6];
        for (i, word) in w.iter_mut().enumerate() {
            *word = self.read_reg(efuse + 0x44 + 4 * i as u32)?;
        }
        let block2_word4 = self.read_reg(efuse + 0x5C + 16)?;
        let mut revision = (
            (w[5] >> 24 & 3) as u8,
            ((w[5] >> 23 & 1) << 3 | (w[3] >> 18 & 7)) as u8,
        );
        // An ESP32-S3 with block version 1.1 is v0.0, and uses the revision's
        // bits for something else.
        if chip == ESP32S3 && revision.1 & 7 == 0 && block2_word4 & 3 == 1 && w[3] >> 24 & 7 == 1 {
            revision = (0, 0);
        }
        let [a, b, c, d] = w[0].to_be_bytes();
        let [.., e, f] = w[1].to_be_bytes();
        let size = (self.flash_id()? >> 16) as u8;
        Ok(Board {
            chip: chip as u16,
            revision,
            flash_size: flash_size(size).ok_or(Error::FlashSize)?,
            psram: chip == ESP32S3 && ((w[5] >> 19 & 1) << 2 | (w[4] >> 3 & 3)) != 0,
            mac: [e, f, a, b, c, d],
        })
    }

    fn begin(&mut self, op: u8, addr: u32, erase: u32, blocks: u32) -> Result<(), Error> {
        // Erase size, blocks, block size, offset, not encrypted.
        let mut params = Vec::with_capacity(20);
        for v in [erase, blocks, BLOCK as u32, addr, 0] {
            params.extend_from_slice(&v.to_le_bytes());
        }
        self.repeat(op, &params, per_mb(ERASE_US_PER_MB, erase), 0)
    }

    fn erase(&mut self, addr: u32, size: u32) -> Result<(), Error> {
        self.begin(CMD_FLASH_BEGIN, addr, size, 0)
    }

    // Starts writing size bytes at addr, sent as csize bytes of deflate data
    // in blocks of up to BLOCK. Erases the region first.
    fn write_begin(&mut self, addr: u32, size: u32, csize: u32) -> Result<(), Error> {
        self.seq = 0;
        let erase = size.div_ceil(BLOCK as u32) * BLOCK as u32;
        self.begin(
            CMD_FLASH_DEFL_BEGIN,
            addr,
            erase,
            csize.div_ceil(BLOCK as u32),
        )
    }

    fn write_block(&mut self, data: &[u8]) -> Result<(), Error> {
        let mut params = [0u8; 16];
        params[..4].copy_from_slice(&(data.len() as u32).to_le_bytes());
        params[4..8].copy_from_slice(&self.seq.to_le_bytes());
        let chk = data.iter().fold(CHECKSUM_SEED, |c, &b| c ^ u32::from(b));
        let mut r = Err(Error::Timeout);
        let mut lost = false;
        for _ in 0..ATTEMPTS {
            r = self.command(CMD_FLASH_DEFL_DATA, &params, data, chk, BLOCK_TIMEOUT, 0);
            match r {
                // A response lost on the way back leaves the block written,
                // and the ROM loader then fails the repeat.
                Err(Error::Timeout) => lost = true,
                Err(Error::Failed(_, ERR_INVALID)) if lost => r = Ok(()),
                _ => {}
            }
            if !retry(&r) {
                break;
            }
        }
        if r.is_ok() {
            self.seq += 1;
        }
        r
    }

    fn md5(&mut self, addr: u32, size: u32) -> Result<[u8; 16], Error> {
        let mut params = [0u8; 16];
        params[..4].copy_from_slice(&addr.to_le_bytes());
        params[4..8].copy_from_slice(&size.to_le_bytes());
        // The ROM returns the MD5 as 32 hex digits.
        self.repeat(CMD_SPI_FLASH_MD5, &params, per_mb(MD5_US_PER_MB, size), 32)?;
        let mut md5 = [0u8; 16];
        for (i, byte) in md5.iter_mut().enumerate() {
            let digit = |c: u8| char::from(c).to_digit(16);
            match (digit(self.resp[8 + 2 * i]), digit(self.resp[9 + 2 * i])) {
                (Some(hi), Some(lo)) => *byte = (hi << 4 | lo) as u8,
                _ => return Err(Error::Failed(0, 0)),
            }
        }
        Ok(md5)
    }
}
