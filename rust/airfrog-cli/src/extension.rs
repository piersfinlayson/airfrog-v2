// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! `airfrog extension` and `available-extension`.  Installs and updates follow
//! the Airfrog Extensions tab.  Repository images are signed files.

use std::collections::BTreeMap;
use std::io::Read;
use std::time::Duration;

use airfrog_client::{AirfrogError, Extension, ExtensionFlags, Interface, WasmState};

use crate::args::{
    AvailableExtensionListArgs, ExtensionInstallArgs, ExtensionNameArgs, ExtensionUpdateArgs,
};
use crate::format::{block, joined, verbose_line};
use crate::manifest::{
    ExtensionEntry, ExtensionImage, ExtensionsManifest, Metadata, download_file, read_file, version,
};
use crate::schema::{self, text};
use crate::select::{Session, connect};
use crate::signed::{self, Signed};
use crate::{Context, Error};

/// The number of extensions with a UI whose Tab checkbox is ticked at
/// install, as in the Airfrog UI.
const DEFAULT_TABS: usize = 3;

/// The most bytes a package entry may hold.
const MAX_ENTRY: u64 = 1024 * 1024;

/// The most bytes the package entries read may hold together.
const MAX_TOTAL: u64 = 4 * 1024 * 1024;

/// The extension image of an extension without a module.
const NO_MODULE: (u16, &str) = (0, "0.0.0");

/// How long an install waits for Airfrog to start the module, and between its
/// reads.
const START_TIMEOUT: Duration = Duration::from_secs(10);
const START_POLL: Duration = Duration::from_millis(100);

/// The model and WAMR version that choose an extension image.
struct Info {
    model: u16,
    wamr: String,
}

async fn info(s: &Session) -> Result<Info, Error> {
    let hw = s.airfrog.hw_info().await.map_err(|e| s.fail(e))?;
    let fw = s.airfrog.fw_info().await.map_err(|e| s.fail(e))?;
    Ok(Info {
        model: hw.model,
        wamr: fw.wamr_text(),
    })
}

/// An installed extension and its metadata, `None` where it can't be read.
struct Installed {
    ext: Extension,
    metadata: Option<Metadata>,
    ui: Option<String>,
}

impl Installed {
    fn version(&self) -> Option<semver::Version> {
        self.metadata.as_ref().map(version)
    }
}

async fn installed(s: &Session) -> Result<Vec<Installed>, Error> {
    let mut out = Vec::new();
    for ext in s.airfrog.extensions().await.map_err(|e| s.fail(e))? {
        let raw = match s.airfrog.extension_metadata(&ext.name).await {
            Ok(raw) => Some(raw),
            Err(_) if !s.airfrog.is_closed() => None,
            Err(e) => return Err(s.fail(e)),
        };
        let value: Option<serde_json::Value> = raw.and_then(|r| serde_json::from_slice(&r).ok());
        let ui = value
            .as_ref()
            .and_then(|v| v.get("ui"))
            .and_then(|u| u.as_str())
            .map(str::to_string);
        let metadata = value.and_then(|v| serde_json::from_value(v).ok());
        out.push(Installed { ext, metadata, ui });
    }
    Ok(out)
}

/// The extension image for this Airfrog: its model's and WAMR version's,
/// or the one of an extension without a module.
fn pick_image<'a>(images: &'a [ExtensionImage], info: &Info) -> Option<&'a ExtensionImage> {
    images
        .iter()
        .find(|i| i.model == info.model && i.wamr == info.wamr)
        .or_else(|| {
            images
                .iter()
                .find(|i| i.model == NO_MODULE.0 && i.wamr == NO_MODULE.1)
        })
}

/// The highest version with an image for this Airfrog.
fn latest<'a>(
    entry: &'a ExtensionEntry,
    info: &Info,
) -> Option<(&'a Metadata, &'a ExtensionImage)> {
    entry
        .versions
        .iter()
        .find_map(|v| pick_image(&v.images, info).map(|i| (&v.metadata, i)))
}

