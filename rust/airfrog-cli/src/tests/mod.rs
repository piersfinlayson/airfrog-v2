// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! The commands against airfrog-fake's Airfrog, with manifests from a local
//! HTTP server signed with a test key.  Output is compared with the schema's
//! wording, so a reworded message doesn't fail a test, and the values in it
//! do.

mod airfrog;
mod commission;
mod extensions;
mod led;
mod manifests;
#[cfg(feature = "recovery")]
mod recovery;
mod security;
mod self_cmd;
mod target;

use std::collections::{BTreeMap, VecDeque};
use std::io::{Read, Write};
use std::net::TcpListener;
use std::sync::{Arc, Mutex};

use airfrog_fake::{Config, Fake, Record};
use clap::Parser;
use ed25519_dalek::{Signer, SigningKey};

use crate::args::Command;
use crate::{Console, Context, Error, ManifestSource};

/// A console that records what is displayed and answers prompts from lists.
#[derive(Default)]
pub(crate) struct TestConsole {
    pub lines: Vec<String>,
    /// Each hidden read's answer, `None` as without a terminal.
    pub hidden: VecDeque<Option<String>>,
    pub confirms: VecDeque<bool>,
    /// Each key press, none left as without a terminal.
    pub keys: VecDeque<char>,
    pub interactive: bool,
}

impl Console for TestConsole {
    fn line(&mut self, line: &str) {
        self.lines.extend(line.lines().map(str::to_string));
    }

    fn read_hidden(&mut self, prompt: &str) -> Result<Option<String>, Error> {
        self.lines.push(prompt.to_string());
        Ok(self.hidden.pop_front().flatten())
    }

    fn text(&mut self, text: &str) {
        self.lines.push(text.to_string());
    }

    fn read_key(&mut self) -> Result<Option<char>, Error> {
        Ok(self.keys.pop_front())
    }

    fn interactive(&self) -> bool {
        self.interactive
    }

    fn confirm(&mut self, question: &str) -> Result<bool, Error> {
        self.lines.push(question.to_string());
        Ok(self
            .confirms
            .pop_front()
            .expect("a confirmation was expected"))
    }
}

#[derive(Parser)]
pub(crate) struct TestCli {
    #[command(subcommand)]
    pub command: Command,
}

/// The test key's private half.
const TEST_KEY: [u8; 32] = [7; 32];

pub(crate) fn test_key() -> SigningKey {
    SigningKey::from_bytes(&TEST_KEY)
}

/// The test key's public half.
pub(crate) fn test_public() -> [u8; 32] {
    test_key().verifying_key().to_bytes()
}

/// A minisign signature file of `body` by `key`.
pub(crate) fn minisig(body: &[u8], key: &SigningKey) -> Vec<u8> {
    use base64::Engine;
    let mut sig = b"Ed".to_vec();
    sig.extend_from_slice(&key.verifying_key().to_bytes()[..8]);
    sig.extend_from_slice(&key.sign(body).to_bytes());
    let line = base64::engine::general_purpose::STANDARD.encode(sig);
    format!("untrusted comment: test\n{line}\ntrusted comment: test\nAAAA\n").into_bytes()
}

/// An HTTP server on 127.0.0.1 serving files by path.
pub(crate) struct Web {
    pub base: String,
    files: Arc<Mutex<BTreeMap<String, Vec<u8>>>>,
}

