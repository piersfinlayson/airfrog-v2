// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! `airfrog self`, which only the `airfrog` binary has.  Neither command
//! installs anything.

use std::path::{Path, PathBuf};

use clap::{Args, Subcommand};
use semver::Version;

use crate::args::parse_version;
use crate::manifest::{CliFile, CliManifest, CliRelease, download_file, file_name};
use crate::monitor::not_written;
use crate::schema::CLI_TARGETS;
use crate::schema::text::self_cmd as t;
use crate::{Context, Error};

/// `--arch`'s value for every architecture.
const ARCH_ALL: &str = "all";

#[derive(Debug, Args)]
pub struct SelfArgs {
    #[command(subcommand)]
    pub command: SelfCommand,
}

#[derive(Debug, Subcommand)]
pub enum SelfCommand {
    /// Check whether a newer Airfrog CLI has been released
    ///
    /// Compares this build with the latest release for this architecture.
    Check(SelfCheckArgs),

    /// Download an Airfrog CLI release
    ///
    /// The file is saved, not installed. The install step is displayed.
    Download(SelfDownloadArgs),
}

#[derive(Debug, Args)]
pub struct SelfCheckArgs {}

#[derive(Debug, Args)]
pub struct SelfDownloadArgs {
    /// CLI version to download, for example 0.3.0. The latest release by
    /// default.
    #[arg(long, value_name = "VERSION", value_parser = parse_version)]
    pub version: Option<String>,

    /// Architecture to download for, as a Rust target, or all. This machine's
    /// by default. The macOS one is universal-apple-darwin. all conflicts with
    /// --output.
    #[arg(long, value_name = "ARCH")]
    pub arch: Option<String>,

    /// Output file. The published file name in this directory by default.
    /// Conflicts with --path.
    #[arg(
        long,
        short,
        visible_alias = "out",
        value_name = "FILE",
        conflicts_with = "path"
    )]
    pub output: Option<PathBuf>,

    /// Output directory, with the published file name. Conflicts with
    /// --output.
    #[arg(long, value_name = "DIR")]
    pub path: Option<PathBuf>,

    /// Overwrites an existing file.
    #[arg(long, short)]
    pub force: bool,
}

/// Runs `command`.  `current` is the version of the binary.
pub async fn run(command: &SelfCommand, ctx: &mut Context<'_>, current: &str) -> Result<(), Error> {
    match command {
        SelfCommand::Check(_) => check(ctx, current, current_arch()).await,
        SelfCommand::Download(args) => download(ctx, args, current_arch()).await,
    }
}

/// The Rust target the CLI manifest lists for the machine this binary was
/// built for.
pub(crate) fn current_arch() -> Option<&'static str> {
    CLI_TARGETS
        .iter()
        .find(|t| t.0 == std::env::consts::OS && (t.1.is_empty() || t.1 == std::env::consts::ARCH))
        .map(|t| t.2)
}

/// Every architecture in `latest`.
fn arches(manifest: &CliManifest) -> String {
    let arches: Vec<&str> = manifest.latest.keys().map(String::as_str).collect();
    arches.join(", ")
}

fn require_arch<'a>(manifest: &CliManifest, arch: Option<&'a str>) -> Result<&'a str, Error> {
    arch.ok_or_else(|| {
        let platform = format!("{}/{}", std::env::consts::OS, std::env::consts::ARCH);
        Error::message(t::unsupported_platform(&platform, &arches(manifest)))
    })
}

fn version(text: &str) -> Result<Version, Error> {
    Version::parse(text).map_err(|e| Error::message(t::invalid_version(text, &e.to_string())))
}

/// `arch`'s latest version.
fn latest<'m>(manifest: &'m CliManifest, arch: &str) -> Result<&'m str, Error> {
    manifest
        .latest
        .get(arch)
        .map(String::as_str)
        .ok_or_else(|| Error::message(t::unknown_arch(arch, &arches(manifest))))
}

pub(crate) async fn check(
    ctx: &mut Context<'_>,
    current: &str,
    arch: Option<&str>,
) -> Result<(), Error> {
    let manifest = ctx.manifests.cli().await?;
    let arch = require_arch(&manifest, arch)?;
    if ctx.verbose {
        ctx.console.line(&t::manifest(&manifest.url));
        ctx.console.line(&t::arch(arch));
    }
    let newest = version(latest(&manifest, arch)?)?;
    ctx.console.line(&t::current(current));
    match newest.cmp(&version(current)?) {
        std::cmp::Ordering::Equal => ctx.console.line(t::UP_TO_DATE),
        std::cmp::Ordering::Greater => {
            ctx.console.line(&t::available(&newest.to_string()));
        }
        std::cmp::Ordering::Less => ctx.console.line(&t::ahead(&newest.to_string())),
    }
    Ok(())
}

