// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! The Airfrog Extension Repository: the signed list, `manifest.json`, and
//! each extension version's files.
//!
//! ```text
//! manifest.json                          the signed list
//! manifest.json.minisig                  its signature, from the signing server
//! NAME/VERSION/extension-meta.json       the extension metadata, unchanged
//! NAME/VERSION/extension.wasm            the WASM module, unchanged
//! NAME/VERSION/wamr-WAMR/model-N.bin   the extension image for model N
//! ```

use std::collections::BTreeMap;
use std::fs;
use std::io;
use std::path::{Path, PathBuf};

use serde::{Deserialize, Serialize};
use serde_json::{Map, Value};
use url::Url;

use crate::image::Image;
use crate::meta::{self, Metadata};
use crate::package::WASM;
use crate::wamrc::{WAMR, Wamrc};

/// The signed list's file name.
pub const LIST: &str = "manifest.json";

/// The signed list.
#[derive(Debug, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct List {
    #[serde(rename = "type")]
    pub kind: String,
    pub version: u64,
    pub extensions: BTreeMap<String, Extension>,
}

#[derive(Debug, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct Extension {
    pub depublished: bool,
    /// Highest first.
    pub versions: Vec<Version>,
}

#[derive(Debug, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct Version {
    /// `extension-meta.json`, unchanged.
    pub metadata: Map<String, Value>,
    pub images: Vec<ImageEntry>,
}

#[derive(Debug, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct ImageEntry {
    pub model: u16,
    pub wamr: String,
    pub url: String,
    pub size: u64,
    pub sha256: String,
}

impl Version {
    /// The extension version's semantic version.
    fn semver(&self) -> Option<semver::Version> {
        self.metadata
            .get("version")?
            .as_str()
            .and_then(|v| semver::Version::parse(v).ok())
    }

    fn text(&self, field: &str) -> Option<&str> {
        self.metadata.get(field)?.as_str()
    }
}

/// A repository directory and its signed list.
pub struct Repository {
    dir: PathBuf,
    pub list: List,
}

impl Repository {
    /// The repository in `dir`.
    pub fn open(dir: &Path) -> Result<Self, String> {
        let path = dir.join(LIST);
        let text = fs::read_to_string(&path)
            .map_err(|error| format!("Can't read {}: {error}.", path.display()))?;
        let list: List = serde_json::from_str(&text)
            .map_err(|e| format!("Invalid extensions manifest ({}).", crate::detail(&e)))?;
        if list.kind != "extensions" {
            return Err(format!(
                "{} is type {:?}, not \"extensions\".",
                path.display(),
                list.kind
            ));
        }
        for (name, extension) in &list.extensions {
            for version in &extension.versions {
                if version.semver().is_none() {
                    return Err(format!(
                        "{}: a version of {name} doesn't have a semantic version.",
                        path.display()
                    ));
                }
            }
        }
        Ok(Self {
            dir: dir.to_owned(),
            list,
        })
    }

    /// Writes the files of `metadata`'s extension, whose WASM module is
    /// `wasm`, and adds its version to the list. The module is compiled for
    /// every model with `wamrc`, and so is every stored module without
    /// images for `wamrc`'s WAMR version. `url` is the repository's address,
    /// ending in `/`. A local UI address is published only in a local
    /// repository.
    pub fn publish(
        &mut self,
        metadata: &Metadata,
        wasm: Option<&[u8]>,
        url: &Url,
        wamrc: &Wamrc,
    ) -> Result<(), String> {
        let name = &metadata.name;
        if let Some(ui) = metadata.ui.as_ref().filter(|ui| meta::is_local(ui))
            && !meta::is_local(url)
        {
            return Err(format!(
                "{name}'s ui {ui} is a local address. The repository at {url} publishes only https:// UIs."
            ));
        }
        if let Some(extension) = self.list.extensions.get(name) {
            if extension.depublished {
                return Err(format!("{name} is depublished."));
            }
            let published = extension.versions.iter().any(|v| {
                v.semver()
                    .is_some_and(|v| v.cmp_precedence(&metadata.version).is_eq())
            });
            if published {
                return Err(format!("{name} {} is already published.", metadata.version));
            }
            // NAME/VERSION/ would be the same directory on a case-insensitive
            // disk.
            let version = metadata.version.to_string().to_lowercase();
            if let Some(other) = extension
                .versions
                .iter()
                .filter_map(Version::semver)
                .find(|v| v.to_string().to_lowercase() == version)
            {
                return Err(format!(
                    "{name} {other} is published. {} differs from it only in case.",
                    metadata.version
                ));
            }
        }
        self.check_host(metadata)?;

        let images = crate::images(metadata, wasm, wamrc)?;
        self.compile_stored(url, wamrc)?;
        let dir = format!("{name}/{}", metadata.version);
        self.write(&format!("{dir}/{}", meta::FILE), &metadata.bytes)?;
        if let Some(wasm) = wasm {
            self.write(&format!("{dir}/{WASM}"), wasm)?;
        }
        let mut entries = Vec::new();
        for image in images {
            let path = format!("{dir}/wamr-{}/model-{}.bin", image.wamr, image.model);
            self.write(&path, &image.bytes)?;
            entries.push(entry(&image, url, &path)?);
        }

        let Ok(Value::Object(fields)) = serde_json::from_slice(&metadata.bytes) else {
            unreachable!("valid extension metadata is a JSON object");
        };
        let extension = self
            .list
            .extensions
            .entry(name.clone())
            .or_insert_with(|| Extension {
                depublished: false,
                versions: Vec::new(),
            });
        extension.versions.push(Version {
            metadata: fields,
            images: entries,
        });
        // No two versions have the same precedence, so ordering by Version
        // orders by precedence.
        extension
            .versions
            .sort_by_cached_key(|v| std::cmp::Reverse(v.semver()));
        Ok(())
    }

