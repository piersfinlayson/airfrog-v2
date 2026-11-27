// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! Extension metadata, `extension-meta.json`.

use airfrog_ext_api::awp::{EXT_METADATA_MAX, EXT_NAME_MAX, Firmware};
use serde::Deserialize;
use serde::Deserializer;
use url::Url;

/// The extension metadata's file name.
pub const FILE: &str = "extension-meta.json";

/// The AWP TARGET firmware names an extension can be for: every firmware but
/// NONE.
fn firmware_names() -> impl Iterator<Item = &'static str> {
    Firmware::ALL
        .iter()
        .filter(|&&f| f != Firmware::NONE)
        .filter_map(|f| f.name())
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Fields {
    name: String,
    display_name: String,
    version: String,
    description: String,
    author: String,
    contact: String,
    source: String,
    license: String,
    firmware: Vec<String>,
    #[serde(default, deserialize_with = "text")]
    build_output: Option<String>,
    #[serde(default, deserialize_with = "text")]
    ui: Option<String>,
}

/// Deserializes a field that, when present, is a string and not null.
fn text<'de, D: Deserializer<'de>>(deserializer: D) -> Result<Option<String>, D::Error> {
    String::deserialize(deserializer).map(Some)
}

/// Valid extension metadata.
#[derive(Debug, Clone)]
pub struct Metadata {
    /// The file, unchanged.
    pub bytes: Vec<u8>,
    pub name: String,
    pub version: semver::Version,
    pub author: String,
    pub contact: String,
    pub build_output: Option<String>,
    /// An `https://` address, or a local one for testing ([`is_local`]).
    pub ui: Option<Url>,
}

impl Metadata {
    /// The extension metadata in `bytes`, or why it isn't valid.
    pub fn parse(bytes: Vec<u8>) -> Result<Self, String> {
        if bytes.len() > EXT_METADATA_MAX {
            return Err(too_long(bytes.len() as u64));
        }
        let text = std::str::from_utf8(&bytes).map_err(|_| format!("{FILE} isn't UTF-8."))?;
        let fields: Fields =
            serde_json::from_str(text).map_err(|error| format!("{FILE} isn't valid: {error}."))?;
        check_name(&fields.name)?;
        let version = semver::Version::parse(&fields.version).map_err(|_| {
            format!(
                "version {:?} isn't a semantic version, for example 1.0.0.",
                fields.version
            )
        })?;
        for (field, value) in [
            ("display_name", &fields.display_name),
            ("description", &fields.description),
            ("author", &fields.author),
            ("license", &fields.license),
        ] {
            if value.trim().is_empty() {
                return Err(format!("{field} is empty."));
            }
        }
        if fields.description.contains(['\n', '\r']) {
            return Err("description isn't one line.".into());
        }
        https("source", &fields.source)?;
        check_contact(&fields.contact)?;
        for (index, firmware) in fields.firmware.iter().enumerate() {
            if !firmware_names().any(|name| name == firmware) {
                return Err(format!(
                    "firmware {firmware:?} isn't one of {}.",
                    firmware_names().collect::<Vec<_>>().join(", ")
                ));
            }
            if fields.firmware[..index].contains(firmware) {
                return Err(format!("firmware {firmware:?} is repeated."));
            }
        }
        if fields.build_output.as_deref() == Some("") {
            return Err("build_output is empty.".into());
        }
        let ui = fields.ui.as_deref().map(check_ui).transpose()?;
        if ui.is_none() && fields.build_output.is_none() {
            return Err(format!("{FILE} has neither ui nor build_output."));
        }
        Ok(Self {
            bytes,
            name: fields.name,
            version,
            author: fields.author,
            contact: fields.contact,
            build_output: fields.build_output,
            ui,
        })
    }

    /// The extension package's file name, `NAME-VERSION.afx`.
    pub fn package_name(&self) -> String {
        format!("{}-{}.afx", self.name, self.version)
    }
}

/// The failure for extension metadata of `len` bytes, over the limit.
pub fn too_long(len: u64) -> String {
    format!("{FILE} is {len} bytes. The limit is {EXT_METADATA_MAX}.")
}

/// Checks `name` is 1 to 32 lowercase letters, digits and hyphens without a
/// hyphen at either end.
pub fn check_name(name: &str) -> Result<(), String> {
    let valid = (1..=EXT_NAME_MAX).contains(&name.len())
        && name
            .bytes()
            .all(|b| matches!(b, b'a'..=b'z' | b'0'..=b'9' | b'-'))
        && !name.starts_with('-')
        && !name.ends_with('-');
    if !valid {
        return Err(format!(
            "name {name:?} isn't 1 to 32 lowercase letters, digits and hyphens without a hyphen at either end."
        ));
    }
    Ok(())
}

/// The `https://` URL with a host in `text`.
fn https(field: &str, text: &str) -> Result<Url, String> {
    // The URL parser removes whitespace and control characters and skips
    // extra slashes, so it would check a different URL from the text.
    let authority = text
        .strip_prefix("https://")
        .and_then(|rest| rest.split(['/', '\\', '?', '#']).next())
        .unwrap_or_default();
    let url = Url::parse(text).ok().filter(|url| {
        !authority.is_empty()
            && !text.chars().any(|c| c.is_whitespace() || c.is_control())
            && url.host_str().is_some_and(|host| !host.is_empty())
    });
    url.ok_or_else(|| format!("{field} {text:?} isn't an https:// address with a host."))
}

/// Whether `url` is an `http://` address on this computer: 127.0.0.1 or
/// localhost, at any port and path.
pub fn is_local(url: &Url) -> bool {
    url.scheme() == "http" && matches!(url.host_str(), Some("127.0.0.1" | "localhost"))
}

/// The UI address in `text`: `https://`, or local for testing before the UI
/// is hosted.
fn check_ui(text: &str) -> Result<Url, String> {
    https("ui", text).or_else(|_| {
        Url::parse(text)
            .ok()
            .filter(|url| {
                text.starts_with("http://")
                    && !text.chars().any(|c| c.is_whitespace() || c.is_control())
                    && is_local(url)
            })
            .ok_or_else(|| {
                format!(
                    "ui {text:?} isn't an https:// address, or an http://127.0.0.1 or http://localhost address."
                )
            })
    })
}

/// Checks `contact` is an email address or an `http://` or `https://`
/// address.
fn check_contact(contact: &str) -> Result<(), String> {
    let email = contact.split_once('@').is_some_and(|(user, domain)| {
        !user.is_empty() && domain.contains('.') && !domain.contains('@')
    });
    let url = (contact.starts_with("https://") || contact.starts_with("http://"))
        && Url::parse(contact).is_ok_and(|url| url.host_str().is_some_and(|h| !h.is_empty()));
    if contact.chars().any(|c| c.is_whitespace() || c.is_control()) || !(email || url) {
        return Err(format!(
            "contact {contact:?} isn't an email address or a web address."
        ));
    }
    Ok(())
}
