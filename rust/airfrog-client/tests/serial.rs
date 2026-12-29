// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! airfrog-client over serial against a port that answers as Airfrog does.

use std::collections::VecDeque;
use std::io;
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use airfrog_client::{
    Airfrog, AirfrogError, ExtensionFlags, Firmware, IdentifyFlag, Interface, LogLine, Operation,
    RgbFlags, SerialLines, SerialPort, Service, StatusLedMode, TargetInfo, TargetState,
};
use airfrog_fake::awp::{ErrorCode, MessageType};
use airfrog_fake::{Device, SerialDevice, Target};
use base64::Engine;
use base64::engine::general_purpose::STANDARD;

const PREFIX: &str = "@af ";
const HEADER_LEN: usize = 48;
const RESPONSE: u16 = 1;
const TIMEOUT: Duration = Duration::from_secs(5);

fn line(kind: u16, flags: u16, payload: &[u8]) -> Vec<u8> {
    let mut message = vec![0; HEADER_LEN];
    message[..2].copy_from_slice(&kind.to_le_bytes());
    message[2..4].copy_from_slice(&flags.to_le_bytes());
    message.extend_from_slice(payload);
    format!("{PREFIX}{}\n", STANDARD.encode(message)).into_bytes()
}

fn hello() -> Vec<u8> {
    let mut payload = vec![0; 64];
    payload[..2].copy_from_slice(&1u16.to_le_bytes());
    payload[4..8].copy_from_slice(&8192u32.to_le_bytes());
    line(MessageType::HELLO.0, RESPONSE, &payload)
}

/// A request's type and payload, and the bytes to return.
type Answer = Box<dyn FnMut(u16, &[u8]) -> Vec<u8> + Send>;

struct Port {
    answer: Answer,
    lines: SerialLines,
    input: VecDeque<u8>,
    longest: Arc<Mutex<usize>>,
}

impl Port {
    fn new(answer: impl FnMut(u16, &[u8]) -> Vec<u8> + Send + 'static) -> Self {
        Self {
            answer: Box::new(answer),
            lines: SerialLines::default(),
            input: VecDeque::new(),
            longest: Arc::default(),
        }
    }
}

impl SerialPort for Port {
    fn read(&mut self, buf: &mut [u8], timeout: Duration) -> io::Result<usize> {
        if self.input.is_empty() {
            std::thread::sleep(timeout.min(Duration::from_millis(20)));
        }
        // A few bytes at a time, as a serial port's reads are.
        let n = buf.len().min(self.input.len()).min(7);
        for b in &mut buf[..n] {
            *b = self.input.pop_front().unwrap();
        }
        Ok(n)
    }

    fn write_all(&mut self, data: &[u8]) -> io::Result<()> {
        let Self {
            answer,
            lines,
            input,
            longest,
        } = self;
        lines.push(data, |l| {
            let mut longest = longest.lock().unwrap();
            *longest = (*longest).max(l.len());
            let message = STANDARD.decode(&l[PREFIX.len()..]).unwrap();
            let kind = u16::from_le_bytes([message[0], message[1]]);
            input.extend(answer(kind, &message[HEADER_LEN..]));
        });
        Ok(())
    }
}

/// Answers HELLO, and any other request with `answer`.
fn airfrog(mut answer: impl FnMut(&[u8]) -> Vec<u8> + Send + 'static) -> Port {
    Port::new(move |kind, payload| {
        if kind == MessageType::HELLO.0 {
            hello()
        } else {
            answer(payload)
        }
    })
}

fn no_log() -> LogLine {
    Box::new(|_| {})
}

async fn connect(port: Port) -> Airfrog {
    Airfrog::serial("port", Box::new(port), no_log(), TIMEOUT)
        .await
        .unwrap()
}