pub(crate) async fn download(
    ctx: &mut Context<'_>,
    args: &SelfDownloadArgs,
    current: Option<&str>,
) -> Result<(), Error> {
    let manifest = ctx.manifests.cli().await?;
    let all = args.arch.as_deref() == Some(ARCH_ALL);
    if all && args.output.is_some() {
        return Err(Error::message(t::ALL_WITH_OUTPUT));
    }
    let arch = match args.arch.as_deref() {
        _ if all => None,
        Some(arch) => Some(arch),
        None => Some(require_arch(&manifest, current)?),
    };
    let release = resolve(&manifest, args.version.as_deref(), arch)?;
    let files: Vec<&CliFile> = match arch {
        Some(arch) => vec![file(&manifest, release, arch)?],
        None => release.platforms.iter().collect(),
    };
    // Every output is checked before anything is downloaded.
    let outputs: Vec<PathBuf> = files.iter().map(|f| output(args, f)).collect();
    for out in &outputs {
        check_output(out, args.force)?;
    }
    for (file, out) in files.iter().zip(&outputs) {
        ctx.console.line(&if ctx.verbose {
            t::downloading_url(&file.file.url)
        } else {
            t::downloading(&release.version, &file.target)
        });
        let data = download_file(&file.file).await?;
        std::fs::write(out, &data).map_err(|e| not_written(out, &e))?;
        let path = out.display().to_string();
        ctx.console.line(&if ctx.verbose {
            t::written(data.len(), &path)
        } else {
            t::downloaded(&path)
        });
        if current == Some(file.target.as_str())
            && let Some(hint) = install_hint(file, out)
        {
            ctx.console.line(&hint);
        }
    }
    Ok(())
}

/// The release `version`, or the latest for `arch`, or for any architecture.
fn resolve<'m>(
    manifest: &'m CliManifest,
    wanted: Option<&str>,
    arch: Option<&str>,
) -> Result<&'m CliRelease, Error> {
    let wanted = match (wanted, arch) {
        (Some(version), _) => version,
        (None, Some(arch)) => latest(manifest, arch)?,
        (None, None) => manifest
            .latest
            .values()
            .max_by_key(|v| Version::parse(v).ok())
            .ok_or_else(|| Error::message(t::NO_RELEASE))?,
    };
    manifest
        .releases
        .iter()
        .find(|r| r.version == wanted)
        .ok_or_else(|| {
            let versions: Vec<&str> = manifest
                .releases
                .iter()
                .map(|r| r.version.as_str())
                .collect();
            Error::message(t::version_not_found(wanted, &versions.join(", ")))
        })
}

/// `release`'s file for `arch`.
fn file<'m>(
    manifest: &CliManifest,
    release: &'m CliRelease,
    arch: &str,
) -> Result<&'m CliFile, Error> {
    if let Some(file) = release.platforms.iter().find(|f| f.target == arch) {
        return Ok(file);
    }
    let published = manifest
        .releases
        .iter()
        .any(|r| r.platforms.iter().any(|f| f.target == arch));
    if !published {
        return Err(Error::message(t::unknown_arch(arch, &arches(manifest))));
    }
    let mut built: Vec<&str> = release
        .platforms
        .iter()
        .map(|f| f.target.as_str())
        .collect();
    built.sort_unstable();
    Err(Error::message(t::not_in_release(
        &release.version,
        arch,
        &built.join(", "),
    )))
}

/// Where `file` is written.
fn output(args: &SelfDownloadArgs, file: &CliFile) -> PathBuf {
    let name = file_name(&file.file.url);
    match (&args.output, &args.path) {
        (Some(output), _) => output.clone(),
        (None, Some(path)) => path.join(name),
        (None, None) => PathBuf::from(name),
    }
}

/// Fails where `out` can't be written: its directory doesn't exist, or it
/// exists without `force`.
fn check_output(out: &Path, force: bool) -> Result<(), Error> {
    if let Some(parent) = out.parent()
        && !parent.as_os_str().is_empty()
        && !parent.is_dir()
    {
        return Err(Error::message(t::no_directory(
            &parent.display().to_string(),
        )));
    }
    if out.exists() && !force {
        return Err(Error::message(t::exists(&out.display().to_string())));
    }
    Ok(())
}

/// How to install the file `out`, where this machine can run it.
fn install_hint(file: &CliFile, out: &Path) -> Option<String> {
    let name = file_name(&file.file.url);
    let out = out.display().to_string();
    if name.ends_with(".deb") {
        Some(t::install_deb(&out))
    } else if name.ends_with(".zip") {
        Some(t::install_zip(&out))
    } else {
        None
    }
}
