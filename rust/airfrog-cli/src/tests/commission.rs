// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! `commission` against a fake Airfrog on a serial port: the ROM loader in
//! download mode, and its firmware.

use std::collections::BTreeMap;
use std::collections::VecDeque;
use std::io::{self, Read};
use std::sync::{Arc, Mutex};
use std::time::Duration;

use airfrog_client::{SerialLines, SerialPort};
use airfrog_fake::awp::{Command as Cmd, SettingsFlag, StaReason, StaState};
use airfrog_fake::{Device, SerialDevice};
use clap::Parser;
use md5::Digest;

use super::airfrog::image;
use super::{TestCli, TestConsole, Web, flag, no_manifests, only_verbose, pbkdf2_sha256};
use crate::args::Command;
use crate::esp_rom::{Image, Port, check_images};
use crate::schema::text;
use crate::serial::Adapter;
use crate::{Context, Error, ManifestSource};

const FLASH: usize = 4 * 1024 * 1024;
const OTA_0: usize = 0x50000;
const C3: u16 = 5;
const S3: u16 = 9;

/// The fake Airfrog's state, which the tests read back.
struct State {
    flash: Vec<u8>,
    /// Whether anything was erased or written.
    written: bool,
    /// Whether Airfrog runs its firmware.
    running: bool,
    firmware: SerialDevice,
    /// GET_WIFI_STA's state and reason once a network is set.
    join: (u16, u16),
    /// The firmware doesn't answer HELLO.
    silent: bool,
    /// The log the firmware writes when it starts.
    log: Vec<u8>,
    chip: u16,
    flash_id: u32,
    psram: bool,
    /// The byte at this address fails to program.
    bad_byte: Option<usize>,
    baud: u32,
    /// The ROM loader fails this request.
    fail_op: Option<u8>,
}

impl State {
    fn new(chip: u16) -> Self {
        Self {
            flash: vec![0x55; FLASH],
            written: false,
            running: false,
            firmware: SerialDevice::new(Device::default()),
            join: (StaState::CONNECTED.0, 0),
            silent: false,
            log: b"ESP-ROM\r\nI (10) boot\r\n".to_vec(),
            chip,
            flash_id: 0x16_4020,
            psram: false,
            bad_byte: None,
            baud: 115_200,
            fail_op: None,
        }
    }
}

/// A port to the fake Airfrog.
struct FakePort {
    state: Arc<Mutex<State>>,
    lines: (bool, bool),
    input: VecDeque<u8>,
    frame: Vec<u8>,
    text: SerialLines,
    /// The write in progress: its offset, size, blocks left and data.
    write: (usize, usize, u32, Vec<u8>),
    regs: BTreeMap<u32, u32>,
}

impl FakePort {
    fn new(state: &Arc<Mutex<State>>) -> Self {
        Self {
            state: state.clone(),
            lines: (true, true),
            input: VecDeque::new(),
            frame: Vec::new(),
            text: SerialLines::default(),
            write: (0, 0, 0, Vec::new()),
            regs: BTreeMap::new(),
        }
    }

    fn respond(&mut self, op: u8, value: u32, data: &[u8], error: u8) {
        let mut body = vec![1, op];
        body.extend_from_slice(&(data.len() as u16 + 2).to_le_bytes());
        body.extend_from_slice(&value.to_le_bytes());
        body.extend_from_slice(data);
        body.extend_from_slice(&[u8::from(error != 0), error]);
        self.input.push_back(0xC0);
        for b in body {
            match b {
                0xC0 => self.input.extend([0xDB, 0xDC]),
                0xDB => self.input.extend([0xDB, 0xDD]),
                b => self.input.push_back(b),
            }
        }
        self.input.push_back(0xC0);
    }

