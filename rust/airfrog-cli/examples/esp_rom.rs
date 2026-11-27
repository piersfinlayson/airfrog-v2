// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! Test driver for `airfrog_cli::esp_rom`. Installs a factory files directory on
//! an Airfrog through a USB serial adapter, or QEMU's ESP32-C3 in download mode
//! through its serial port on TCP. Then displays the time each part took,
//! the ROM loader's errors, and the time taken, the slowest block and the
//! number of requests that timed out.
//!
//! Usage: esp_rom [--baud BAUD] (--port PATH | --tcp PORT [OP:N ...]) RELEASE
//!   BAUD  the baud rate Airfrog is written at, esp_rom::BAUD by default
//!   OP:N  loses the ROM loader's Nth response to request OP, in hex,
//!         counting from 1

use std::io::{self, Read, Write};
use std::net::TcpStream;
use std::path::Path;
use std::process::exit;
use std::time::{Duration, Instant};

use airfrog_cli::esp_rom::{self, Error, Image, Port, Rom, Serial, Stats, Step};

// QEMU's serial port. DTR, RTS and the baud rate don't apply.
struct Qemu {
    stream: TcpStream,
    lose: Vec<(u8, u32, u32)>,
    frame: Vec<u8>,
    inside: bool,
}

impl Qemu {
    fn lost(&mut self, op: u8) -> bool {
        let mut hit = false;
        for (lose_op, n, seen) in &mut self.lose {
            if *lose_op == op {
                *seen += 1;
                hit |= *seen == *n;
            }
        }
        hit
    }

    // Passes the ROM loader's output through, except the responses in lose.
    fn lose_responses(&mut self, buf: &mut [u8], n: usize) -> usize {
        let mut out = Vec::with_capacity(n);
        for &c in &buf[..n] {
            if !self.inside {
                out.push(c);
                self.inside = c == 0xC0;
                continue;
            }
            self.frame.push(c);
            if c != 0xC0 && self.frame.len() < 256 {
                continue;
            }
            let frame = std::mem::take(&mut self.frame);
            if !(frame.len() > 2 && frame[0] == 0x01 && self.lost(frame[1])) {
                out.extend_from_slice(&frame);
            }
            self.inside = c == 0xC0;
        }
        buf[..out.len()].copy_from_slice(&out);
        out.len()
    }
}

impl Port for Qemu {
    fn write_all(&mut self, data: &[u8]) -> io::Result<()> {
        self.stream.write_all(data)
    }

    fn read(&mut self, buf: &mut [u8], timeout: Duration) -> io::Result<usize> {
        self.stream
            .set_read_timeout(Some(timeout.max(Duration::from_millis(1))))?;
        let n = match self.stream.read(buf) {
            Ok(0) => return Err(io::ErrorKind::UnexpectedEof.into()),
            Ok(n) => n,
            Err(e)
                if matches!(
                    e.kind(),
                    io::ErrorKind::WouldBlock | io::ErrorKind::TimedOut
                ) =>
            {
                return Ok(0);
            }
            Err(e) => return Err(e),
        };
        Ok(self.lose_responses(buf, n))
    }

    fn set_baud(&mut self, _baud: u32) -> io::Result<()> {
        Ok(())
    }

    fn set_lines(&mut self, _dtr: bool, _rts: bool) -> io::Result<()> {
        Ok(())
    }
}

fn usage() -> ! {
    eprintln!("usage: esp_rom [--baud BAUD] (--port PATH | --tcp PORT [OP:N ...]) RELEASE");
    exit(2)
}

struct Release {
    flash_size: u32,
    images: Vec<Image>,
}

fn read_release(dir: &Path) -> Release {
    let read = |name: &str| {
        std::fs::read(dir.join(name)).unwrap_or_else(|e| {
            eprintln!("{}: {e}", dir.join(name).display());
            exit(1)
        })
    };
    let json: serde_json::Value =
        serde_json::from_slice(&read("commission.json")).expect("commission.json is JSON");
    let files = json["files"].as_array().expect("files");
    Release {
        flash_size: json["flash_size"].as_u64().expect("flash_size") as u32,
        images: files
            .iter()
            .map(|f| {
                let name = f["file"].as_str().expect("file").to_string();
                Image {
                    offset: f["offset"].as_u64().expect("offset") as u32,
                    data: read(&name),
                    name,
                }
            })
            .collect(),
    }
}

fn install(port: &mut impl Port, release: &Release, baud: u32) -> Result<Stats, Error> {
    let (mut rom, board) = Rom::connect(port, baud)?;
    println!("{board:?}");
    rom.write(
        &release.images,
        release.flash_size,
        true,
        &mut |step| match step {
            Step::Erase(from, to) => println!("Erasing 0x{from:06x} to 0x{to:06x}"),
            Step::Write(i) => println!("Writing {} at 0x{:06x}", i.name, i.offset),
        },
    )?;
    rom.run()?;
    Ok(rom.stats().clone())
}

fn main() {
    let mut args: Vec<String> = std::env::args().skip(1).collect();
    let mut baud = esp_rom::BAUD;
    if args.first().map(String::as_str) == Some("--baud") && args.len() > 1 {
        baud = args[1].parse().unwrap_or_else(|_| usage());
        args.drain(..2);
    }
    if args.len() < 3 {
        usage();
    }
    let release = read_release(Path::new(&args[args.len() - 1]));
    let start = Instant::now();
    let result = match args[0].as_str() {
        "--port" if args.len() == 3 => {
            Serial::open(&args[1]).and_then(|mut port| install(&mut port, &release, baud))
        }
        "--tcp" => {
            let lose = args[2..args.len() - 1]
                .iter()
                .map(|a| {
                    let (op, n) = a.split_once(':').unwrap_or_else(|| usage());
                    let op = u8::from_str_radix(op, 16).unwrap_or_else(|_| usage());
                    (op, n.parse().unwrap_or_else(|_| usage()), 0)
                })
                .collect();
            let stream =
                TcpStream::connect(("127.0.0.1", args[1].parse().unwrap_or_else(|_| usage())))
                    .unwrap_or_else(|e| {
                        eprintln!("QEMU: {e}");
                        exit(1)
                    });
            let mut qemu = Qemu {
                stream,
                lose,
                frame: Vec::new(),
                inside: false,
            };
            install(&mut qemu, &release, baud)
        }
        _ => usage(),
    };
    match result {
        Ok(stats) => {
            let errors: Vec<String> = stats
                .errors
                .iter()
                .map(|(op, error)| format!("{op:02X}h {error:02X}h"))
                .collect();
            println!(
                "Connect {:.2} s, erase {:.2} s, blocks {:.2} s, MD5 {:.2} s, errors [{}]",
                stats.connect.as_secs_f64(),
                stats.erase.as_secs_f64(),
                stats.blocks.as_secs_f64(),
                stats.md5.as_secs_f64(),
                errors.join(", ")
            );
            println!(
                "Installed and verified in {:.2} s, slowest block {:.3} s, {} timeouts",
                start.elapsed().as_secs_f64(),
                stats.slowest_block.as_secs_f64(),
                stats.timeouts
            )
        }
        Err(e) => {
            eprintln!("{e}");
            eprintln!("Failed after {:.2} s", start.elapsed().as_secs_f64());
            exit(1)
        }
    }
}