#[tokio::test]
async fn log_lines_around_a_response_are_passed_on_in_order() {
    let seen = Arc::new(Mutex::new(Vec::new()));
    let lines = seen.clone();
    let port = airfrog(|payload| {
        let mut out = b"I (1) first\r\n".to_vec();
        out.extend(line(MessageType::AIRFROG_CMD.0, RESPONSE, payload));
        out.extend_from_slice(b"@af not base64\nI (2) last\n");
        out
    });
    let log: LogLine = Box::new(move |l| lines.lock().unwrap().push(l.to_string()));
    let a = Airfrog::serial("port", Box::new(port), log, TIMEOUT)
        .await
        .unwrap();
    assert_eq!(a.host(), "port");
    let response = a.airfrog_cmd(5, &[1, 2, 3], TIMEOUT).await.unwrap();
    assert_eq!(response[response.len() - 3..], [1, 2, 3]);
    // The lines after the response are read while idle.
    let until = Instant::now() + TIMEOUT;
    while seen.lock().unwrap().len() < 3 && Instant::now() < until {
        std::thread::sleep(Duration::from_millis(20));
    }
    assert_eq!(
        *seen.lock().unwrap(),
        ["I (1) first", "@af not base64", "I (2) last"]
    );
}

#[tokio::test]
async fn hello_is_sent_until_airfrog_responds() {
    let mut sent = 0;
    let port = Port::new(move |_, _| {
        sent += 1;
        if sent < 3 { Vec::new() } else { hello() }
    });
    Airfrog::serial("port", Box::new(port), no_log(), TIMEOUT)
        .await
        .unwrap();
}

#[tokio::test]
async fn no_hello_is_a_timeout() {
    let port = Port::new(|_, _| b"I (1) log only\n".to_vec());
    let e = Airfrog::serial("port", Box::new(port), no_log(), Duration::from_millis(700))
        .await
        .unwrap_err();
    assert_eq!(e, AirfrogError::Timeout);
}

#[tokio::test]
async fn an_error_is_the_websockets() {
    let a = connect(airfrog(|_| {
        line(
            MessageType::ERROR.0,
            RESPONSE,
            &ErrorCode::OUT_OF_RANGE.0.to_le_bytes(),
        )
    }))
    .await;
    let e = a.airfrog_cmd(5, &[], TIMEOUT).await.unwrap_err();
    assert_eq!(e, AirfrogError::OutOfRange);
    assert!(!a.is_closed());
}

#[tokio::test]
async fn a_late_response_is_not_the_next_requests() {
    let a = connect(airfrog(|_| Vec::new())).await;
    let short = Duration::from_millis(100);
    assert_eq!(
        a.airfrog_cmd(5, &[], short).await.unwrap_err(),
        AirfrogError::Timeout
    );
    assert!(a.is_closed());
    assert_eq!(
        a.airfrog_cmd(6, &[], short).await.unwrap_err(),
        AirfrogError::Timeout
    );
}

#[tokio::test]
async fn target_commands_are_not_offered() {
    let a = connect(airfrog(|_| Vec::new())).await;
    let e = a.claim(TIMEOUT).await.unwrap_err();
    assert_eq!(e, AirfrogError::NotOffered);
    let e = a
        .target_cmd(Service::RESET, Operation::RESET_RESET, &[], TIMEOUT)
        .await
        .unwrap_err();
    assert_eq!(e, AirfrogError::NotOffered);
    let e = a
        .identify(IdentifyFlag(0), &[Firmware::ONE_ROM])
        .await
        .unwrap_err();
    assert_eq!(e, AirfrogError::NotOffered);
    assert!(!a.is_closed());
}

/// A port to Airfrog's firmware, and the firmware.
fn firmware(target: Target) -> (Port, Arc<Mutex<SerialDevice>>) {
    let mut device = SerialDevice::new(Device::default());
    device.target = target;
    let device = Arc::new(Mutex::new(device));
    let answering = device.clone();
    let port =
        Port::new(move |kind, payload| answering.lock().unwrap().answer(&request(kind, payload)));
    (port, device)
}