    fn register(&self, addr: u32) -> u32 {
        let s = self.state.lock().unwrap();
        let efuse = if s.chip == S3 {
            0x6000_7000
        } else {
            0x6000_8800
        };
        match addr.wrapping_sub(efuse + 0x44) {
            // The MAC address 24:A1:B2:C3:D4:E5.
            0 => 0xB2C3_D4E5,
            4 => 0x0000_24A1,
            // Revision 0.4.
            12 => 4 << 18,
            16 if s.psram => 2 << 3,
            _ if addr == 0x6000_2058 => s.flash_id,
            // SPI_CMD's USR bit clears itself.
            _ if addr == 0x6000_2000 => 0,
            _ => self.regs.get(&addr).copied().unwrap_or(0),
        }
    }

    fn rom(&mut self, frame: &[u8]) {
        let op = frame[1];
        let data = &frame[8..];
        let word = |i: usize| u32::from_le_bytes(data[4 * i..4 * i + 4].try_into().unwrap());
        if self.state.lock().unwrap().fail_op == Some(op) {
            self.respond(op, 0, &[], 5);
            return;
        }
        match op {
            0x08 => (0..8).for_each(|_| self.respond(op, 0, &[], 0)),
            0x14 => {
                let mut info = [0; 20];
                let chip = self.state.lock().unwrap().chip;
                info[12..16].copy_from_slice(&u32::from(chip).to_le_bytes());
                // A chip without GET_SECURITY_INFO fails it.
                let error = if chip == 0 { 5 } else { 0 };
                self.respond(op, 0, if chip == 0 { &[] } else { &info }, error);
            }
            0x0A if word(0) == 0x4000_1000 => self.respond(op, 0x00F0_1D83, &[], 0),
            0x0A => {
                let value = self.register(word(0));
                self.respond(op, value, &[], 0);
            }
            0x09 => {
                self.regs.insert(word(0), word(1));
                self.respond(op, 0, &[], 0);
            }
            0x02 | 0x10 => {
                let (erase, blocks, offset) = (word(0) as usize, word(1), word(3) as usize);
                let mut s = self.state.lock().unwrap();
                s.written = true;
                let end = (offset + erase).next_multiple_of(4096).min(FLASH);
                s.flash[offset..end].fill(0xFF);
                drop(s);
                self.write = (offset, erase, blocks, Vec::new());
                self.respond(op, 0, &[], 0);
            }
            0x11 => {
                self.write.2 -= 1;
                self.write.3.extend_from_slice(&data[16..]);
                if self.write.2 == 0 {
                    let mut out = Vec::new();
                    flate2::read::ZlibDecoder::new(&self.write.3[..])
                        .read_to_end(&mut out)
                        .unwrap();
                    let mut s = self.state.lock().unwrap();
                    s.flash[self.write.0..self.write.0 + out.len()].copy_from_slice(&out);
                    if let Some(at) = s.bad_byte {
                        s.flash[at] ^= 1;
                    }
                }
                self.respond(op, 0, &[], 0);
            }
            0x13 => {
                let (at, len) = (word(0) as usize, word(1) as usize);
                let sum = md5::Md5::digest(&self.state.lock().unwrap().flash[at..at + len]);
                self.respond(op, 0, hex::encode(sum).as_bytes(), 0);
            }
            _ => self.respond(op, 0, &[], 0),
        }
    }
}

impl Port for FakePort {
    fn write_all(&mut self, data: &[u8]) -> io::Result<()> {
        if self.state.lock().unwrap().running {
            let mut out = Vec::new();
            let Self { text, state, .. } = self;
            let mut s = state.lock().unwrap();
            assert_eq!(s.baud, 115_200);
            text.push(data, |line| {
                if !s.silent {
                    out.extend(s.firmware.answer(line));
                    if s.firmware.commands.last() == Some(&Cmd::SET_WIFI_STA.0) {
                        (s.firmware.device.sta_state, s.firmware.device.sta_reason) = s.join;
                    }
                }
            });
            drop(s);
            self.input.extend(out);
            return Ok(());
        }
        for &b in data {
            if b != 0xC0 {
                self.frame.push(b);
            } else if !self.frame.is_empty() {
                let mut plain = Vec::new();
                let mut bytes = std::mem::take(&mut self.frame).into_iter();
                while let Some(b) = bytes.next() {
                    plain.push(match b {
                        0xDB if bytes.next() == Some(0xDC) => 0xC0,
                        0xDB => 0xDB,
                        b => b,
                    });
                }
                self.rom(&plain);
            }
        }
        Ok(())
    }