impl Web {
    pub fn start() -> Self {
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let base = format!("http://{}", listener.local_addr().unwrap());
        let files: Arc<Mutex<BTreeMap<String, Vec<u8>>>> = Arc::default();
        let served = files.clone();
        std::thread::spawn(move || {
            for stream in listener.incoming() {
                let Ok(mut stream) = stream else { continue };
                let mut request = Vec::new();
                let mut buf = [0u8; 1024];
                while !request.windows(4).any(|w| w == b"\r\n\r\n") {
                    match stream.read(&mut buf) {
                        Ok(0) | Err(_) => break,
                        Ok(n) => request.extend_from_slice(&buf[..n]),
                    }
                }
                let text = String::from_utf8_lossy(&request);
                let path = text.split_whitespace().nth(1).unwrap_or("/").to_string();
                let body = served.lock().unwrap().get(&path).cloned();
                let (status, body) = match body {
                    Some(b) => ("200 OK", b),
                    None => ("404 Not Found", Vec::new()),
                };
                let head = format!(
                    "HTTP/1.1 {status}\r\nContent-Length: {}\r\nConnection: close\r\n\r\n",
                    body.len()
                );
                let _ = stream.write_all(head.as_bytes());
                let _ = stream.write_all(&body);
            }
        });
        Self { base, files }
    }

    pub fn url(&self, path: &str) -> String {
        format!("{}{path}", self.base)
    }

    pub fn put(&self, path: &str, body: impl Into<Vec<u8>>) {
        self.files
            .lock()
            .unwrap()
            .insert(path.to_string(), body.into());
    }

    /// Serves `value` at `path` with its signature by the test key.
    pub fn signed(&self, path: &str, value: &serde_json::Value) {
        let body = serde_json::to_vec(value).unwrap();
        self.put(&format!("{path}.minisig"), minisig(&body, &test_key()));
        self.put(path, body);
    }

    /// The Airfrog manifest at /manifest.json, pointing to the other
    /// manifests on this server, each signed with the test key.
    pub fn airfrog_manifest(&self) {
        let key = hex::encode(test_public());
        let at = |path: &str| serde_json::json!({ "url": self.url(path), "key": key });
        self.signed(
            "/manifest.json",
            &serde_json::json!({
                "type": "airfrog",
                "version": 1,
                "ui_manifest": at("/ui.json"),
                "firmware_manifest": at("/firmware.json"),
                "support_firmware_manifest": at("/support-firmware.json"),
                "cli_manifest": at("/cli.json"),
                "extensions_manifest": at("/extensions.json"),
                "js_library": self.url("/js/"),
                "full_access_websites": ["https://airfrog.org"],
            }),
        );
    }

    pub fn source(&self) -> ManifestSource {
        ManifestSource {
            url: self.url("/manifest.json"),
            keys: vec![test_public()],
        }
    }
}

/// K for `password` with `salt` at Airfrog's 100,000 iterations.
pub(crate) fn pbkdf2_sha256(password: &[u8], salt: &[u8], out: &mut [u8; 32]) {
    pbkdf2::pbkdf2_hmac::<sha2::Sha256>(password, salt, 100_000, out);
}

/// A manifest source with nothing at its address.
pub(crate) fn no_manifests() -> ManifestSource {
    ManifestSource {
        url: "http://127.0.0.1:9/manifest.json".to_string(),
        keys: vec![test_public()],
    }
}

/// `file` with its signature by the test key after it, as a signed file.
pub(crate) fn signed_file(file: &[u8]) -> Vec<u8> {
    signed_file_by(&TEST_KEY, file)
}

/// `file` with its signature by the Ed25519 key `secret` after it.
pub(crate) fn signed_file_by(secret: &[u8; 32], file: &[u8]) -> Vec<u8> {
    let mut out = file.to_vec();
    out.resize(file.len().next_multiple_of(4), 0);
    out.extend_from_slice(b"AFSG");
    out.extend_from_slice(&airfrog_fake::signature(secret, file));
    out
}

/// Sets the fake Airfrog's manifest address and release keys to
/// `manifests`', as in firmware built with them, unless it has its own.
pub(crate) fn built_for(config: &mut Config, manifests: &ManifestSource) {
    let device = &mut config.device;
    if device.release_keys.is_empty() {
        device.release_keys = manifests.keys.clone();
    }
    if device.manifest_url.is_empty() {
        device.manifest_url = manifests.url.clone();
    }
}

