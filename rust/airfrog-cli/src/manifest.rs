// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! The manifests: the Airfrog manifest at its fixed address, signed with a
//! release key, which contains the addresses of the others and optionally
//! their keys.  A signed manifest has a minisign signature file,
//! `NAME.minisig`.

use std::collections::BTreeMap;
use std::time::Duration;

use airfrog_client::Airfrog;
use ed25519_dalek::{Signature, VerifyingKey};
use serde::Deserialize;
use sha2::{Digest, Sha256};

use crate::Error;
use crate::schema::{self, text};

/// The Airfrog manifest's address and the release keys. Airfrog's firmware
/// must have the same address and at least one of the keys.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ManifestSource {
    /// The Airfrog manifest's address.
    pub url: String,
    /// The release keys, Ed25519 public keys.  The Airfrog manifest is signed
    /// with one of them.
    pub keys: Vec<[u8; 32]>,
}

impl Default for ManifestSource {
    /// airfrog-site's `commissioning/release-keys.js`, or the
    /// `AIRFROG_MANIFEST` and `AIRFROG_KEYS` environment variables at build
    /// time.
    fn default() -> Self {
        let keys = match option_env!("AIRFROG_KEYS") {
            Some(keys) => keys.to_string(),
            None => schema::RELEASE_KEYS.join(","),
        };
        Self {
            url: option_env!("AIRFROG_MANIFEST")
                .unwrap_or(schema::AIRFROG_MANIFEST)
                .to_string(),
            keys: crate::keys::parse_keys(&keys).expect("build.rs checks AIRFROG_KEYS"),
        }
    }
}

/// A file a manifest lists.
#[derive(Debug, Clone, Deserialize, PartialEq, Eq)]
pub(crate) struct File {
    pub url: String,
    pub size: usize,
    pub sha256: String,
}

/// Another manifest's address and the key it is signed with.  A manifest
/// without a key is unsigned and must be at an https address.
#[derive(Debug, Clone, Deserialize)]
pub(crate) struct ManifestRef {
    pub url: String,
    /// The key's 32 bytes in hex.
    pub key: Option<String>,
}

#[derive(Debug, Deserialize)]
pub(crate) struct AirfrogManifest {
    pub firmware_manifest: ManifestRef,
    pub support_firmware_manifest: ManifestRef,
    pub cli_manifest: ManifestRef,
    pub extensions_manifest: ManifestRef,
}

/// A file a manifest lists and the flash offset it is written at.
#[derive(Debug, Clone, Deserialize, PartialEq, Eq)]
pub(crate) struct FlashFile {
    pub offset: u32,
    #[serde(flatten)]
    pub file: File,
}

/// A firmware release.  Only Airfrog firmware has `setup`, `flash_size` and
/// `files`.
#[derive(Debug, Clone, Deserialize)]
pub(crate) struct Release {
    pub version: String,
    pub image: File,
    #[serde(default)]
    commit: String,
    notes: Option<String>,
    setup: Option<File>,
    flash_size: Option<u32>,
    files: Option<Vec<FlashFile>>,
}

/// The files `commission` writes.
pub(crate) struct Factory {
    pub flash_size: u32,
    pub files: Vec<FlashFile>,
}

const SECTOR: u32 = 4096;

impl File {
    fn valid(&self) -> bool {
        (self.url.starts_with("https://") || self.url.starts_with("http://"))
            && self.size > 0
            && self.sha256.len() == 64
            && lower_hex(&self.sha256)
    }
}

fn lower_hex(s: &str) -> bool {
    s.bytes().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f'))
}

/// Whether `s` is MAJOR.MINOR.PATCH without leading zeros.
fn plain_version(s: &str) -> bool {
    semver::Version::parse(s).is_ok_and(|v| v.pre.is_empty() && v.build.is_empty())
}

impl Release {
    /// The factory files in address order, or `None` for a release that
    /// `checkRelease()` in airfrog-site's `js/setup/releases.js` fails.
    pub fn factory(&self) -> Option<Factory> {
        let flash_size = self.flash_size?;
        let mut files = self.files.clone()?;
        files.sort_by_key(|f| f.offset);
        let commit = (4..=40).contains(&self.commit.len()) && lower_hex(&self.commit);
        let notes = self
            .notes
            .as_deref()
            .is_none_or(|n| n.starts_with("https://"));
        let setup = self.setup.as_ref().is_some_and(File::valid);
        let end = |f: &FlashFile| f.offset as usize + f.file.size;
        let placed = files
            .iter()
            .all(|f| f.file.valid() && f.offset % SECTOR == 0 && end(f) <= flash_size as usize)
            && files.windows(2).all(|w| end(&w[0]) <= w[1].offset as usize);
        // The update image is the factory files' app, at its own URL.
        let image = self.image.valid()
            && files
                .iter()
                .any(|f| f.file.size == self.image.size && f.file.sha256 == self.image.sha256);
        (plain_version(&self.version) && commit && notes && setup && placed && image)
            .then_some(Factory { flash_size, files })
    }
}