    fn read(&mut self, buf: &mut [u8], timeout: Duration) -> io::Result<usize> {
        if self.input.is_empty() {
            std::thread::sleep(timeout.min(Duration::from_millis(5)));
        }
        let n = buf.len().min(self.input.len());
        for b in &mut buf[..n] {
            *b = self.input.pop_front().unwrap();
        }
        Ok(n)
    }

    fn set_baud(&mut self, baud: u32) -> io::Result<()> {
        self.state.lock().unwrap().baud = baud;
        Ok(())
    }

    fn set_lines(&mut self, dtr: bool, rts: bool) -> io::Result<()> {
        // EN is low for DTR high and RTS low, and BOOT for the reverse.
        if self.lines == (true, false) && (dtr, rts) != (true, false) {
            let mut s = self.state.lock().unwrap();
            s.running = dtr;
            self.input.clear();
            if s.running {
                self.input.extend(&s.log);
            }
        }
        self.lines = (dtr, rts);
        Ok(())
    }
}

impl SerialPort for FakePort {
    fn read(&mut self, buf: &mut [u8], timeout: Duration) -> io::Result<usize> {
        Port::read(self, buf, timeout)
    }

    fn write_all(&mut self, data: &[u8]) -> io::Result<()> {
        Port::write_all(self, data)
    }
}

struct Done {
    result: Result<(), Error>,
    lines: Vec<String>,
}

async fn commission(
    options: &str,
    state: &Arc<Mutex<State>>,
    console: TestConsole,
    manifests: ManifestSource,
) -> Done {
    let line = format!("airfrog commission {options}");
    let verbose = line.split_whitespace().any(|w| w == "--verbose");
    let words = line.split_whitespace().filter(|w| *w != "--verbose");
    let cli = TestCli::try_parse_from(words).unwrap_or_else(|e| panic!("{e}"));
    let Command::Commission(args) = cli.command else {
        panic!("{line}");
    };
    {
        let device = &mut state.lock().unwrap().firmware.device;
        if device.release_keys.is_empty() {
            device.release_keys = manifests.keys.clone();
        }
        if device.manifest_url.is_empty() {
            device.manifest_url = manifests.url.clone();
        }
    }
    let mut console = console;
    let result = {
        let mut ctx = Context {
            cli: "airfrog",
            airfrog: None,
            airfrog_password: None,
            serial_adapter: None,
            verbose,
            console: &mut console,
            manifests,
        };
        crate::commission::commission(&mut ctx, &args, "port", &mut || {
            Ok(Box::new(FakePort::new(state)) as Box<dyn Adapter>)
        })
        .await
    };
    Done {
        result,
        lines: console.lines,
    }
}

impl Done {
    fn failure(&self) -> String {
        match &self.result {
            Ok(()) => panic!("commission succeeded: {:#?}", self.lines),
            Err(e) => e.to_string(),
        }
    }

    fn has(&self, line: &str) -> bool {
        self.lines.iter().any(|l| l == line)
    }
}

fn bootloader(chip: u16) -> Vec<u8> {
    let mut data = vec![0xE9; 512];
    data[12..14].copy_from_slice(&chip.to_le_bytes());
    data
}

