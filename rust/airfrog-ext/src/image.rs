// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! Extension images: the header, the extension metadata and the compiled
//! WASM module.

use std::fmt;

use airfrog_ext_api::awp::{
    EXT_IMAGE_HEAD, EXT_IMAGE_MAGIC, EXT_IMAGE_MAGIC_OFFSET, EXT_IMAGE_METADATA_LEN_OFFSET,
    EXT_IMAGE_METADATA_OFFSET_OFFSET, EXT_IMAGE_MODEL_OFFSET, EXT_IMAGE_MODULE_LEN_OFFSET,
    EXT_IMAGE_MODULE_OFFSET_OFFSET, EXT_IMAGE_WAMR_OFFSET,
};
use sha2::{Digest, Sha256};

use crate::meta::Metadata;

/// The alignment of a module in an extension image, in bytes.
pub const MODULE_ALIGN: usize = 4;

/// A WAMR version: major, minor, patch.
#[derive(Debug, Clone, Copy, PartialEq, Eq, PartialOrd, Ord)]
pub struct Wamr(pub [u8; 3]);

impl Wamr {
    /// The version in an extension image without a module.
    pub const NONE: Self = Self([0, 0, 0]);
}

impl fmt::Display for Wamr {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let [major, minor, patch] = self.0;
        write!(f, "{major}.{minor}.{patch}")
    }
}

/// An extension image for one model and one WAMR version.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Image {
    pub model: u16,
    pub wamr: Wamr,
    pub bytes: Vec<u8>,
}

impl Image {
    /// The extension image of an extension without a module.
    pub fn without_module(metadata: &Metadata) -> Self {
        Self::new(0, Wamr::NONE, metadata, &[])
    }

    /// The extension image of `metadata` and `module`, compiled for
    /// `model` and `wamr`. The metadata follows the header. A module
    /// follows the metadata at the next multiple of [`MODULE_ALIGN`], after
    /// zeros.
    pub fn new(model: u16, wamr: Wamr, metadata: &Metadata, module: &[u8]) -> Self {
        let name = metadata.name.as_bytes();
        let metadata_offset = EXT_IMAGE_HEAD + 2 + name.len();
        let metadata_end = metadata_offset + metadata.bytes.len();
        let module_offset = if module.is_empty() {
            metadata_end
        } else {
            metadata_end.next_multiple_of(MODULE_ALIGN)
        };
        let name_len = u16::try_from(name.len()).expect("a valid name is at most 32 bytes");
        let mut bytes = vec![0; metadata_offset];
        let mut put = |offset: usize, value: &[u8]| {
            bytes[offset..offset + value.len()].copy_from_slice(value);
        };
        put(EXT_IMAGE_MAGIC_OFFSET, EXT_IMAGE_MAGIC.as_bytes());
        put(EXT_IMAGE_MODEL_OFFSET, &model.to_le_bytes());
        put(EXT_IMAGE_WAMR_OFFSET, &wamr.0);
        for (offset, value) in [
            (EXT_IMAGE_METADATA_OFFSET_OFFSET, metadata_offset),
            (EXT_IMAGE_METADATA_LEN_OFFSET, metadata.bytes.len()),
            (EXT_IMAGE_MODULE_OFFSET_OFFSET, module_offset),
            (EXT_IMAGE_MODULE_LEN_OFFSET, module.len()),
        ] {
            let value = u32::try_from(value).expect("an extension image is under 4 GB");
            put(offset, &value.to_le_bytes());
        }
        put(EXT_IMAGE_HEAD, &name_len.to_le_bytes());
        put(EXT_IMAGE_HEAD + 2, name);
        bytes.extend_from_slice(&metadata.bytes);
        bytes.resize(module_offset, 0);
        bytes.extend_from_slice(module);
        Self { model, wamr, bytes }
    }

    /// The SHA-256 in lowercase hex.
    pub fn sha256(&self) -> String {
        Sha256::digest(&self.bytes)
            .iter()
            .map(|b| format!("{b:02x}"))
            .collect()
    }
}
