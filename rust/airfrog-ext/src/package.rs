// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! Extension packages, `NAME-VERSION.afx`: a zip file of the extension
//! metadata, the WASM module and an extension image for each model.

use std::fs::{self, File};
use std::io::{Read, Write};
use std::path::{Path, PathBuf};

use airfrog_ext_api::awp::EXT_METADATA_MAX;
use zip::read::ZipFile;
use zip::write::SimpleFileOptions;
use zip::{CompressionMethod, DateTime, ZipArchive, ZipWriter};

use crate::image::Image;
use crate::meta::{self, Metadata};
use crate::module;
use crate::wamrc::Wamrc;

/// The `.wasm` in an extension package.
pub const WASM: &str = "extension.wasm";

/// Validates `dir`'s extension metadata and WASM module, builds its
/// extension images and writes the extension package in `dir`. Returns the
/// package's path.
pub fn package(dir: &Path, wamrc: &Wamrc) -> Result<PathBuf, String> {
    let read = |path: &Path| {
        fs::read(path).map_err(|error| format!("Can't read {}: {error}.", path.display()))
    };
    let metadata = Metadata::parse(read(&dir.join(meta::FILE))?)?;
    let wasm = metadata
        .build_output
        .as_ref()
        .map(|path| read(&dir.join(path)))
        .transpose()?;
    let images = crate::images(&metadata, wasm.as_deref(), wamrc)?;
    let out = dir.join(metadata.package_name());
    write(&out, &metadata, wasm.as_deref(), &images)
        .map_err(|error| format!("Can't write {}: {error}.", out.display()))?;
    Ok(out)
}

fn write(
    out: &Path,
    metadata: &Metadata,
    wasm: Option<&[u8]>,
    images: &[Image],
) -> zip::result::ZipResult<()> {
    let options = SimpleFileOptions::default()
        .compression_method(CompressionMethod::Deflated)
        .last_modified_time(DateTime::default());
    let mut zip = ZipWriter::new(File::create(out)?);
    zip.start_file(meta::FILE, options)?;
    zip.write_all(&metadata.bytes)?;
    if let Some(wasm) = wasm {
        zip.start_file(WASM, options)?;
        zip.write_all(wasm)?;
    }
    for image in images {
        zip.start_file(
            format!("images/model-{}-wamr-{}.bin", image.model, image.wamr),
            options,
        )?;
        zip.write_all(&image.bytes)?;
    }
    zip.finish()?.sync_all()?;
    Ok(())
}

/// The extension metadata and the WASM module in the extension package at
/// `path`. The package's extension images aren't read.
pub fn read(path: &Path) -> Result<(Metadata, Option<Vec<u8>>), String> {
    let fail = |error: &dyn std::fmt::Display| format!("Can't read {}: {error}.", path.display());
    let file = File::open(path).map_err(|e| fail(&e))?;
    let mut zip = ZipArchive::new(file).map_err(|e| fail(&e))?;
    let entry = zip
        .by_name(meta::FILE)
        .map_err(|_| format!("{} doesn't contain {}.", path.display(), meta::FILE))?;
    let bytes = read_at_most(entry, EXT_METADATA_MAX as u64)
        .map_err(|e| fail(&e))?
        .map_err(meta::too_long)?;
    let metadata = Metadata::parse(bytes)?;
    let wasm = match (zip.by_name(WASM), &metadata.build_output) {
        (Ok(entry), Some(_)) => Some(
            read_at_most(entry, module::WASM_MAX)
                .map_err(|e| fail(&e))?
                .map_err(module::too_large)?,
        ),
        (Err(_), None) => None,
        (Ok(_), None) => {
            return Err(format!(
                "{} contains {WASM} but its {} doesn't have build_output.",
                path.display(),
                meta::FILE
            ));
        }
        (Err(_), Some(_)) => {
            return Err(format!(
                "{} doesn't contain {WASM}, which its {} build_output requires.",
                path.display(),
                meta::FILE
            ));
        }
    };
    Ok((metadata, wasm))
}

/// The bytes of `entry`, or `Err` with its length when it is over `max`
/// bytes. At most `max + 1` bytes are read.
fn read_at_most(entry: ZipFile<'_, File>, max: u64) -> std::io::Result<Result<Vec<u8>, u64>> {
    let stated = entry.size();
    let mut bytes = Vec::new();
    entry.take(max + 1).read_to_end(&mut bytes)?;
    let len = bytes.len() as u64;
    Ok(if len > max {
        Err(len.max(stated))
    } else {
        Ok(bytes)
    })
}