/// A factory image as `ci/release-files.py` writes it.
fn factory(model: u16, chip: u16) -> Vec<u8> {
    let mut data = vec![0xFF; OTA_0];
    let boot = bootloader(chip);
    data[..boot.len()].copy_from_slice(&boot);
    let entry = |kind: u8, subtype: u8, offset: u32, size: u32| {
        let mut e = vec![0xAA, 0x50, kind, subtype];
        e.extend_from_slice(&offset.to_le_bytes());
        e.extend_from_slice(&size.to_le_bytes());
        e.resize(32, 0);
        e
    };
    let mut table = entry(0, 0, 0x10000, 0x40000);
    table.extend(entry(0, 0x10, OTA_0 as u32, 0x180000));
    table.extend(entry(1, 2, 0x3F0000, 0x10000));
    data[0x8000..0x8000 + table.len()].copy_from_slice(&table);
    data.extend(image(model, "v0.4.0"));
    data
}

fn write_file(dir: &tempfile::TempDir, data: &[u8]) -> String {
    let path = dir.path().join("f.factory.bin");
    std::fs::write(&path, data).unwrap();
    path.display().to_string()
}

fn shared(state: State) -> Arc<Mutex<State>> {
    Arc::new(Mutex::new(state))
}

/// Firmware manifests with Mini's 0.4.0 and 0.5.0, 0.4.0 being the latest.
fn releases(web: &Web) -> Vec<(u32, Vec<u8>)> {
    web.airfrog_manifest();
    let files = vec![
        (0, bootloader(C3)),
        (0x8000, vec![1; 3072]),
        (OTA_0 as u32, image(1, "0.4.0")),
    ];
    let sum = |d: &[u8]| hex::encode(<sha2::Sha256 as sha2::Digest>::digest(d));
    let entry = |path: &str, d: &[u8]| serde_json::json!({ "url": web.url(path), "size": d.len(), "sha256": sum(d) });
    let mut listed = Vec::new();
    for (offset, data) in &files {
        let path = format!("/fw/{offset}.bin");
        web.put(&path, data.clone());
        let mut e = entry(&path, data);
        e["offset"] = (*offset).into();
        listed.push(e);
    }
    let release = |version: &str| {
        serde_json::json!({
            "version": version, "commit": "1a2b3c4d", "flash_size": FLASH, "files": listed,
            "image": entry("/fw/image.bin", &files[2].1), "setup": entry("/fw/setup.js", b"x"),
        })
    };
    web.signed(
        "/firmware.json",
        &serde_json::json!({
            "type": "firmware", "version": 1, "latest": { "airfrog-mini": "0.4.0" },
            "firmware": { "airfrog-mini": [release("0.5.0"), release("0.4.0")] },
        }),
    );
    files
}

#[tokio::test]
async fn a_local_image_is_installed_and_left_in_ap_mode() {
    let dir = tempfile::tempdir().unwrap();
    let data = factory(1, C3);
    let file = write_file(&dir, &data);
    let state = shared(State::new(C3));
    let options = format!("--model mini --verify --firmware {file}");
    let d = commission(&options, &state, TestConsole::default(), no_manifests()).await;
    d.result.as_ref().unwrap_or_else(|e| panic!("{e}"));
    assert_eq!(
        d.lines,
        [
            text::program::UNSIGNED,
            text::commission::CONNECTING,
            "Airfrog Mini",
            "  MCU:         ESP32-C3 revision 0.4",
            "  Flash:       4MB",
            "  MAC address: 24:A1:B2:C3:D4:E5",
            text::commission::PROGRAMMING,
            text::target::VERIFIED,
            text::target::PROGRAMMED,
            "Restarting into firmware v0.4.0...",
            "Commissioning succeeded",
            "  Use the Airfrog Access Point to set up Airfrog.",
        ]
    );
    let s = state.lock().unwrap();
    assert_eq!(s.flash[..data.len()], data);
    assert!(s.flash[data.len()..].iter().all(|&b| b == 0xFF));
    assert!(s.running);
    assert!(s.firmware.commands.is_empty());
}