/// The line of a request, without its newline.
fn request(kind: u16, payload: &[u8]) -> Vec<u8> {
    let mut l = line(kind, 0, payload);
    l.pop();
    l
}

#[tokio::test]
async fn target_is_requested_each_time() {
    let (port, device) = firmware(Target::identifying());
    let a = connect(port).await;
    assert_eq!(a.target().state, TargetState::IDENTIFYING);
    device.lock().unwrap().target = Target::one_rom_running();
    let target = a.target();
    assert!(target.identified() && target.running());
    assert_eq!(target.firmware, Firmware::ONE_ROM);
    assert!(target.offers(Service::PICOBOOT_ORICP));
    // AIRFROG_CMD's responses aren't affected.
    assert_eq!(a.hostname().await.unwrap().hostname, "airfrog");
}

#[tokio::test]
async fn wait_for_target_requests_until_the_condition_or_the_timeout() {
    let (port, device) = firmware(Target::identifying());
    let a = connect(port).await;
    let start = Instant::now();
    let wait = Duration::from_millis(600);
    let target = a.wait_for_target(wait, TargetInfo::identified).await;
    assert_eq!(target.unwrap(), None);
    assert!(start.elapsed() >= wait);

    let change = std::thread::spawn(move || {
        std::thread::sleep(Duration::from_millis(300));
        device.lock().unwrap().target = Target::one_rom_running();
    });
    let target = a.wait_for_target(TIMEOUT, TargetInfo::identified).await;
    assert!(target.unwrap().unwrap().running());
    change.join().unwrap();

    // The latest TARGET, without waiting.
    let target = a.wait_for_target(Duration::ZERO, |_| true).await;
    assert!(target.unwrap().unwrap().identified());
}

#[tokio::test]
async fn target_requests_have_an_interval() {
    let requests = Arc::new(Mutex::new(0));
    let count = requests.clone();
    let mut device = SerialDevice::new(Device::default());
    device.target = Target::identifying();
    let a = connect(Port::new(move |kind, payload| {
        if kind == MessageType::TARGET.0 {
            *count.lock().unwrap() += 1;
        }
        device.answer(&request(kind, payload))
    }))
    .await;
    let wait = Duration::from_secs(1);
    let target = a.wait_for_target(wait, TargetInfo::identified).await;
    assert_eq!(target.unwrap(), None);
    let requests = *requests.lock().unwrap();
    assert!((2..=6).contains(&requests), "{requests}");
}

/// A firmware that doesn't answer TARGET over serial.
#[tokio::test]
async fn an_unanswered_target_request_is_a_timeout() {
    let a = connect(airfrog(|_| b"W (1) serial: Request ignored\n".to_vec())).await;
    let target = a.wait_for_target(Duration::ZERO, |_| true).await;
    assert_eq!(target.unwrap_err(), AirfrogError::Timeout);
    assert!(a.is_closed());
    assert_eq!(a.target(), TargetInfo::default());
}

#[tokio::test]
async fn a_password_is_in_hello_and_not_required() {
    let (port, device) = firmware(Target::one_rom_running());
    device
        .lock()
        .unwrap()
        .device
        .passwords
        .push(([1; 16], [1; 32]));
    let a = connect(port).await;
    assert!(a.has_password());
    assert!(a.target().identified());
    let (port, _) = firmware(Target::one_rom_running());
    assert!(!connect(port).await.has_password());
}

#[tokio::test]
async fn hello_over_serial_reports_serial_and_the_firmwares_keys() {
    let (port, device) = firmware(Target::one_rom_running());
    {
        let d = &mut device.lock().unwrap().device;
        d.release_keys = vec![[3; 32], [4; 32]];
        d.manifest_url = "https://example.org/manifest.json".to_string();
    }
    let a = connect(port).await;
    assert_eq!(a.interface(), Interface::Serial);
    assert_eq!(a.release_keys(), [[3; 32], [4; 32]]);
    assert_eq!(a.manifest_url(), "https://example.org/manifest.json");
}