/// A serial port to `device`, Airfrog's firmware.
struct SerialFirmware {
    device: airfrog_fake::SerialDevice,
    lines: airfrog_client::SerialLines,
    output: VecDeque<u8>,
}

impl airfrog_client::SerialPort for SerialFirmware {
    fn read(&mut self, buf: &mut [u8], timeout: std::time::Duration) -> std::io::Result<usize> {
        if self.output.is_empty() {
            std::thread::sleep(timeout.min(std::time::Duration::from_millis(10)));
        }
        let n = buf.len().min(self.output.len());
        for b in &mut buf[..n] {
            *b = self.output.pop_front().unwrap();
        }
        Ok(n)
    }

    fn write_all(&mut self, data: &[u8]) -> std::io::Result<()> {
        let Self {
            device,
            lines,
            output,
        } = self;
        lines.push(data, |line| output.extend(device.answer(line)));
        Ok(())
    }
}

/// A connection over serial to `device`, Airfrog's firmware.
pub(crate) async fn serial_airfrog(device: airfrog_fake::SerialDevice) -> airfrog_client::Airfrog {
    let port = SerialFirmware {
        device,
        lines: airfrog_client::SerialLines::default(),
        output: VecDeque::new(),
    };
    airfrog_client::Airfrog::serial(
        "port",
        Box::new(port),
        Box::new(|_| {}),
        std::time::Duration::from_secs(5),
    )
    .await
    .unwrap()
}

/// The result and displayed lines of a command run.
pub(crate) struct Run {
    pub result: Result<(), Error>,
    pub lines: Vec<String>,
    pub record: Record,
}

impl Run {
    pub fn ok(&self) -> &Self {
        if let Err(e) = &self.result {
            panic!("command failed: {e}\n{:#?}", self.lines);
        }
        self
    }

    /// The failure's text.
    pub fn failure(&self) -> String {
        match &self.result {
            Ok(()) => panic!("command succeeded: {:#?}", self.lines),
            Err(e) => e.to_string(),
        }
    }
}

/// Runs `line`, for example `wifi inspect`, against a fake Airfrog with
/// `config`.
pub(crate) async fn run_with(
    line: &str,
    config: Config,
    console: TestConsole,
    manifests: ManifestSource,
) -> Run {
    let mut config = config;
    built_for(&mut config, &manifests);
    let fake = Fake::start(config);
    let mut console = console;
    let result = run_on(&fake, line, &mut console, manifests).await;
    let record = fake.finish();
    Run {
        result,
        lines: console.lines,
        record,
    }
}

/// Runs `line` against `fake`.
pub(crate) async fn run_on(
    fake: &Fake,
    line: &str,
    console: &mut TestConsole,
    manifests: ManifestSource,
) -> Result<(), Error> {
    let verbose = line.split_whitespace().any(|w| w == "--verbose");
    let words = line.split_whitespace().filter(|w| *w != "--verbose");
    let cli = TestCli::try_parse_from(std::iter::once("airfrog").chain(words))
        .unwrap_or_else(|e| panic!("{line}: {e}"));
    let mut ctx = Context {
        cli: "airfrog",
        airfrog: Some(fake.host().to_string()),
        airfrog_password: None,
        serial_adapter: None,
        verbose,
        console,
        manifests,
    };
    crate::run(&cli.command, &mut ctx).await
}

/// `--verbose`, or nothing.
pub(crate) fn flag(verbose: bool) -> &'static str {
    if verbose { " --verbose" } else { "" }
}

/// `line` where `verbose`, otherwise no lines.
pub(crate) fn only_verbose(verbose: bool, line: impl Into<String>) -> Vec<String> {
    verbose.then(|| line.into()).into_iter().collect()
}

/// Runs `line` against a fake Airfrog with `config`, without manifests.
pub(crate) async fn run(line: &str, config: Config) -> Run {
    run_with(line, config, TestConsole::default(), no_manifests()).await
}

pub(crate) fn config() -> Config {
    Config::default()
}