/// The version `wanted` with its image for this Airfrog.
fn find_version<'a>(
    entry: &'a ExtensionEntry,
    wanted: &semver::Version,
    info: &Info,
) -> Option<(&'a Metadata, &'a ExtensionImage)> {
    entry
        .versions
        .iter()
        .find(|v| version(&v.metadata) == *wanted)
        .and_then(|v| pick_image(&v.images, info).map(|i| (&v.metadata, i)))
}

/// Whether `url` is http on 127.0.0.1 or localhost.
fn is_local(url: &str) -> bool {
    url::Url::parse(url).is_ok_and(|u| {
        u.scheme() == "http" && matches!(u.host_str(), Some("127.0.0.1" | "localhost"))
    })
}

/// Whether an extension UI at `ui` is one the Airfrog UI loads: https, or
/// local http where `local`.
fn has_ui(ui: Option<&str>, local: bool) -> bool {
    ui.is_some_and(|ui| {
        url::Url::parse(ui).is_ok_and(|u| u.scheme() == "https") || (local && is_local(ui))
    })
}

/// An extension image's name, model, WAMR version and metadata.
fn image_header(image: &[u8]) -> Option<(String, u16, String, Vec<u8>)> {
    let h = airfrog_client::ExtensionImage::parse(image)?;
    Some((
        h.name.clone(),
        h.model,
        h.wamr_text(),
        h.metadata(image).to_vec(),
    ))
}

/// Checks a downloaded extension image's header against `name` and the
/// image's entry.
fn check_image(data: &[u8], name: &str, image: &ExtensionImage) -> Result<(), Error> {
    match image_header(data) {
        Some((n, model, wamr, _)) if n == name && model == image.model && wamr == image.wamr => {
            Ok(())
        }
        _ => Err(Error::message(text::extension::invalid(name))),
    }
}

/// Installs `image` with its signature where Airfrog has its key, otherwise
/// unsigned.  `installed` is the list before the install.  An unsigned
/// extension's UI can be at a local address.
async fn install(
    s: &Session,
    installed: &[Installed],
    image: &Signed,
    ui: Option<&str>,
    name: &str,
    local: bool,
) -> Result<(), Error> {
    let existing = installed.iter().any(|x| x.ext.name == name);
    let with_ui = installed
        .iter()
        .filter(|x| has_ui(x.ui.as_deref(), local || x.ext.unsigned))
        .count();
    let signature = image.signature_for(&s.airfrog);
    let flags = ExtensionFlags {
        tab: !existing && has_ui(ui, local || signature.is_none()) && with_ui < DEFAULT_TABS,
    };
    s.airfrog
        .install_extension(&image.image, flags, signature)
        .await
        .map_err(|e| match e {
            AirfrogError::ExtensionUnsupported => {
                Error::message(text::extension::unsupported(name))
            }
            AirfrogError::NotPermitted => Error::message(text::extension::UNSIGNED_NOT_PERMITTED),
            AirfrogError::NoSpace => Error::message(text::extension::NO_SPACE),
            e => s.fail(e),
        })
}

/// The extensions manifest and whether it is on a local address.
async fn repository(ctx: &Context<'_>) -> Result<(ExtensionsManifest, bool), Error> {
    let airfrog = ctx.manifests.airfrog().await?;
    let manifest = ctx.manifests.extensions().await?;
    Ok((manifest, is_local(&airfrog.extensions_manifest.url)))
}

fn state_text(ext: &Extension) -> &'static str {
    match ext.wasm_state {
        WasmState::NoModule => text::extension::UI_ONLY,
        WasmState::Running => text::extension::RUNNING,
        _ => text::extension::STOPPED,
    }
}