/// The firmware manifest, or the support firmware manifest.
#[derive(Debug, Deserialize)]
pub(crate) struct FirmwareManifest {
    /// Where the manifest was read from.
    #[serde(skip)]
    pub url: String,
    /// Each firmware's releases by its key, highest version first.
    pub firmware: BTreeMap<String, Vec<Release>>,
    /// Each firmware's latest version.
    #[serde(default)]
    latest: BTreeMap<String, String>,
}

/// The firmware manifest's key of a model's Airfrog firmware, for example
/// `airfrog-mini`.
pub(crate) fn airfrog_firmware(model: &str) -> String {
    format!("{}-{model}", schema::PROJECT)
}

impl FirmwareManifest {
    /// The release `version` of `firmware`, or its latest.  `None` where the
    /// manifest doesn't have it.
    pub fn release(&self, firmware: &str, version: Option<&str>) -> Option<&Release> {
        let releases = self.firmware.get(firmware)?;
        let version = match version {
            Some(v) => v,
            None => self.latest.get(firmware)?,
        };
        releases.iter().find(|r| r.version == version)
    }

    /// Whether `firmware` has a release.
    pub fn has(&self, firmware: &str) -> bool {
        self.firmware.get(firmware).is_some_and(|r| !r.is_empty())
    }

    /// Whether `image` is an Airfrog firmware release's files merged into one
    /// image, which the signature covers.
    pub fn contains_factory(&self, image: &[u8]) -> bool {
        let prefix = airfrog_firmware("");
        self.firmware
            .iter()
            .filter(|(key, _)| key.starts_with(&prefix))
            .flat_map(|(_, releases)| releases)
            .filter_map(Release::factory)
            .any(|f| is_factory(image, &f.files))
    }
}

/// The Airfrog CLI's releases.
#[derive(Debug, Deserialize)]
pub(crate) struct CliManifest {
    /// Where the manifest was read from.
    #[serde(skip)]
    pub url: String,
    /// Each architecture's latest version.
    pub latest: BTreeMap<String, String>,
    pub releases: Vec<CliRelease>,
}

#[derive(Debug, Clone, Deserialize)]
pub(crate) struct CliRelease {
    pub version: String,
    pub platforms: Vec<CliFile>,
}

/// A release's file for one architecture, a Rust target.
#[derive(Debug, Clone, Deserialize)]
pub(crate) struct CliFile {
    pub target: String,
    #[serde(flatten)]
    pub file: File,
}

/// Whether `image` is `files` at their offsets and otherwise erased.
fn is_factory(image: &[u8], files: &[FlashFile]) -> bool {
    let mut at = 0;
    for f in files {
        let start = f.offset as usize;
        let end = start + f.file.size;
        let (Some(gap), Some(data)) = (image.get(at..start), image.get(start..end)) else {
            return false;
        };
        if gap.iter().any(|&b| b != 0xFF) || hex::encode(Sha256::digest(data)) != f.file.sha256 {
            return false;
        }
        at = end;
    }
    image[at..].iter().all(|&b| b == 0xFF)
}

/// An extension image in the extensions manifest.
#[derive(Debug, Clone, Deserialize)]
pub(crate) struct ExtensionImage {
    pub model: u16,
    pub wamr: String,
    #[serde(flatten)]
    pub file: File,
}

/// Extension metadata, the fields the CLI uses.
#[derive(Debug, Clone, Deserialize)]
pub(crate) struct Metadata {
    pub name: String,
    #[serde(default)]
    pub display_name: String,
    pub version: String,
    #[serde(default)]
    pub description: String,
    #[serde(default)]
    pub author: String,
    #[serde(default)]
    pub firmware: Vec<String>,
}

#[derive(Debug, Clone, Deserialize)]
pub(crate) struct ExtensionVersion {
    pub metadata: Metadata,
    pub images: Vec<ExtensionImage>,
}

#[derive(Debug, Clone, Deserialize)]
pub(crate) struct ExtensionEntry {
    pub depublished: bool,
    pub versions: Vec<ExtensionVersion>,
}

#[derive(Debug, Deserialize)]
pub(crate) struct ExtensionsManifest {
    pub extensions: BTreeMap<String, ExtensionEntry>,
}

/// The limit on receiving nothing from a download.
const DOWNLOAD_TIMEOUT: Duration = Duration::from_millis(schema::DOWNLOAD_TIMEOUT_MS);