    /// Compiles the stored module of every version, depublished or not,
    /// that has a module and no images for `wamrc`'s WAMR version, and adds
    /// the images. A stored module isn't checked again.
    fn compile_stored(&mut self, url: &Url, wamrc: &Wamrc) -> Result<(), String> {
        let wamr = WAMR.to_string();
        let mut added = Vec::new();
        for (name, extension) in &self.list.extensions {
            for (index, version) in extension.versions.iter().enumerate() {
                if version.text("build_output").is_none()
                    || version.images.iter().any(|image| image.wamr == wamr)
                {
                    continue;
                }
                let semver = version.semver().expect("open checks every version");
                let dir = format!("{name}/{semver}");
                let read = |file: &str| {
                    let path = self.dir.join(&dir).join(file);
                    fs::read(&path).map_err(|e| format!("Can't read {}: {e}.", path.display()))
                };
                let metadata = Metadata::parse_published(read(meta::FILE)?)?;
                let images = crate::compile(&metadata, &read(WASM)?, wamrc)
                    .map_err(|e| format!("{name} {semver}: {e}"))?;
                let mut entries = Vec::new();
                for image in images {
                    let path = format!("{dir}/wamr-{}/model-{}.bin", image.wamr, image.model);
                    self.write(&path, &image.bytes)?;
                    entries.push(entry(&image, url, &path)?);
                }
                added.push((name.clone(), index, entries));
            }
        }
        for (name, index, entries) in added {
            let extension = self.list.extensions.get_mut(&name).expect("listed above");
            extension.versions[index].images.extend(entries);
        }
        Ok(())
    }

    /// Marks extension `name` depublished in the list.
    pub fn depublish(&mut self, name: &str) -> Result<(), String> {
        let extension = self
            .list
            .extensions
            .get_mut(name)
            .ok_or_else(|| format!("{name} isn't in the extensions manifest."))?;
        if extension.depublished {
            return Err(format!("{name} is already depublished."));
        }
        extension.depublished = true;
        Ok(())
    }

    /// Writes the list and removes its signature, which no longer matches.
    pub fn save(&self) -> Result<(), String> {
        let mut text = serde_json::to_string_pretty(&self.list).expect("the list serializes");
        text.push('\n');
        let path = self.dir.join(LIST);
        let temp = self.dir.join(format!(".{LIST}.tmp"));
        fs::write(&temp, text)
            .and_then(|()| fs::rename(&temp, &path))
            .map_err(|error| format!("Can't write {}: {error}.", path.display()))?;
        let signature = self.dir.join(format!("{LIST}.minisig"));
        match fs::remove_file(&signature) {
            Err(error) if error.kind() != io::ErrorKind::NotFound => {
                Err(format!("Can't remove {}: {error}.", signature.display()))
            }
            _ => Ok(()),
        }
    }

    /// Checks no other extension has its UI on `metadata`'s UI host with a
    /// different author or contact. Extension's UIs on one website can read
    /// each other's browser data.
    fn check_host(&self, metadata: &Metadata) -> Result<(), String> {
        let Some(host) = metadata.ui.as_ref().and_then(Url::host_str) else {
            return Ok(());
        };
        for (name, extension) in &self.list.extensions {
            if *name == metadata.name {
                continue;
            }
            for version in &extension.versions {
                let same_host = version
                    .text("ui")
                    .and_then(|ui| Url::parse(ui).ok())
                    .is_some_and(|ui| ui.host_str() == Some(host));
                let same_person = version.text("author") == Some(&metadata.author)
                    && version.text("contact") == Some(&metadata.contact);
                if same_host && !same_person {
                    return Err(format!(
                        "{name} has its UI on {host} with a different author or contact."
                    ));
                }
            }
        }
        Ok(())
    }

    /// Writes `bytes` to `path` in the repository.
    fn write(&self, path: &str, bytes: &[u8]) -> Result<(), String> {
        let path = self.dir.join(path);
        fs::create_dir_all(
            path.parent()
                .expect("a file in the repository has a directory"),
        )
        .and_then(|()| fs::write(&path, bytes))
        .map_err(|error| format!("Can't write {}: {error}.", path.display()))
    }
}

/// The list entry of `image`, published at `path` in the repository at `url`.
fn entry(image: &Image, url: &Url, path: &str) -> Result<ImageEntry, String> {
    let url = url
        .join(path)
        .map_err(|error| format!("Can't create an address from {url} and {path}: {error}."))?;
    Ok(ImageEntry {
        model: image.model,
        wamr: image.wamr.to_string(),
        url: url.into(),
        size: image.bytes.len() as u64,
        sha256: image.sha256(),
    })
}