pub(crate) async fn cmd_list(ctx: &mut Context<'_>) -> Result<(), Error> {
    let s = connect(ctx).await?;
    let list = installed(&s).await?;
    if list.is_empty() {
        ctx.console.line(text::extension::NONE_INSTALLED);
        return Ok(());
    }
    let info = info(&s).await?;
    // Only an extension that isn't unsigned has a note from the repository.
    let repo = if list.iter().all(|x| x.ext.unsigned) {
        Ok(ExtensionsManifest {
            extensions: BTreeMap::new(),
        })
    } else {
        ctx.manifests.extensions().await
    };
    for x in &list {
        let note = if x.ext.unsigned {
            text::extension::UNSIGNED.to_string()
        } else {
            match repo
                .as_ref()
                .ok()
                .and_then(|r| r.extensions.get(&x.ext.name))
            {
                Some(entry) if entry.depublished => text::extension::DEPUBLISHED.to_string(),
                Some(entry) => {
                    let newest = latest(entry, &info)
                        .map(|l| l.0)
                        .unwrap_or(&entry.versions[0].metadata);
                    let installed = x.metadata.as_ref().map(|m| m.version.as_str());
                    if installed == Some(newest.version.as_str()) {
                        String::new()
                    } else {
                        text::extension::latest(&newest.version)
                    }
                }
                None => String::new(),
            }
        };
        let version = x
            .metadata
            .as_ref()
            .map(|m| m.version.clone())
            .unwrap_or_else(|| text::wifi::NONE.to_string());
        ctx.console.line(&text::extension::line(
            &x.ext.name,
            &version,
            &note,
            state_text(&x.ext),
        ));
    }
    if let Err(e) = repo {
        let reason = match e {
            Error::Download { reason, .. } => reason,
            e => e.to_string(),
        };
        ctx.console.line(&text::extension::list_not_loaded(&reason));
    }
    Ok(())
}

pub(crate) async fn cmd_install(
    ctx: &mut Context<'_>,
    args: &ExtensionInstallArgs,
) -> Result<(), Error> {
    let s = connect(ctx).await?;
    let list = installed(&s).await?;
    let info = info(&s).await?;
    if let Some(path) = &args.file {
        let file = path.display().to_string();
        let (metadata, ui, image) = read_extension_file(read_file(path)?, &info, &file)?;
        // As the Airfrog UI does, an unsigned image fails before anything is
        // sent where Airfrog allows it only over serial or the recovery
        // button's access point.
        let allowed = matches!(
            s.airfrog.interface(),
            Interface::Serial | Interface::ApButton
        );
        if image.signature_for(&s.airfrog).is_none() && !allowed {
            return Err(Error::message(text::extension::UNSIGNED_NOT_PERMITTED));
        }
        let existing = list.iter().any(|x| x.ext.name == metadata.name);
        progress(ctx, existing, &metadata);
        install(&s, &list, &image, ui.as_deref(), &metadata.name, false).await?;
        done(ctx, &s, existing, &metadata).await;
        return Ok(());
    }
    let name = args.extension.as_deref().unwrap_or_default();
    if list.iter().any(|x| x.ext.name == name) {
        return Err(Error::message(text::extension::already_installed(name)));
    }
    let (repo, local) = repository(ctx).await?;
    let entry = repo
        .extensions
        .get(name)
        .filter(|e| !e.depublished)
        .ok_or_else(|| Error::message(text::extension::not_found(name)))?;
    let (metadata, image) =
        latest(entry, &info).ok_or_else(|| Error::message(text::extension::unsupported(name)))?;
    from_repository(ctx, &s, &list, metadata, image, local, false).await
}

/// Downloads `image` and installs it.  `existing` where it updates or
/// reinstalls an installed extension.
async fn from_repository(
    ctx: &mut Context<'_>,
    s: &Session,
    list: &[Installed],
    metadata: &Metadata,
    image: &ExtensionImage,
    local: bool,
    existing: bool,
) -> Result<(), Error> {
    progress(ctx, existing, metadata);
    let file = download_file(&image.file).await?;
    let data = signed::extension(file)
        .ok_or_else(|| Error::message(text::extension::invalid(&metadata.name)))?;
    check_image(&data.image, &metadata.name, image)?;
    let ui = image_header(&data.image)
        .and_then(|h| serde_json::from_slice::<serde_json::Value>(&h.3).ok())
        .and_then(|v| v.get("ui").and_then(|u| u.as_str()).map(str::to_string));
    install(s, list, &data, ui.as_deref(), &metadata.name, local).await?;
    done(ctx, s, existing, metadata).await;
    Ok(())
}

fn progress(ctx: &mut Context<'_>, existing: bool, m: &Metadata) {
    ctx.console.line(&if existing {
        text::extension::updating(&m.name, &m.version)
    } else {
        text::extension::installing(&m.name, &m.version)
    });
}

