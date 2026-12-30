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
    #[serde(default, deserialize_with = "text")]
    homepage: Option<String>,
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
        Self::checked(bytes, true)
    }

    /// [`Metadata::parse`] for a published version, whose `homepage` is
    /// optional.
    pub fn parse_published(bytes: Vec<u8>) -> Result<Self, String> {
        Self::checked(bytes, false)
    }

    fn checked(bytes: Vec<u8>, require_homepage: bool) -> Result<Self, String> {
        if bytes.len() > EXT_METADATA_MAX {
            return Err(too_long(bytes.len() as u64));
        }
        let text = std::str::from_utf8(&bytes).map_err(|_| format!("{FILE} isn't UTF-8."))?;
        let fields: Fields =
            serde_json::from_str(text).map_err(|error| format!("{FILE} isn't valid: {error}."))?;
        check_name(&fields.name)?;
        let version = semver::Version::parse(&fields.version).map_err(|_| {
            format!("The version field in {FILE} must be a semantic version, for example 1.0.0.")
        })?;
        for (field, value) in [
            ("display_name", &fields.display_name),
            ("description", &fields.description),
            ("author", &fields.author),
            ("license", &fields.license),
        ] {
            if value.trim().is_empty() {
                return Err(empty(field));
            }
        }
        if fields.description.contains(['\n', '\r']) {
            return Err(format!(
                "The description field in {FILE} must be a single line."
            ));
        }
        https("source", &fields.source)?;
        match &fields.homepage {
            Some(homepage) => {
                https("homepage", homepage)?;
            }
            None if require_homepage => {
                let error = <serde_json::Error as serde::de::Error>::missing_field("homepage");
                return Err(format!("{FILE} isn't valid: {error}."));
            }
            None => {}
        }
        check_contact(&fields.contact)?;
        for (index, firmware) in fields.firmware.iter().enumerate() {
            if !firmware_names().any(|name| name == firmware) {
                return Err(format!(
                    "{FILE} lists unknown target firmware {firmware}. It must be {}.",
                    either(&firmware_names().collect::<Vec<_>>())
                ));
            }
            if fields.firmware[..index].contains(firmware) {
                return Err(format!("{FILE} lists target firmware {firmware} twice."));
            }
        }
        if fields.build_output.as_deref() == Some("") {
            return Err(empty("build_output"));
        }
        let ui = fields.ui.as_deref().map(check_ui).transpose()?;
        if ui.is_none() && fields.build_output.is_none() {
            return Err(format!(
                "{FILE} must have either a ui or build_output field."
            ));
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

/// `names` as a choice of one: "a or b", or "a, b or c".
fn either(names: &[&str]) -> String {
    match names.split_last() {
        Some((last, rest)) if !rest.is_empty() => format!("{} or {last}", rest.join(", ")),
        _ => names.concat(),
    }
}

/// The failure for the empty field `field`.
fn empty(field: &str) -> String {
    format!("The {field} field in {FILE} is empty.")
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
            "Extension name must be 1 to {EXT_NAME_MAX} lowercase letters, digits and hyphens, not starting or ending with a hyphen."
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
    url.ok_or_else(|| format!("The {field} field in {FILE} must be an https:// address."))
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
                    "The ui field in {FILE} must be an https:// address, http://127.0.0.1 or http://localhost."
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
            "The contact field in {FILE} must be an email address or URL."
        ));
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    #[test]
    fn either_joins_the_last_name_with_or() {
        for (names, joined) in [
            (&["a"][..], "a"),
            (&["a", "b"][..], "a or b"),
            (&["a", "b", "c"][..], "a, b or c"),
        ] {
            assert_eq!(super::either(names), joined);
        }
    }
}