/// The largest manifest, the largest the signing server signs.
const MANIFEST_MAX: usize = 1024 * 1024;

/// The largest minisign signature file.
const MINISIG_MAX: usize = 4096;

/// A download, read up to one byte past the largest size expected.
pub(crate) struct Downloaded {
    /// The bytes read: all of them, or the first `max` + 1.
    pub data: Vec<u8>,
    /// The size the server declared, if it did.
    pub length: Option<u64>,
}

/// Downloads `url`, stopping one byte past `max`.
pub(crate) async fn download(url: &str, max: usize) -> Result<Downloaded, Error> {
    download_within(url, DOWNLOAD_TIMEOUT, max).await
}

/// Downloads `url`, stopping one byte past `max`, and failing once nothing
/// is received for `limit`.
pub(crate) async fn download_within(
    url: &str,
    limit: Duration,
    max: usize,
) -> Result<Downloaded, Error> {
    let failed = |reason: String| Error::Download {
        url: url.to_string(),
        reason,
    };
    let reason = |e: reqwest::Error| {
        failed(if e.is_timeout() {
            text::download::TIMED_OUT.to_string()
        } else {
            e.to_string()
        })
    };
    let client = reqwest::Client::builder()
        .connect_timeout(limit)
        .read_timeout(limit)
        .build()
        .map_err(reason)?;
    let mut response = client.get(url).send().await.map_err(reason)?;
    if !response.status().is_success() {
        return Err(failed(text::download::http(response.status().as_u16())));
    }
    let length = response.content_length();
    let mut data = Vec::new();
    while data.len() <= max
        && let Some(chunk) = response.chunk().await.map_err(reason)?
    {
        data.extend_from_slice(&chunk);
    }
    data.truncate(max.saturating_add(1));
    Ok(Downloaded { data, length })
}

/// The last part of `url`'s path, the file's name.
pub(crate) fn file_name(url: &str) -> &str {
    url.rsplit('/').next().unwrap_or(url)
}

/// Downloads `file` and checks its size and SHA-256.
pub(crate) async fn download_file(file: &File) -> Result<Vec<u8>, Error> {
    let Downloaded { data, length } = download(&file.url, file.size).await?;
    let name = file_name(&file.url);
    if data.len() != file.size {
        // A longer file is read only to one byte past the size expected.
        let got = match length {
            Some(length) if data.len() > file.size => length as usize,
            _ => data.len(),
        };
        return Err(Error::message(text::download::size_mismatch(
            name, file.size, got,
        )));
    }
    let sum = hex::encode(Sha256::digest(&data));
    if sum != file.sha256 {
        return Err(Error::message(text::download::sha256_mismatch(
            name,
            &file.sha256,
            &sum,
        )));
    }
    Ok(data)
}

/// Reads a local file.
pub(crate) fn read_file(path: &std::path::Path) -> Result<Vec<u8>, Error> {
    std::fs::read(path).map_err(|e| {
        Error::message(text::download::file(
            &path.display().to_string(),
            &e.to_string(),
        ))
    })
}

/// Whether `minisig`, a minisign signature file, is a legacy Ed25519
/// signature of `body` by the one of `keys` with its key ID, the key's first
/// 8 bytes.  The signature is the file's second line: "Ed", the key ID,
/// then the 64-byte signature, in base64.
pub(crate) fn signed_by(minisig: &[u8], body: &[u8], keys: &[[u8; 32]]) -> bool {
    use base64::Engine;
    let Some(line) = std::str::from_utf8(minisig)
        .ok()
        .and_then(|t| t.lines().nth(1))
    else {
        return false;
    };
    let Ok(sig) = base64::engine::general_purpose::STANDARD.decode(line.trim()) else {
        return false;
    };
    if sig.len() != 74 || &sig[..2] != b"Ed" {
        return false;
    }
    let Some(key) = keys.iter().find(|k| k[..8] == sig[2..10]) else {
        return false;
    };
    let Ok(key) = VerifyingKey::from_bytes(key) else {
        return false;
    };
    let signature = Signature::from_bytes(sig[10..].try_into().unwrap());
    key.verify_strict(body, &signature).is_ok()
}