/// The warning for the installed extension `name` where its module doesn't
/// have the memory to run, as the Airfrog UI displays it.  `None` otherwise,
/// and where the extensions can't be read, as the install has succeeded.
async fn no_memory(s: &Session, m: &Metadata) -> Option<String> {
    let end = tokio::time::Instant::now() + START_TIMEOUT;
    let reason = loop {
        let list = s.airfrog.extensions().await.ok()?;
        let ext = list.into_iter().find(|x| x.name == m.name)?;
        let pending = ext.wasm_state == WasmState::NotStarted && ext.wasm_reason == 0;
        if !pending || tokio::time::Instant::now() >= end {
            if ext.wasm_state == WasmState::Running {
                return None;
            }
            break ext.wasm_reason;
        }
        tokio::time::sleep(START_POLL).await;
    };
    if reason != schema::WASM_REASON_NOT_ENOUGH_MEMORY {
        return None;
    }
    let warning =
        text::extension::not_enough_memory(&m.display_name, &text::inspect::version(&m.version));
    let running: Vec<String> = installed(s)
        .await
        .ok()?
        .into_iter()
        .filter(|x| x.ext.name != m.name && x.ext.wasm_state == WasmState::Running)
        .map(|x| x.metadata.map_or(x.ext.name, |m| m.display_name))
        .collect();
    let others = match running.split_last() {
        None => return Some(warning),
        Some((last, [])) => last.clone(),
        Some((last, rest)) => text::extension::or(&joined(rest), last),
    };
    Some(format!(
        "{warning} {}",
        text::extension::remove_then_restart(&others)
    ))
}

async fn done(ctx: &mut Context<'_>, s: &Session, existing: bool, m: &Metadata) {
    if let Some(warning) = no_memory(s, m).await {
        ctx.console.line(&warning);
        return;
    }
    let line = if existing {
        text::extension::updated(&m.name, &m.version)
    } else {
        text::extension::installed(&m.name, &m.version)
    };
    verbose_line(ctx, &line);
}

/// The start of a zip file, and so of an extension package.
const ZIP_MAGIC: &[u8] = b"PK\x03\x04";

/// Reads `--file`, `file`: an extension package, which is never signed, or
/// an extension image file, signed or not.  Returns the stored metadata,
/// its UI address and the image.
fn read_extension_file(
    bytes: Vec<u8>,
    info: &Info,
    file: &str,
) -> Result<(Metadata, Option<String>, Signed), Error> {
    if bytes.starts_with(ZIP_MAGIC) {
        let (metadata, ui, image) = read_package(&bytes, info, file)?;
        let image = Signed {
            image,
            signature: None,
        };
        return Ok((metadata, ui, image));
    }
    let invalid = || Error::message(text::extension::invalid_file(file));
    let image = signed::extension(bytes).ok_or_else(invalid)?;
    let (_, model, wamr, raw) = image_header(&image.image).ok_or_else(invalid)?;
    let chosen = ExtensionImage {
        model,
        wamr,
        file: crate::manifest::File {
            url: String::new(),
            size: image.image.len(),
            sha256: String::new(),
        },
    };
    let value: serde_json::Value = serde_json::from_slice(&raw).map_err(|_| invalid())?;
    let metadata: Metadata = serde_json::from_value(value.clone()).map_err(|_| invalid())?;
    if pick_image(std::slice::from_ref(&chosen), info).is_none() {
        return Err(Error::message(text::extension::unsupported(&metadata.name)));
    }
    let ui = value.get("ui").and_then(|u| u.as_str()).map(str::to_string);
    Ok((metadata, ui, image))
}