/// Over serial the key is sent unencrypted, as serial doesn't log in.
#[tokio::test]
async fn set_password_over_serial_sends_the_key_unencrypted() {
    let (port, device) = firmware(Target::one_rom_running());
    let a = connect(port).await;
    a.set_password(Some("Frogs123")).await.unwrap();
    let (salt, key) = device.lock().unwrap().device.passwords[0];
    let mut expected = [0u8; 32];
    pbkdf2::pbkdf2_hmac::<sha2::Sha256>(b"Frogs123", &salt, 100_000, &mut expected);
    assert_eq!(key, expected);
}

/// An unsigned extension installs over serial and is reported unsigned.
#[tokio::test]
async fn an_unsigned_extension_installs_over_serial() {
    let (port, device) = firmware(Target::one_rom_running());
    let a = connect(port).await;
    let image = extension_image("hello");
    a.install_extension(&image, ExtensionFlags::default(), None)
        .await
        .unwrap();
    let list = a.extensions().await.unwrap();
    assert_eq!(list.len(), 1);
    assert!(list[0].unsigned);
    assert_eq!(device.lock().unwrap().device.extensions[0].name, "hello");
}

/// An extension image named `name` without a module.
fn extension_image(name: &str) -> Vec<u8> {
    let metadata = format!(r#"{{"name":"{name}","version":"0.1.0"}}"#);
    let head = 28 + 2 + name.len();
    let mut image = b"AFXI".to_vec();
    image.resize(28, 0);
    image[12..16].copy_from_slice(&(head as u32).to_le_bytes());
    image[16..20].copy_from_slice(&(metadata.len() as u32).to_le_bytes());
    image[20..24].copy_from_slice(&((head + metadata.len()) as u32).to_le_bytes());
    image.extend_from_slice(&(name.len() as u16).to_le_bytes());
    image.extend_from_slice(name.as_bytes());
    image.extend_from_slice(metadata.as_bytes());
    image
}

#[tokio::test]
async fn a_full_write_fits_in_the_longest_line() {
    let port = airfrog(|payload| line(MessageType::AIRFROG_CMD.0, RESPONSE, &payload[..4]));
    let longest = port.longest.clone();
    let a = connect(port).await;
    let max = a.max_transfer() as usize;
    assert!(max >= 4096, "{max}");
    // A write's fields are a 4-byte offset and the data.
    a.airfrog_cmd(5, &vec![0; 4 + max], TIMEOUT).await.unwrap();
    assert!(*longest.lock().unwrap() <= 8192);
}

#[tokio::test]
async fn the_led_commands_work_over_serial() {
    let (port, device) = firmware(Target::one_rom_running());
    let a = connect(port).await;
    a.set_status_led(StatusLedMode::OFF).await.unwrap();
    assert_eq!(a.status_led().await.unwrap(), StatusLedMode::OFF);
    a.locate().await.unwrap();
    let flags = RgbFlags {
        current: true,
        boot: true,
    };
    a.set_rgb(flags, &[[1, 2, 3]]).await.unwrap();
    let rgb = a.rgb().await.unwrap();
    assert_eq!(
        (rgb.colours, rgb.boot_colours),
        (vec![[1, 2, 3]], vec![[1, 2, 3]])
    );
    assert_eq!(device.lock().unwrap().device.locates, 1);
}

/// `bytes` after their 2-byte length, as a list entry and a text are.
fn sized(bytes: &[u8]) -> Vec<u8> {
    let mut out = (bytes.len() as u16).to_le_bytes().to_vec();
    out.extend_from_slice(bytes);
    out
}

/// A GET_BOARDS entry.
fn board_entry(id: u32, name: &str) -> Vec<u8> {
    let mut e = id.to_le_bytes().to_vec();
    e.extend(sized(b"One ROM"));
    e.extend(sized(name.as_bytes()));
    e
}

/// A WIFI_SCAN entry for a network with a password.
fn network_entry(rssi: i8, ssid: &str) -> Vec<u8> {
    let mut e = vec![rssi as u8, 1, 6, 0];
    e.extend(sized(ssid.as_bytes()));
    e
}

/// An extension image header without its reserved values, followed by
/// `extra`.
fn extension_header(name: &str, extra: &[u8]) -> Vec<u8> {
    let mut header = vec![0; 28];
    header.extend(sized(name.as_bytes()));
    header.extend_from_slice(extra);
    header
}

/// A GET_EXTENSIONS entry with the Tab checkbox ticked.
fn extension_entry(header: &[u8]) -> Vec<u8> {
    let mut e = vec![1, 0, 0, 0, 0, 0];
    e.extend(sized(header));
    e
}

/// A list response: `head`, the count, then each entry after its length.
fn list(head: &[u8], entries: &[Vec<u8>]) -> Vec<u8> {
    let mut out = head.to_vec();
    out.extend((entries.len() as u16).to_le_bytes());
    for e in entries {
        out.extend(sized(e));
    }
    out
}

/// WIFI_SCAN's state done.
const SCAN_DONE: [u8; 2] = [2, 0];

/// A connection whose every AIRFROG_CMD response is `response`.
async fn responding(response: Vec<u8>) -> Airfrog {
    connect(airfrog(move |_| {
        line(MessageType::AIRFROG_CMD.0, RESPONSE, &response)
    }))
    .await
}

fn longer(mut entry: Vec<u8>) -> Vec<u8> {
    entry.extend_from_slice(b"new");
    entry
}

fn shorter(mut entry: Vec<u8>) -> Vec<u8> {
    entry.pop();
    entry
}

#[tokio::test]
async fn bytes_after_a_list_entrys_fields_are_skipped() {
    let boards = [
        longer(board_entry(1, "fire-24-e")),
        board_entry(2, "fire-28-c"),
    ];
    let a = responding(list(&[], &boards)).await;
    let found = a.boards().await.unwrap();
    let names: Vec<_> = found.iter().map(|b| (b.id, b.name.as_str())).collect();
    assert_eq!(names, [(1, "fire-24-e"), (2, "fire-28-c")]);

    let networks = [
        longer(network_entry(-40, "first")),
        network_entry(-50, "second"),
    ];
    let a = responding(list(&SCAN_DONE, &networks)).await;
    let (_, found) = a.wifi_scan(false).await.unwrap();
    let found: Vec<_> = found.iter().map(|n| (n.rssi, n.ssid.as_str())).collect();
    assert_eq!(found, [(-40, "first"), (-50, "second")]);

    let extensions = [
        longer(extension_entry(&extension_header("hello", b"new"))),
        extension_entry(&extension_header("other", b"")),
    ];
    let a = responding(list(&[], &extensions)).await;
    let found = a.extensions().await.unwrap();
    let found: Vec<_> = found.iter().map(|e| (e.name.as_str(), e.tab)).collect();
    assert_eq!(found, [("hello", true), ("other", true)]);
}

/// A second entry follows each short one, so its bytes are there to read.
#[tokio::test]
async fn an_entry_shorter_than_its_fields_is_an_invalid_message() {
    let invalid = |e: AirfrogError| assert!(matches!(e, AirfrogError::InvalidMessage(_)), "{e:?}");

    let boards = [shorter(board_entry(1, "a")), board_entry(2, "b")];
    let a = responding(list(&[], &boards)).await;
    invalid(a.boards().await.unwrap_err());

    let networks = [shorter(network_entry(-40, "a")), network_entry(-50, "b")];
    let a = responding(list(&SCAN_DONE, &networks)).await;
    invalid(a.wifi_scan(false).await.unwrap_err());

    let good = extension_entry(&extension_header("b", b""));
    for short in [
        shorter(extension_entry(&extension_header("a", b""))),
        extension_entry(&shorter(extension_header("a", b""))),
    ] {
        let a = responding(list(&[], &[short, good.clone()])).await;
        invalid(a.extensions().await.unwrap_err());
    }
}