#[tokio::test]
async fn the_latest_release_is_installed_not_the_highest() {
    let web = Web::start();
    let files = releases(&web);
    let state = shared(State::new(C3));
    let d = commission("--model mini", &state, TestConsole::default(), web.source()).await;
    d.result.as_ref().unwrap_or_else(|e| panic!("{e}"));
    assert!(
        d.has(&text::program::downloading("0.4.0")),
        "{:#?}",
        d.lines
    );
    assert!(!d.has(text::target::VERIFIED));
    for (offset, data) in files {
        let at = offset as usize;
        assert_eq!(state.lock().unwrap().flash[at..at + data.len()], data);
    }
    let state = shared(State::new(C3));
    let d = commission(
        "--model mini --version v0.5.0",
        &state,
        TestConsole::default(),
        web.source(),
    )
    .await;
    d.result.as_ref().unwrap_or_else(|e| panic!("{e}"));
    assert!(d.has(&text::program::downloading("0.5.0")));
}

#[tokio::test(start_paused = true)]
async fn every_setting_is_sent_with_the_network_last() {
    let dir = tempfile::tempdir().unwrap();
    let file = write_file(&dir, &factory(1, C3));
    for verbose in [false, true] {
        let state = shared(State::new(C3));
        let options = format!(
            "--model mini --firmware {file} --wifi-ssid Office --wifi-password password \
             --wifi-power-save --airfrog-recovery --hostname frog --airfrog-password Secret12 \
             --host-alias a.lan --host-alias b.lan --authorised-website onerom.org \
             --authorised-website http://127.0.0.1:18091{}",
            flag(verbose)
        );
        let d = commission(&options, &state, TestConsole::default(), no_manifests()).await;
        d.result.as_ref().unwrap_or_else(|e| panic!("{e}"));
        let s = state.lock().unwrap();
        let dev = &s.firmware.device;
        assert_eq!(dev.ssid, "Office");
        assert_eq!(dev.wifi_password.as_deref(), Some("password"));
        assert_eq!(dev.hostname, "frog");
        let (salt, key) = dev.passwords[0];
        let mut expected = [0u8; 32];
        pbkdf2_sha256(b"Secret12", &salt, &mut expected);
        assert_eq!(key, expected);
        assert_eq!(dev.host_aliases, ["a.lan", "b.lan"]);
        assert_eq!(
            dev.websites,
            ["https://onerom.org", "http://127.0.0.1:18091"]
        );
        assert_ne!(dev.settings_flags & SettingsFlag::RECOVERY.0, 0);
        assert_ne!(dev.settings_flags & SettingsFlag::WIFI_POWER_SAVE.0, 0);
        let order = &s.firmware.commands;
        let network = order
            .iter()
            .position(|&c| c == Cmd::SET_WIFI_STA.0)
            .unwrap();
        assert!(
            order[network + 1..]
                .iter()
                .all(|&c| c == Cmd::GET_WIFI_STA.0),
            "{order:?}"
        );
        let mut expected = vec![text::program::restarting("0.4.0")];
        if verbose {
            expected.extend([
                text::wifi::SAVED.to_string(),
                text::target_settings::SAVED.to_string(),
                text::host_alias::added("a.lan"),
                text::host_alias::added("b.lan"),
                text::website::added("onerom.org"),
                text::website::added("http://127.0.0.1:18091"),
            ]);
        }
        expected.extend(text::hostname::changed("frog").lines().map(str::to_string));
        expected.extend(only_verbose(verbose, text::password::SET));
        expected.extend([
            text::wifi::joining("Office"),
            text::commission::SUCCEEDED.to_string(),
        ]);
        assert_eq!(d.lines[d.lines.len() - expected.len()..], expected);
    }
}