/// Reads an extension package, `NAME-VERSION.afx`: a zip with
/// `extension-meta.json` and an extension image for each model in
/// `images/`, read from `file`.  Returns the metadata of the image for this
/// Airfrog, its UI address and the image.
fn read_package(
    bytes: &[u8],
    info: &Info,
    file: &str,
) -> Result<(Metadata, Option<String>, Vec<u8>), Error> {
    let invalid = || Error::message(text::extension::invalid_file(file));
    let mut zip = zip::ZipArchive::new(std::io::Cursor::new(bytes)).map_err(|_| invalid())?;
    let mut files = BTreeMap::new();
    let mut total = 0;
    for i in 0..zip.len() {
        let mut entry = zip.by_index(i).map_err(|_| invalid())?;
        let path = entry.name().map_err(|_| invalid())?.into_owned();
        let wanted = path == "extension-meta.json"
            || path
                .strip_prefix("images/")
                .is_some_and(|f| !f.is_empty() && !f.contains('/'));
        if !wanted {
            continue;
        }
        // The size the zip declares isn't checked against the data, so the
        // limits apply to the bytes read.
        let mut data = Vec::new();
        entry
            .by_ref()
            .take(MAX_ENTRY + 1)
            .read_to_end(&mut data)
            .map_err(|_| invalid())?;
        total += data.len() as u64;
        if data.len() as u64 > MAX_ENTRY || total > MAX_TOTAL {
            return Err(invalid());
        }
        files.insert(path, data);
    }
    let metadata: Metadata = files
        .get("extension-meta.json")
        .and_then(|m| serde_json::from_slice(m).ok())
        .ok_or_else(invalid)?;
    let images: Vec<(ExtensionImage, &Vec<u8>)> = files
        .iter()
        .filter(|(p, _)| p.starts_with("images/"))
        .filter_map(|(_, data)| {
            let (name, model, wamr, _) = image_header(data)?;
            (name == metadata.name).then(|| {
                let file = crate::manifest::File {
                    url: String::new(),
                    size: data.len(),
                    sha256: String::new(),
                };
                (ExtensionImage { model, wamr, file }, data)
            })
        })
        .collect();
    if images.is_empty() {
        return Err(invalid());
    }
    let choices: Vec<ExtensionImage> = images.iter().map(|(i, _)| i.clone()).collect();
    let chosen = pick_image(&choices, info)
        .ok_or_else(|| Error::message(text::extension::unsupported(&metadata.name)))?;
    let data = images
        .iter()
        .find(|(i, _)| i.model == chosen.model && i.wamr == chosen.wamr)
        .map(|(_, d)| (*d).clone())
        .ok_or_else(invalid)?;
    let (_, _, _, raw) = image_header(&data).ok_or_else(invalid)?;
    let value: serde_json::Value = serde_json::from_slice(&raw).map_err(|_| invalid())?;
    let stored: Metadata = serde_json::from_value(value.clone()).map_err(|_| invalid())?;
    if stored.name != metadata.name {
        return Err(invalid());
    }
    let ui = value.get("ui").and_then(|u| u.as_str()).map(str::to_string);
    Ok((stored, ui, data))
}

pub(crate) async fn cmd_update(
    ctx: &mut Context<'_>,
    args: &ExtensionUpdateArgs,
) -> Result<(), Error> {
    let s = connect(ctx).await?;
    let list = installed(&s).await?;
    let names: Vec<String> = match &args.extension {
        Some(name) => {
            if !list.iter().any(|x| x.ext.name == *name) {
                return Err(Error::message(text::extension::not_installed(name)));
            }
            vec![name.clone()]
        }
        None => list.iter().map(|x| x.ext.name.clone()).collect(),
    };
    let info = info(&s).await?;
    // Read once, at the first extension that isn't unsigned.
    let mut repo = None;
    for name in names {
        let x = list.iter().find(|x| x.ext.name == name).expect("installed");
        if x.ext.unsigned {
            ctx.console.line(&text::extension::is_unsigned(&name));
            continue;
        }
        if repo.is_none() {
            repo = Some(repository(ctx).await?);
        }
        let (repo, local) = repo.as_ref().expect("read above");
        let local = *local;
        let Some(entry) = repo.extensions.get(&name) else {
            ctx.console.line(&text::extension::not_found(&name));
            continue;
        };
        if entry.depublished {
            ctx.console.line(&text::extension::is_depublished(&name));
            continue;
        }
        let stopped = matches!(x.ext.wasm_state, WasmState::Stopped | WasmState::NotStarted);
        let newest = latest(entry, &info);
        // As in the Extensions tab, an extension whose installed version
        // can't be read isn't updated.
        let newer = newest.filter(|(m, _)| x.version().is_some_and(|v| version(m) > v));
        let chosen = match newer {
            Some(chosen) => Some(chosen),
            // A module built for another WAMR version is installed again.
            None if x.ext.other_wamr && stopped => {
                x.version().and_then(|v| find_version(entry, &v, &info))
            }
            None => None,
        };
        match chosen {
            Some((metadata, image)) => {
                from_repository(ctx, &s, &list, metadata, image, local, true).await?
            }
            None => ctx.console.line(&text::extension::up_to_date(&name)),
        }
    }
    Ok(())
}