impl ManifestSource {
    /// Downloads the manifest of `kind` at `url` and checks its type.  With
    /// `keys` it checks the manifest's signature by one of them, and without
    /// it that `url` is https.  `listed_in` is the manifest that contains
    /// `url`, for the error when it isn't https.
    async fn manifest<T: for<'de> Deserialize<'de>>(
        &self,
        url: &str,
        kind: &str,
        keys: Option<&[[u8; 32]]>,
        listed_in: &str,
    ) -> Result<T, Error> {
        if keys.is_none() && !url.starts_with("https://") {
            return Err(Error::message(text::download::manifest_invalid(listed_in)));
        }
        let invalid = || Error::message(text::download::manifest_invalid(url));
        let body = download(url, MANIFEST_MAX).await?.data;
        if body.len() > MANIFEST_MAX {
            return Err(invalid());
        }
        if let Some(keys) = keys {
            let minisig = download(&format!("{url}.minisig"), MINISIG_MAX).await?.data;
            if minisig.len() > MINISIG_MAX || !signed_by(&minisig, &body, keys) {
                return Err(Error::message(text::download::manifest_signature(url)));
            }
        }
        let value: serde_json::Value = serde_json::from_slice(&body).map_err(|_| invalid())?;
        if value.get("type").and_then(|t| t.as_str()) != Some(kind) {
            return Err(invalid());
        }
        serde_json::from_value(value).map_err(|_| invalid())
    }

    /// The manifest `of`, listed in the Airfrog manifest.
    async fn listed<T: for<'de> Deserialize<'de>>(
        &self,
        of: &ManifestRef,
        kind: &str,
    ) -> Result<T, Error> {
        let key = match &of.key {
            Some(hex) => Some(
                hex::decode(hex)
                    .ok()
                    .and_then(|k| <[u8; 32]>::try_from(k).ok())
                    .ok_or_else(|| Error::message(text::download::manifest_invalid(&self.url)))?,
            ),
            None => None,
        };
        let keys = key.as_ref().map(std::slice::from_ref);
        self.manifest(&of.url, kind, keys, &self.url).await
    }

    /// Checks the Airfrog `airfrog` at `host`: its manifest
    /// address is this CLI's, and one of its release keys is one of this
    /// CLI's.
    pub(crate) fn check(&self, airfrog: &Airfrog, host: &str) -> Result<(), Error> {
        let same_url = airfrog.manifest_url() == self.url;
        let common_key = airfrog.release_keys().iter().any(|k| self.keys.contains(k));
        if !(same_url && common_key) {
            return Err(Error::message(text::select::unsupported_firmware(host)));
        }
        Ok(())
    }

    /// The Airfrog manifest.
    pub(crate) async fn airfrog(&self) -> Result<AirfrogManifest, Error> {
        self.manifest(&self.url, "airfrog", Some(&self.keys), &self.url)
            .await
    }

    /// The firmware manifest.
    pub(crate) async fn firmware(&self) -> Result<FirmwareManifest, Error> {
        let of = self.airfrog().await?.firmware_manifest;
        self.firmware_manifest(&of, "firmware").await
    }

    /// The support firmware manifest.
    pub(crate) async fn support_firmware(&self) -> Result<FirmwareManifest, Error> {
        let of = self.airfrog().await?.support_firmware_manifest;
        self.firmware_manifest(&of, "support-firmware").await
    }

    async fn firmware_manifest(
        &self,
        of: &ManifestRef,
        kind: &str,
    ) -> Result<FirmwareManifest, Error> {
        let mut manifest: FirmwareManifest = self.listed(of, kind).await?;
        manifest.url = of.url.clone();
        Ok(manifest)
    }

    /// The CLI manifest.
    pub(crate) async fn cli(&self) -> Result<CliManifest, Error> {
        let of = self.airfrog().await?.cli_manifest;
        let mut manifest: CliManifest = self.listed(&of, "cli").await?;
        manifest.url = of.url;
        Ok(manifest)
    }

    /// The extensions manifest.  An extension or version without the fields
    /// the CLI uses is left out.
    pub(crate) async fn extensions(&self) -> Result<ExtensionsManifest, Error> {
        let of = self.airfrog().await?.extensions_manifest;
        let raw: serde_json::Value = self.listed(&of, "extensions").await?;
        let mut extensions = BTreeMap::new();
        for (name, entry) in raw
            .get("extensions")
            .and_then(|e| e.as_object())
            .into_iter()
            .flatten()
        {
            let Ok(mut entry) = serde_json::from_value::<ExtensionEntry>(entry.clone()) else {
                log::warn!("Extension list: {name} left out");
                continue;
            };
            entry.versions.retain(|v| {
                v.metadata.name == *name && semver::Version::parse(&v.metadata.version).is_ok()
            });
            entry
                .versions
                .sort_by_key(|v| std::cmp::Reverse(version(&v.metadata)));
            if !entry.versions.is_empty() {
                extensions.insert(name.clone(), entry);
            }
        }
        Ok(ExtensionsManifest { extensions })
    }
}

/// Extension metadata's version.  0.0.0 where it isn't a semantic version.
pub(crate) fn version(m: &Metadata) -> semver::Version {
    semver::Version::parse(&m.version).unwrap_or(semver::Version::new(0, 0, 0))
}
