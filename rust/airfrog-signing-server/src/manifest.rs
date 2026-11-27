// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! Airfrog manifests, UI manifests, firmware manifests, support firmware
//! manifests, CLI manifests and extensions manifests. `README.md` lists their
//! fields.

use std::cmp::Ordering;
use std::collections::BTreeMap;
use std::fmt;

use serde::Deserialize;
use serde::de::{self, Deserializer, MapAccess, Visitor};
use url::Url;

use crate::models::{MANIFEST_VERSION, MODEL_KEYS, SUPPORT_FIRMWARE};

/// A manifest's type, its `type` field.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Type {
    Airfrog,
    Ui,
    Firmware,
    SupportFirmware,
    Cli,
    Extensions,
}

impl Type {
    pub fn as_str(self) -> &'static str {
        match self {
            Self::Airfrog => "airfrog",
            Self::Ui => "ui",
            Self::Firmware => "firmware",
            Self::SupportFirmware => "support-firmware",
            Self::Cli => "cli",
            Self::Extensions => "extensions",
        }
    }
}

impl fmt::Display for Type {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(self.as_str())
    }
}

#[derive(Deserialize)]
#[serde(tag = "type", rename_all = "kebab-case")]
enum Manifest {
    Airfrog(Box<AirfrogManifest>),
    Ui(UiManifest),
    Firmware(FirmwareManifest),
    SupportFirmware(FirmwareManifest),
    Cli(CliManifest),
    Extensions(ExtensionsManifest),
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct AirfrogManifest {
    version: u64,
    ui_manifest: ManifestRef,
    firmware_manifest: ManifestRef,
    support_firmware_manifest: ManifestRef,
    cli_manifest: ManifestRef,
    extensions_manifest: ManifestRef,
    js_library: String,
    full_access_websites: Vec<String>,
}

/// Another manifest's URL and, optionally, the public key that signs it.
#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct ManifestRef {
    url: String,
    #[serde(default, deserialize_with = "present")]
    key: Option<String>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct UiManifest {
    version: u64,
    ui_version: String,
    min_home_page: u64,
    entry: String,
    #[serde(deserialize_with = "unique_keys")]
    files: BTreeMap<String, File>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct File {
    size: u64,
    sha256: String,
}

/// A firmware manifest or a support firmware manifest.
#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct FirmwareManifest {
    version: u64,
    #[serde(deserialize_with = "unique_keys")]
    latest: BTreeMap<String, String>,
    #[serde(deserialize_with = "unique_keys")]
    firmware: BTreeMap<String, Vec<Release>>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct CliManifest {
    version: u64,
    #[serde(deserialize_with = "unique_keys")]
    latest: BTreeMap<String, String>,
    releases: Vec<CliRelease>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct CliRelease {
    version: String,
    platforms: Vec<CliPlatform>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct CliPlatform {
    target: String,
    url: String,
    size: u64,
    sha256: String,
}

/// A firmware release. Only an Airfrog firmware release has `setup`,
/// `flash_size` and `files`.
#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Release {
    version: String,
    commit: String,
    #[serde(default, deserialize_with = "present")]
    notes: Option<String>,
    image: Download,
    #[serde(default, deserialize_with = "present")]
    setup: Option<Download>,
    #[serde(default, deserialize_with = "present")]
    flash_size: Option<u64>,
    #[serde(default, deserialize_with = "present")]
    files: Option<Vec<FlashFile>>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Download {
    url: String,
    size: u64,
    sha256: String,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct ExtensionsManifest {
    version: u64,
    #[serde(deserialize_with = "unique_keys")]
    extensions: BTreeMap<String, Extension>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Extension {
    #[serde(rename = "depublished")]
    _depublished: bool,
    versions: Vec<ExtensionVersion>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct ExtensionVersion {
    metadata: Metadata,
    images: Vec<ExtensionImage>,
}

/// The extension metadata fields the server checks. The others are the
/// extension author's. `build_output` and `ui` are absent or text, never
/// null.
#[derive(Deserialize)]
struct Metadata {
    name: String,
    version: String,
    #[serde(default, deserialize_with = "present")]
    build_output: Option<String>,
    #[serde(default, deserialize_with = "present")]
    ui: Option<String>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct ExtensionImage {
    model: u16,
    wamr: String,
    url: String,
    size: u64,
    sha256: String,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct FlashFile {
    offset: u64,
    url: String,
    size: u64,
    sha256: String,
}

/// The type of the manifest in `body`, or why it isn't a valid manifest.
pub fn check(body: &[u8]) -> Result<Type, String> {
    let text = std::str::from_utf8(body).map_err(|_| "the manifest isn't UTF-8")?;
    let manifest: Manifest =
        serde_json::from_str(text).map_err(|error| format!("the manifest isn't valid: {error}"))?;
    match manifest {
        Manifest::Airfrog(manifest) => manifest.check().map(|()| Type::Airfrog),
        Manifest::Ui(manifest) => manifest.check().map(|()| Type::Ui),
        Manifest::Firmware(manifest) => manifest.check(airfrog_firmware).map(|()| Type::Firmware),
        Manifest::SupportFirmware(manifest) => manifest
            .check(support_firmware)
            .map(|()| Type::SupportFirmware),
        Manifest::Cli(manifest) => manifest.check().map(|()| Type::Cli),
        Manifest::Extensions(manifest) => manifest.check().map(|()| Type::Extensions),
    }
}

impl AirfrogManifest {
    fn check(&self) -> Result<(), String> {
        schema_version(self.version)?;
        self.ui_manifest.check("ui_manifest")?;
        self.firmware_manifest.check("firmware_manifest")?;
        self.support_firmware_manifest
            .check("support_firmware_manifest")?;
        self.cli_manifest.check("cli_manifest")?;
        self.extensions_manifest.check("extensions_manifest")?;
        https("js_library", &self.js_library)?;
        if !self.js_library.ends_with('/') {
            return Err("js_library doesn't end in /".into());
        }
        for (index, website) in self.full_access_websites.iter().enumerate() {
            let field = format!("full_access_websites[{index}]");
            if !is_website(website) {
                return Err(format!(
                    "{field} isn't http:// or https://, a lowercase host and an optional port"
                ));
            }
            if self.full_access_websites[..index].contains(website) {
                return Err(format!("{field} is repeated"));
            }
        }
        Ok(())
    }
}

impl ManifestRef {
    fn check(&self, field: &str) -> Result<(), String> {
        https(&format!("{field}.url"), &self.url)?;
        if let Some(key) = &self.key {
            let valid =
                key.len() == 64 && key.bytes().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f'));
            if !valid {
                return Err(format!("{field}.key isn't 64 lowercase hex digits"));
            }
        }
        Ok(())
    }
}

/// Whether `text` is a website in the authorised websites' form: `http://`
/// or `https://`, a lowercase host and an optional port, without a path.
fn is_website(text: &str) -> bool {
    let Some(rest) = text
        .strip_prefix("https://")
        .or_else(|| text.strip_prefix("http://"))
    else {
        return false;
    };
    Url::parse(text).is_ok_and(|url| {
        let host = url.host_str().unwrap_or_default();
        let port = url.port().map(|p| format!(":{p}")).unwrap_or_default();
        !host.is_empty()
            && url.username().is_empty()
            && url.password().is_none()
            && rest == format!("{host}{port}")
    })
}

impl UiManifest {
    fn check(&self) -> Result<(), String> {
        schema_version(self.version)?;
        if self.ui_version.is_empty() {
            return Err("ui_version is empty".into());
        }
        positive("min_home_page", self.min_home_page)?;
        if self.files.is_empty() {
            return Err("files is empty".into());
        }
        for (url, file) in &self.files {
            https(&format!("files key {url:?}"), url)?;
            positive(&format!("files[{url:?}].size"), file.size)?;
            sha256(&format!("files[{url:?}].sha256"), &file.sha256)?;
        }
        if !self.files.contains_key(&self.entry) {
            return Err("entry isn't a key of files".into());
        }
        Ok(())
    }
}

/// Whether a firmware manifest lists firmware `name`, a released model's
/// Airfrog firmware, or why it doesn't.
fn airfrog_firmware(name: &str) -> Result<(), &'static str> {
    name.strip_prefix("airfrog-")
        .is_some_and(|key| MODEL_KEYS.contains(&key))
        .then_some(())
        .ok_or("isn't a released model's Airfrog firmware")
}

/// Whether a support firmware manifest lists firmware `name`, or why it
/// doesn't.
fn support_firmware(name: &str) -> Result<(), &'static str> {
    SUPPORT_FIRMWARE
        .contains(&name)
        .then_some(())
        .ok_or("isn't support firmware")
}

impl FirmwareManifest {
    /// Checks the manifest, whose firmware `listed` allows.
    fn check(&self, listed: fn(&str) -> Result<(), &'static str>) -> Result<(), String> {
        schema_version(self.version)?;
        if self.firmware.is_empty() {
            return Err("firmware is empty".into());
        }
        for (name, releases) in &self.firmware {
            let field = format!("firmware.{name}");
            listed(name).map_err(|error| format!("{field} {error}"))?;
            let airfrog = airfrog_firmware(name).is_ok();
            check_releases(
                &field,
                releases,
                |release| &release.version,
                |field, release| release.check(field, airfrog),
            )?;
        }
        for (name, version) in &self.latest {
            let releases = self.firmware.get(name);
            if !releases.is_some_and(|r| r.iter().any(|r| r.version == *version)) {
                return Err(format!("latest.{name} isn't a release in firmware.{name}"));
            }
        }
        Ok(())
    }
}

impl CliManifest {
    fn check(&self) -> Result<(), String> {
        schema_version(self.version)?;
        check_releases(
            "releases",
            &self.releases,
            |release| &release.version,
            |field, release| release.check(field),
        )?;
        for (target, version) in &self.latest {
            let release = self.releases.iter().find(|r| r.version == *version);
            if !release.is_some_and(|r| r.platforms.iter().any(|p| p.target == *target)) {
                return Err(format!("latest.{target} isn't a release with that target"));
            }
        }
        Ok(())
    }
}

impl CliRelease {
    fn check(&self, field: &str) -> Result<(), String> {
        if self.platforms.is_empty() {
            return Err(format!("{field}.platforms is empty"));
        }
        for (index, platform) in self.platforms.iter().enumerate() {
            let field = format!("{field}.platforms[{index}]");
            if !is_target(&platform.target) {
                return Err(format!("{field}.target isn't a Rust target"));
            }
            if self.platforms[..index]
                .iter()
                .any(|p| p.target == platform.target)
            {
                return Err(format!("{field}.target {:?} is repeated", platform.target));
            }
            check_download(&field, &platform.url, platform.size, &platform.sha256)?;
        }
        Ok(())
    }
}

/// Checks list `field` contains `releases`, at least one, each passing
/// `check` and with a different `version`, in version order, highest first.
fn check_releases<T>(
    field: &str,
    releases: &[T],
    version: impl Fn(&T) -> &String,
    check: impl Fn(&str, &T) -> Result<(), String>,
) -> Result<(), String> {
    if releases.is_empty() {
        return Err(format!("{field} is empty"));
    }
    let mut previous = None;
    for (index, release) in releases.iter().enumerate() {
        let text = version(release);
        let number = major_minor_patch(text).ok_or_else(|| {
            format!("{field}[{index}].version isn't major.minor.patch in decimal")
        })?;
        check(&format!("{field}[{index}]"), release)?;
        match previous.map(|previous| number.cmp(&previous)) {
            Some(Ordering::Equal) => {
                return Err(format!("{field}[{index}].version {text:?} is repeated"));
            }
            Some(Ordering::Greater) => {
                return Err(format!(
                    "{field}[{index}].version isn't lower than {field}[{}].version",
                    index - 1
                ));
            }
            _ => previous = Some(number),
        }
    }
    Ok(())
}

impl ExtensionsManifest {
    fn check(&self) -> Result<(), String> {
        schema_version(self.version)?;
        for (name, extension) in &self.extensions {
            extension.check(name)?;
        }
        Ok(())
    }
}

impl Extension {
    fn check(&self, name: &str) -> Result<(), String> {
        let field = format!("extensions.{name}");
        if !is_extension_name(name) {
            return Err(format!(
                "{field}: the name isn't 1 to 32 lowercase letters, digits and hyphens without a hyphen at either end"
            ));
        }
        if self.versions.is_empty() {
            return Err(format!("{field}.versions is empty"));
        }
        let mut previous: Option<semver::Version> = None;
        for (index, version) in self.versions.iter().enumerate() {
            let field = format!("{field}.versions[{index}]");
            let number = version.check(name, &field)?;
            match previous.map(|previous| number.cmp_precedence(&previous)) {
                Some(Ordering::Equal) => {
                    return Err(format!("{field}.metadata.version is repeated"));
                }
                Some(Ordering::Greater) => {
                    return Err(format!(
                        "{field}.metadata.version isn't lower than the version before it"
                    ));
                }
                _ => previous = Some(number),
            }
        }
        Ok(())
    }
}

impl ExtensionVersion {
    /// The version's semantic version, or why it isn't valid.
    fn check(&self, name: &str, field: &str) -> Result<semver::Version, String> {
        let metadata = &self.metadata;
        if metadata.name != name {
            return Err(format!("{field}.metadata.name isn't {name:?}"));
        }
        let version = semver::Version::parse(&metadata.version)
            .map_err(|_| format!("{field}.metadata.version isn't a semantic version"))?;
        if let Some(ui) = &metadata.ui {
            https(&format!("{field}.metadata.ui"), ui)?;
        }
        if self.images.is_empty() {
            return Err(format!("{field}.images is empty"));
        }
        let mut seen = Vec::new();
        for (index, image) in self.images.iter().enumerate() {
            let field = format!("{field}.images[{index}]");
            let wamr = major_minor_patch(&image.wamr)
                .filter(|wamr| wamr.iter().all(|n| *n <= 255))
                .ok_or_else(|| format!("{field}.wamr isn't major.minor.patch, each 0 to 255"))?;
            check_download(&field, &image.url, image.size, &image.sha256)?;
            let module = metadata.build_output.is_some();
            if !module && (self.images.len() != 1 || image.model != 0 || wamr != [0; 3]) {
                return Err(format!(
                    "{field}: an extension without build_output has one image, for model 0 and wamr 0.0.0"
                ));
            }
            if module && (image.model == 0 || wamr == [0; 3]) {
                return Err(format!(
                    "{field}: an extension with build_output doesn't have model 0 or wamr 0.0.0 in any image"
                ));
            }
            if seen.contains(&(image.model, wamr)) {
                return Err(format!("{field}'s model and wamr are repeated"));
            }
            seen.push((image.model, wamr));
        }
        Ok(version)
    }
}

impl Release {
    /// Checks every field but `version`. `airfrog` is whether the release is
    /// of Airfrog firmware.
    fn check(&self, field: &str, airfrog: bool) -> Result<(), String> {
        let commit = &self.commit;
        let valid = (4..=40).contains(&commit.len())
            && commit
                .bytes()
                .all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f'));
        if !valid {
            return Err(format!("{field}.commit isn't 4 to 40 lowercase hex digits"));
        }
        if let Some(notes) = &self.notes {
            https(&format!("{field}.notes"), notes)?;
        }
        self.image.check(&format!("{field}.image"))?;
        let airfrog_fields = [
            ("setup", self.setup.is_some()),
            ("flash_size", self.flash_size.is_some()),
            ("files", self.files.is_some()),
        ];
        for (name, present) in airfrog_fields {
            if airfrog && !present {
                return Err(format!("{field}.{name} is missing"));
            }
            if !airfrog && present {
                return Err(format!(
                    "{field}.{name} is only in Airfrog firmware releases"
                ));
            }
        }
        if let (Some(setup), Some(flash_size), Some(files)) =
            (&self.setup, self.flash_size, &self.files)
        {
            setup.check(&format!("{field}.setup"))?;
            check_files(field, flash_size, &self.image, files)?;
        }
        Ok(())
    }
}

impl Download {
    fn check(&self, field: &str) -> Result<(), String> {
        check_download(field, &self.url, self.size, &self.sha256)
    }
}

/// Checks file `field`'s `url`, `size` and `sha256`.
fn check_download(field: &str, url: &str, size: u64, sha256_hex: &str) -> Result<(), String> {
    https(&format!("{field}.url"), url)?;
    positive(&format!("{field}.size"), size)?;
    sha256(&format!("{field}.sha256"), sha256_hex)
}

/// Checks an Airfrog firmware release's `flash_size` and `files`, one of
/// which has `image`'s size and SHA-256.
fn check_files(
    field: &str,
    flash_size: u64,
    image: &Download,
    files: &[FlashFile],
) -> Result<(), String> {
    positive(&format!("{field}.flash_size"), flash_size)?;
    let mut ranges = Vec::new();
    for (index, file) in files.iter().enumerate() {
        let field = format!("{field}.files[{index}]");
        check_download(&field, &file.url, file.size, &file.sha256)?;
        if file.offset % 4096 != 0 {
            return Err(format!("{field}.offset isn't a multiple of 4096"));
        }
        let end = file
            .offset
            .checked_add(file.size)
            .filter(|end| *end <= flash_size)
            .ok_or_else(|| format!("{field} ends beyond flash_size"))?;
        ranges.push((file.offset, end, index));
    }
    ranges.sort();
    for pair in ranges.windows(2) {
        let ((_, end, first), (start, _, second)) = (pair[0], pair[1]);
        if start < end {
            return Err(format!(
                "{field}.files[{first}] and {field}.files[{second}] overlap"
            ));
        }
    }
    if !files
        .iter()
        .any(|f| f.size == image.size && f.sha256 == image.sha256)
    {
        return Err(format!(
            "{field}.image's size and sha256 aren't those of one of {field}.files"
        ));
    }
    Ok(())
}

fn schema_version(version: u64) -> Result<(), String> {
    if version != MANIFEST_VERSION {
        return Err(format!("version isn't {MANIFEST_VERSION}"));
    }
    Ok(())
}

fn positive(field: &str, value: u64) -> Result<(), String> {
    if value == 0 {
        return Err(format!("{field} is 0"));
    }
    Ok(())
}

fn https(field: &str, text: &str) -> Result<(), String> {
    // The URL parser removes whitespace and control characters and skips
    // extra slashes, so it would check a different URL from the text.
    let authority = text
        .strip_prefix("https://")
        .and_then(|rest| rest.split(['/', '\\', '?', '#']).next())
        .unwrap_or_default();
    let valid = !authority.is_empty()
        && !text.chars().any(|c| c.is_whitespace() || c.is_control())
        && Url::parse(text).is_ok_and(|url| url.host_str().is_some_and(|host| !host.is_empty()));
    if !valid {
        return Err(format!("{field} isn't an https:// URL with a host"));
    }
    Ok(())
}

/// Whether `name` is 1 to 32 lowercase letters, digits and hyphens without a
/// hyphen at either end.
fn is_extension_name(name: &str) -> bool {
    (1..=32).contains(&name.len())
        && name
            .bytes()
            .all(|b| matches!(b, b'a'..=b'z' | b'0'..=b'9' | b'-'))
        && !name.starts_with('-')
        && !name.ends_with('-')
}

/// Whether `target` is lowercase letters, digits, underscores, dots and
/// hyphens, as Rust targets are.
fn is_target(target: &str) -> bool {
    !target.is_empty()
        && target
            .bytes()
            .all(|b| matches!(b, b'a'..=b'z' | b'0'..=b'9' | b'_' | b'.' | b'-'))
}

fn sha256(field: &str, text: &str) -> Result<(), String> {
    let valid = text.len() == 64 && text.bytes().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f'));
    if !valid {
        return Err(format!("{field} isn't 64 lowercase hex digits"));
    }
    Ok(())
}

/// The three decimal numbers separated by dots in `text`, or `None` if it
/// isn't three. A number has a leading zero only if it is 0.
fn major_minor_patch(text: &str) -> Option<[u64; 3]> {
    let mut parts = text.split('.');
    let mut numbers = [0; 3];
    for number in &mut numbers {
        let part = parts.next()?;
        if !part.bytes().all(|b| b.is_ascii_digit()) || (part != "0" && part.starts_with('0')) {
            return None;
        }
        *number = part.parse().ok()?;
    }
    parts.next().is_none().then_some(numbers)
}

/// Deserializes a field that, when present, isn't null.
fn present<'de, D, T>(deserializer: D) -> Result<Option<T>, D::Error>
where
    D: Deserializer<'de>,
    T: Deserialize<'de>,
{
    T::deserialize(deserializer).map(Some)
}

/// Deserializes a JSON object whose keys must be unique.
fn unique_keys<'de, D, V>(deserializer: D) -> Result<BTreeMap<String, V>, D::Error>
where
    D: Deserializer<'de>,
    V: Deserialize<'de>,
{
    struct Unique<V>(std::marker::PhantomData<V>);

    impl<'de, V: Deserialize<'de>> Visitor<'de> for Unique<V> {
        type Value = BTreeMap<String, V>;

        fn expecting(&self, f: &mut fmt::Formatter) -> fmt::Result {
            f.write_str("an object")
        }

        fn visit_map<A: MapAccess<'de>>(self, mut map: A) -> Result<Self::Value, A::Error> {
            let mut values = BTreeMap::new();
            while let Some((key, value)) = map.next_entry::<String, V>()? {
                if values.contains_key(&key) {
                    return Err(de::Error::custom(format!("duplicate key {key:?}")));
                }
                values.insert(key, value);
            }
            Ok(values)
        }
    }

    deserializer.deserialize_map(Unique(std::marker::PhantomData))
}