pub(crate) async fn cmd_remove(
    ctx: &mut Context<'_>,
    args: &ExtensionNameArgs,
) -> Result<(), Error> {
    let s = connect(ctx).await?;
    let name = &args.extension;
    let list = s.airfrog.extensions().await.map_err(|e| s.fail(e))?;
    if !list.iter().any(|x| x.name == *name) {
        return Err(Error::message(text::extension::not_installed(name)));
    }
    s.airfrog
        .remove_extension(name)
        .await
        .map_err(|e| s.fail(e))?;
    verbose_line(ctx, &text::extension::removed(name));
    Ok(())
}

/// A target firmware name from extension metadata, as the Airfrog UI
/// displays it.
fn firmware_text(name: &str) -> &str {
    schema::FIRMWARE
        .iter()
        .find(|f| f.0 == name)
        .map(|f| f.2)
        .unwrap_or(name)
}

pub(crate) async fn cmd_available(
    ctx: &mut Context<'_>,
    args: &AvailableExtensionListArgs,
) -> Result<(), Error> {
    let s = connect(ctx).await?;
    let list = s.airfrog.extensions().await.map_err(|e| s.fail(e))?;
    let info = info(&s).await?;
    // As target(), but a failed request over serial is an error.
    let target = s
        .airfrog
        .wait_for_target(Duration::ZERO, |_| true)
        .await
        .map_err(|e| s.fail(e))?
        .unwrap_or_default();
    let found = if target.identified() {
        target.firmware.0
    } else {
        0
    };
    let (repo, _) = repository(ctx).await?;
    let filter = args.filter.as_ref().map(|f| f.to_lowercase());
    let mut shown = Vec::new();
    for (name, entry) in &repo.extensions {
        if entry.depublished || list.iter().any(|x| x.name == *name) {
            continue;
        }
        let m = latest(entry, &info)
            .map(|l| l.0)
            .unwrap_or(&entry.versions[0].metadata);
        let for_this = m.firmware.iter().any(|f| {
            schema::FIRMWARE
                .iter()
                .any(|k| k.0 == f && k.1 == found && found != 0)
        });
        if !(m.firmware.is_empty() || for_this || args.all) {
            continue;
        }
        if let Some(q) = &filter
            && ![name, &m.display_name, &m.description, &m.author]
                .iter()
                .any(|t| t.to_lowercase().contains(q))
        {
            continue;
        }
        shown.push((name, m));
    }
    if shown.is_empty() {
        ctx.console.line(text::extension::NONE_AVAILABLE);
        return Ok(());
    }
    for (name, m) in shown {
        let firmware: Vec<&str> = m.firmware.iter().map(|f| firmware_text(f)).collect();
        let (label, row, list) = match firmware.as_slice() {
            [] => (
                text::extension::TARGETS_ROW,
                text::extension::targets(text::extension::ALL_TARGETS),
                text::extension::ALL_TARGETS.to_string(),
            ),
            [one] => (
                text::extension::TARGET_ROW,
                text::extension::target(one),
                one.to_string(),
            ),
            many => (
                text::extension::TARGETS_ROW,
                text::extension::targets(&joined(many)),
                joined(many),
            ),
        };
        if ctx.verbose {
            block(
                ctx.console,
                &text::extension::available_title(name, &m.version),
                &[
                    (label, list),
                    (text::extension::DESCRIPTION_ROW, m.description.clone()),
                    (text::extension::AUTHOR_ROW, m.author.clone()),
                ],
            );
        } else {
            ctx.console
                .line(&text::extension::available(name, &m.version, &row));
        }
    }
    Ok(())
}