#[tokio::test(start_paused = true)]
async fn a_network_airfrog_doesnt_connect_to_still_succeeds() {
    let dir = tempfile::tempdir().unwrap();
    let file = write_file(&dir, &factory(1, C3));
    for (reason, line) in [
        (
            StaReason::WRONG_PASSWORD.0,
            "Airfrog failed to connect to Office: wrong password",
        ),
        (
            StaReason::NETWORK_NOT_FOUND.0,
            "Airfrog failed to connect to Office: network not found",
        ),
        (0, "Airfrog failed to connect to Office"),
    ] {
        let mut s = State::new(C3);
        s.join = (StaState::FAILED.0, reason);
        let state = shared(s);
        let options =
            format!("--model mini --firmware {file} --wifi-ssid Office --wifi-password password");
        let d = commission(&options, &state, TestConsole::default(), no_manifests()).await;
        d.result.as_ref().unwrap_or_else(|e| panic!("{e}"));
        assert_eq!(
            d.lines[d.lines.len() - 2..],
            ["Commissioning succeeded", line]
        );
    }
}

#[tokio::test]
async fn a_failure_before_writing_leaves_the_flash_and_the_firmware_running() {
    let dir = tempfile::tempdir().unwrap();
    let mini = write_file(&dir, &factory(1, C3));
    let no_psram = text::commission::no_psram("Pro", "ESP32-S3");
    let wrong_chip = text::commission::wrong_mcu("Mini", "ESP32-S3");
    let small = text::commission::unsupported_flash("2MB");
    for (chip, flash_id, model, expected) in [
        (S3, 0x16_4020, "mini", &wrong_chip),
        (C3, 0x15_4020, "mini", &small),
        (S3, 0x16_4020, "pro", &no_psram),
    ] {
        let mut s = State::new(chip);
        s.flash_id = flash_id;
        let state = shared(s);
        let web = Web::start();
        releases(&web);
        let options = if model == "mini" {
            format!("--model mini --firmware {mini}")
        } else {
            "--model pro".to_string()
        };
        let d = commission(&options, &state, TestConsole::default(), web.source()).await;
        assert_eq!(&d.failure(), expected);
        let s = state.lock().unwrap();
        assert!(!s.written, "{expected}");
        assert!(s.running, "{expected}");
    }
}

#[tokio::test]
async fn an_unsupported_mcu_is_identified() {
    for (chip, name) in [(0, "ESP32"), (13, "ESP32-C6")] {
        let state = shared(State::new(chip));
        let d = commission(
            "--model mini",
            &state,
            TestConsole::default(),
            no_manifests(),
        )
        .await;
        assert_eq!(d.failure(), format!("MCU not supported: {name}"));
        let s = state.lock().unwrap();
        assert!(!s.written && s.running);
    }
}

#[tokio::test]
async fn a_file_that_isnt_the_models_factory_image_fails() {
    let dir = tempfile::tempdir().unwrap();
    let state = shared(State::new(C3));
    let mut other_chip = factory(1, C3);
    other_chip[12] = 9;
    let mut no_table = factory(1, C3);
    no_table[0x8000] = 0;
    for (data, model_mismatch) in [
        // The update image, which doesn't have a partition table.
        ([image(1, "0.4.0"), vec![0; 0x10000]].concat(), false),
        (factory(2, C3), true),
        (other_chip, true),
        (no_table, false),
        (vec![0; 20], false),
        (factory(1, C3)[..OTA_0].to_vec(), false),
    ] {
        let file = write_file(&dir, &data);
        let options = format!("--model mini --firmware {file}");
        let d = commission(&options, &state, TestConsole::default(), no_manifests()).await;
        let expected = if model_mismatch {
            text::program::wrong_model(&file)
        } else {
            text::program::invalid_file(&file)
        };
        assert_eq!(d.failure(), expected);
        assert!(d.lines.is_empty(), "{:#?}", d.lines);
    }
}

