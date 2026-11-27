// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! `self check` and `self download`.

use clap::Parser;

use super::{TestConsole, Web};
use crate::schema::text::self_cmd as t;
use crate::self_cmd::{SelfCommand, SelfDownloadArgs, check, download};
use crate::{Context, Error};

const LINUX: &str = "x86_64-unknown-linux-gnu";
const ARM: &str = "armv7-unknown-linux-gnueabihf";
const MAC: &str = "universal-apple-darwin";

/// 0.3.0 for Linux, and 0.2.0 for Linux, ARM and macOS.  ARM's and macOS's
/// latest is 0.2.0.
fn web() -> Web {
    let web = Web::start();
    web.airfrog_manifest();
    let file = |target: &str, name: &str| {
        let data = name.as_bytes();
        let path = format!("/cli/{name}");
        web.put(&path, data);
        serde_json::json!({ "target": target, "url": web.url(&path), "size": data.len(),
            "sha256": hex::encode(<sha2::Sha256 as sha2::Digest>::digest(data)) })
    };
    web.signed(
        "/cli.json",
        &serde_json::json!({
            "type": "cli", "version": 1,
            "latest": { LINUX: "0.3.0", ARM: "0.2.0", MAC: "0.2.0" },
            "releases": [
                { "version": "0.3.0", "platforms": [file(LINUX, "a_0.3.0_amd64.deb")] },
                { "version": "0.2.0", "platforms": [
                    file(LINUX, "a_0.2.0_amd64.deb"), file(ARM, "a_0.2.0_armhf.deb"),
                    file(MAC, "a-0.2.0-macos.zip"),
                ] },
            ],
        }),
    );
    web
}

#[derive(Parser)]
struct Cli {
    #[command(subcommand)]
    command: SelfCommand,
}

fn args(line: &str) -> SelfDownloadArgs {
    let cli = Cli::try_parse_from(format!("self download {line}").split_whitespace()).unwrap();
    let SelfCommand::Download(args) = cli.command else {
        panic!("{line}");
    };
    args
}

async fn run<'a>(
    web: &Web,
    f: impl AsyncFnOnce(&mut Context<'_>) -> Result<(), Error>,
) -> (Result<(), Error>, Vec<String>) {
    let mut console = TestConsole::default();
    let result = {
        let mut ctx = Context {
            cli: "airfrog",
            airfrog: None,
            airfrog_password: None,
            serial_adapter: None,
            verbose: false,
            console: &mut console,
            manifests: web.source(),
        };
        f(&mut ctx).await
    };
    (result, console.lines)
}

#[tokio::test]
async fn check_compares_with_this_architectures_latest() {
    let web = web();
    for (arch, current, expected) in [
        (LINUX, "0.2.0", t::available("0.3.0")),
        (LINUX, "0.3.0", t::UP_TO_DATE.to_string()),
        (ARM, "0.2.0", t::UP_TO_DATE.to_string()),
        (MAC, "0.3.0", t::ahead("0.2.0")),
    ] {
        let (result, lines) = run(&web, async |ctx| check(ctx, current, Some(arch)).await).await;
        result.unwrap();
        assert_eq!(lines[0], t::current(current));
        assert_eq!(lines[1..].join("\n"), expected);
    }
    let (result, _) = run(&web, async |ctx| check(ctx, "0.1.0", None).await).await;
    assert!(result.unwrap_err().to_string().contains(LINUX));
}

#[tokio::test]
async fn download_saves_the_chosen_file() {
    let web = web();
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().display().to_string();
    for (options, arch, name) in [
        ("", LINUX, "a_0.3.0_amd64.deb"),
        ("--version v0.2.0", LINUX, "a_0.2.0_amd64.deb"),
        (
            "--arch armv7-unknown-linux-gnueabihf",
            LINUX,
            "a_0.2.0_armhf.deb",
        ),
    ] {
        let a = args(&format!("{options} --path {path}"));
        let (result, lines) = run(&web, async |ctx| download(ctx, &a, Some(arch)).await).await;
        result.unwrap();
        assert_eq!(
            std::fs::read(dir.path().join(name)).unwrap(),
            name.as_bytes()
        );
        // The install step is displayed only for this machine's file.
        let hint = lines.iter().any(|l| l.contains("dpkg"));
        assert_eq!(hint, name.contains("amd64"), "{lines:#?}");
    }
    let a = args(&format!("--path {path}"));
    let (result, _) = run(&web, async |ctx| download(ctx, &a, Some(LINUX)).await).await;
    let file = dir.path().join("a_0.3.0_amd64.deb").display().to_string();
    assert_eq!(result.unwrap_err().to_string(), t::exists(&file));
    let a = args(&format!("--force --path {path}"));
    let (result, _) = run(&web, async |ctx| download(ctx, &a, Some(LINUX)).await).await;
    result.unwrap();
}

#[tokio::test]
async fn all_downloads_every_architecture_of_a_release() {
    let web = web();
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().display().to_string();
    let a = args(&format!("--arch all --version 0.2.0 --path {path}"));
    let (result, _) = run(&web, async |ctx| download(ctx, &a, None).await).await;
    result.unwrap();
    assert_eq!(std::fs::read_dir(dir.path()).unwrap().count(), 3);
    let a = args("--arch all --output x");
    let (result, _) = run(&web, async |ctx| download(ctx, &a, None).await).await;
    assert_eq!(result.unwrap_err().to_string(), t::ALL_WITH_OUTPUT);
}

#[tokio::test]
async fn an_unknown_architecture_and_one_a_release_lacks_differ() {
    let web = web();
    let a = args("--arch mips");
    let (result, _) = run(&web, async |ctx| download(ctx, &a, None).await).await;
    assert!(
        result
            .unwrap_err()
            .to_string()
            .starts_with("Unknown --arch")
    );
    let a = args("--arch universal-apple-darwin --version 0.3.0");
    let (result, _) = run(&web, async |ctx| download(ctx, &a, None).await).await;
    assert_eq!(
        result.unwrap_err().to_string(),
        t::not_in_release("0.3.0", MAC, LINUX)
    );
}