#[tokio::test]
async fn verify_finds_a_byte_that_failed_to_program() {
    let dir = tempfile::tempdir().unwrap();
    let file = write_file(&dir, &factory(1, C3));
    let mut s = State::new(C3);
    s.bad_byte = Some(0x50010);
    let state = shared(s);
    let options = format!("--model mini --verify --firmware {file}");
    let d = commission(&options, &state, TestConsole::default(), no_manifests()).await;
    assert_eq!(
        d.failure(),
        "Flash verification failed at offset 0x00000000"
    );
}

#[tokio::test(flavor = "multi_thread")]
async fn firmware_that_doesnt_answer_fails_with_the_end_of_its_log() {
    let dir = tempfile::tempdir().unwrap();
    let file = write_file(&dir, &factory(1, C3));
    let mut s = State::new(C3);
    s.silent = true;
    s.log = (0..30)
        .flat_map(|n| format!("I ({n}) line\r\n").into_bytes())
        .collect();
    let state = shared(s);
    let options = format!("--model mini --firmware {file}");
    let d = commission(&options, &state, TestConsole::default(), no_manifests()).await;
    let failure = d.failure();
    let lines: Vec<&str> = failure.lines().collect();
    assert_eq!(
        lines[..3],
        [
            "Commissioning failed: no response from Airfrog",
            "Airfrog log:",
            "  I (10) line"
        ]
    );
    assert_eq!(lines.len(), 22);
    assert_eq!(lines[21], "  I (29) line");
}

#[tokio::test]
async fn batch_commissions_until_q_and_downloads_once() {
    let web = Web::start();
    releases(&web);
    let state = shared(State::new(C3));
    let console = TestConsole {
        keys: ['x', 'q'].into(),
        ..TestConsole::default()
    };
    let d = commission("--model mini --batch", &state, console, web.source()).await;
    d.result.as_ref().unwrap_or_else(|e| panic!("{e}"));
    let count = |line: &str| d.lines.iter().filter(|l| *l == line).count();
    assert_eq!(count(text::commission::SUCCEEDED), 2);
    assert_eq!(count(&text::program::downloading("0.4.0")), 1);
    assert_eq!(
        count("Press any key to commission next device, q to exit..."),
        2
    );
}

#[tokio::test]
async fn batch_displays_a_failure_and_prompts() {
    let web = Web::start();
    releases(&web);
    let state = shared(State::new(S3));
    let console = TestConsole {
        keys: ['q'].into(),
        ..TestConsole::default()
    };
    let d = commission("--model mini --batch", &state, console, web.source()).await;
    assert!(matches!(d.result, Err(Error::Reported)));
    assert_eq!(
        d.lines[1..],
        [
            text::commission::wrong_mcu("Mini", "ESP32-S3"),
            text::commission::NEXT_DEVICE.to_string()
        ]
    );
}

#[tokio::test]
async fn invalid_settings_fail_before_connecting() {
    let state = shared(State::new(C3));
    let run = |options: &'static str| {
        let state = state.clone();
        async move {
            let options = format!("--model mini {options}");
            commission(&options, &state, TestConsole::default(), no_manifests()).await
        }
    };
    let d = run("--host-alias a --host-alias A").await;
    assert_eq!(d.failure(), text::host_alias::exists("A"));
    let d = run("--host-alias a --host-alias b --host-alias c --host-alias d --host-alias e").await;
    assert_eq!(d.failure(), text::host_alias::TOO_MANY);
    let d = run("--authorised-website onerom.org --authorised-website https://ONEROM.org").await;
    assert_eq!(d.failure(), text::website::exists("onerom.org"));
    // Without a terminal.
    let d = run("--wifi-ssid Office").await;
    assert_eq!(d.failure(), text::wifi::PASSWORD_REQUIRED);
    assert!(!state.lock().unwrap().written);

    for options in [
        "commission",
        "commission --model nano",
        "commission --model mini --version 0.1.0 --firmware f",
        "commission --model mini --wifi-password password",
        "commission --model mini --authorised-website x/y",
        "commission --model mini --batch --follow",
        "commission --model mini --wifi-ssid N --wifi-password abc",
    ] {
        let line = format!("airfrog {options}");
        assert!(
            TestCli::try_parse_from(line.split_whitespace()).is_err(),
            "{line}"
        );
    }
}

#[test]
fn files_that_dont_fit_the_flash_fail() {
    let image = |offset: u32, len: usize| Image {
        offset,
        name: String::new(),
        data: vec![0; len],
    };
    let size = FLASH as u32;
    assert!(check_images(&[image(0, 10), image(0x1000, 10)], size).is_ok());
    for bad in [
        vec![],
        vec![image(0, 0)],
        vec![image(0x800, 10)],
        vec![image(size - 0x1000, 0x1001)],
        vec![image(0xFFFF_F000, 0x2000)],
        vec![image(0, 0x1001), image(0x1000, 10)],
        vec![image(0x10000, 8192), image(0x11000, 10)],
    ] {
        assert!(check_images(&bad, size).is_err());
    }
}

/// A merged image with the app of a release, whose other files differ, isn't
/// the release's.
#[tokio::test]
async fn only_a_whole_factory_image_of_a_release_is_signed() {
    let web = Web::start();
    let files = releases(&web);
    let mut merged = vec![0xFF; OTA_0 + files[2].1.len()];
    for (offset, data) in &files {
        let at = *offset as usize;
        merged[at..at + data.len()].copy_from_slice(data);
    }
    let manifest = web.source().firmware().await.unwrap();
    assert!(manifest.contains_factory(&merged));
    for at in [100, 0x4000, 0x8000, OTA_0 + 1] {
        let mut changed = merged.clone();
        changed[at] ^= 1;
        assert!(!manifest.contains_factory(&changed), "{at:#x}");
    }
    assert!(!manifest.contains_factory(&merged[..OTA_0]));
}

#[tokio::test]
async fn a_rom_loader_failure_is_a_connection_failure_before_the_write_and_a_write_failure_after() {
    let dir = tempfile::tempdir().unwrap();
    let mini = write_file(&dir, &factory(1, C3));
    // READ_REG fails while connecting, and FLASH_DEFL_BEGIN once writing starts.
    for (op, expected) in [
        (0x0A, text::commission::connection_failed("01", "05")),
        (0x10, text::commission::write_failed("01", "05")),
    ] {
        let mut s = State::new(C3);
        s.fail_op = Some(op);
        let state = shared(s);
        let web = Web::start();
        releases(&web);
        let options = format!("--model mini --firmware {mini}");
        let d = commission(&options, &state, TestConsole::default(), web.source()).await;
        assert_eq!(d.failure(), expected);
    }
}

/// Over serial, once the firmware answers, its manifest address and
/// release keys are checked before any setting is sent.
#[tokio::test(start_paused = true)]
async fn firmware_built_for_another_manifest_or_keys_gets_no_settings() {
    let dir = tempfile::tempdir().unwrap();
    let file = write_file(&dir, &factory(1, C3));
    let options = format!("--model mini --firmware {file} --hostname frog");
    let other = "https://example.org/manifest.json";
    for (url, keys, failure) in [
        (
            other,
            Vec::new(),
            text::select::unsupported_firmware("port"),
        ),
        (
            "",
            vec![[1u8; 32]],
            text::select::unsupported_firmware("port"),
        ),
    ] {
        let state = shared(State::new(C3));
        {
            let device = &mut state.lock().unwrap().firmware.device;
            device.manifest_url = url.to_string();
            device.release_keys = keys;
        }
        let d = commission(&options, &state, TestConsole::default(), no_manifests()).await;
        assert_eq!(d.result.unwrap_err().to_string(), failure);
        let s = state.lock().unwrap();
        assert_eq!(s.firmware.device.hostname, "airfrog");
        assert!(
            s.firmware
                .commands
                .iter()
                .all(|&c| c != Cmd::SET_HOSTNAME.0),
            "{:?}",
            s.firmware.commands
        );
    }
}
