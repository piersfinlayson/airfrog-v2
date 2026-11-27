// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! Airfrog firmware images and extension images. `README.md` lists the
//! checks.

use crate::models::{
    EXT_IMAGE_HEAD, EXT_IMAGE_MAGIC, EXT_IMAGE_MAGIC_OFFSET, EXT_IMAGE_METADATA_LEN_OFFSET,
    EXT_IMAGE_METADATA_OFFSET_OFFSET, EXT_IMAGE_MODEL_OFFSET, EXT_IMAGE_MODULE_LEN_OFFSET,
    EXT_IMAGE_MODULE_OFFSET_OFFSET, EXT_IMAGE_WAMR_OFFSET, EXT_METADATA_MAX, EXT_NAME_MAX,
    IMAGE_MODEL_OFFSET, MODEL_NUMBERS, PROJECT,
};

/// ESP-IDF's image header, its segment header and the image's fields the
/// server reads.
const ESP_IMAGE_MAGIC: u8 = 0xE9;
const IMAGE_HEADER: usize = 24;
const SEGMENT_HEADER: usize = 8;
const SEGMENT_COUNT_OFFSET: usize = 1;
const HASH_APPENDED_OFFSET: usize = 23;
const HASH_LEN: usize = 32;
const CHECKSUM_ALIGN: usize = 16;
/// esp_app_desc_t's magic word and project_name.
const APP_DESC_MAGIC: u32 = 0xABCD_5432;
const APP_DESC_MAGIC_OFFSET: usize = 32;
const PROJECT_OFFSET: usize = 80;
const PROJECT_LEN: usize = 32;

fn u16_at(data: &[u8], at: usize) -> Option<u16> {
    Some(u16::from_le_bytes(data.get(at..at + 2)?.try_into().ok()?))
}

fn u32_at(data: &[u8], at: usize) -> Option<u32> {
    Some(u32::from_le_bytes(data.get(at..at + 4)?.try_into().ok()?))
}

/// The length of the ESP-IDF image starting `data`, from its segment headers
/// as ESP-IDF's `esp_image_format.c` reads them, or `None` when they don't
/// fit in `data`.
fn esp_image_len(data: &[u8]) -> Option<usize> {
    let count = *data.get(SEGMENT_COUNT_OFFSET)?;
    let mut end = IMAGE_HEADER;
    for _ in 0..count {
        let len = u32_at(data, end + 4)? as usize;
        end = end.checked_add(SEGMENT_HEADER)?.checked_add(len)?;
    }
    let mut len = end.checked_add(1)?.next_multiple_of(CHECKSUM_ALIGN);
    if *data.get(HASH_APPENDED_OFFSET)? == 1 {
        len += HASH_LEN;
    }
    Some(len)
}

/// Checks that `body` is an ESP-IDF app image of project `airfrog` for a
/// model in the schema, and nothing else.
pub fn firmware(body: &[u8]) -> Result<(), String> {
    if body.first() != Some(&ESP_IMAGE_MAGIC) {
        return Err("the body isn't an ESP-IDF image".into());
    }
    if esp_image_len(body) != Some(body.len()) {
        return Err("the body isn't exactly one ESP-IDF image".into());
    }
    if u32_at(body, APP_DESC_MAGIC_OFFSET) != Some(APP_DESC_MAGIC) {
        return Err("the image doesn't have an app description".into());
    }
    let field = body
        .get(PROJECT_OFFSET..PROJECT_OFFSET + PROJECT_LEN)
        .ok_or("the image doesn't have an app description")?;
    let end = field.iter().position(|&b| b == 0).unwrap_or(PROJECT_LEN);
    if &field[..end] != PROJECT.as_bytes() {
        return Err(format!("the image's project isn't {PROJECT}"));
    }
    match u16_at(body, IMAGE_MODEL_OFFSET) {
        Some(model) if MODEL_NUMBERS.contains(&model) => Ok(()),
        Some(model) => Err(format!("the image's model {model} isn't known")),
        None => Err("the image doesn't have a model".into()),
    }
}

/// Checks that `body` is an extension image with a valid `AFXI` header, and
/// nothing else: the name is valid, the model is 0 or in the schema, model
/// 0 and WAMR 0.0.0 are those of an image without a module, and the metadata
/// and the module are inside the image, which ends with the last of the
/// name, the metadata and the module.
pub fn extension(body: &[u8]) -> Result<(), String> {
    let magic = EXT_IMAGE_MAGIC_OFFSET..EXT_IMAGE_MAGIC_OFFSET + EXT_IMAGE_MAGIC.len();
    if body.get(magic) != Some(EXT_IMAGE_MAGIC.as_bytes()) {
        return Err(format!("the body doesn't start {EXT_IMAGE_MAGIC}"));
    }
    let header = |offset| u32_at(body, offset).map(|v| v as usize);
    let range = |offset_at, len_at| -> Option<(usize, usize)> {
        let start = header(offset_at)?;
        Some((start, start.checked_add(header(len_at)?)?))
    };
    let invalid = || "the extension image's header isn't valid".to_string();
    let metadata = range(
        EXT_IMAGE_METADATA_OFFSET_OFFSET,
        EXT_IMAGE_METADATA_LEN_OFFSET,
    )
    .ok_or_else(invalid)?;
    let module =
        range(EXT_IMAGE_MODULE_OFFSET_OFFSET, EXT_IMAGE_MODULE_LEN_OFFSET).ok_or_else(invalid)?;
    let name_len = usize::from(u16_at(body, EXT_IMAGE_HEAD).ok_or_else(invalid)?);
    let name_end = EXT_IMAGE_HEAD + 2 + name_len;
    let name = body.get(EXT_IMAGE_HEAD + 2..name_end).ok_or_else(invalid)?;
    let valid_name = (1..=EXT_NAME_MAX).contains(&name.len())
        && name
            .iter()
            .all(|b| matches!(b, b'a'..=b'z' | b'0'..=b'9' | b'-'))
        && name.first() != Some(&b'-')
        && name.last() != Some(&b'-');
    if !valid_name {
        return Err("the extension name isn't valid".into());
    }
    let model = u16_at(body, EXT_IMAGE_MODEL_OFFSET).ok_or_else(invalid)?;
    let wamr = body
        .get(EXT_IMAGE_WAMR_OFFSET..EXT_IMAGE_WAMR_OFFSET + 3)
        .ok_or_else(invalid)?;
    if model != 0 && !MODEL_NUMBERS.contains(&model) {
        return Err(format!("the extension image's model {model} isn't known"));
    }
    let without_module = module.0 == module.1;
    if without_module != (model == 0) || without_module != (wamr == [0; 3]) {
        return Err("the extension image has model 0 and WAMR 0.0.0 only without a module".into());
    }
    if metadata.1 - metadata.0 > EXT_METADATA_MAX {
        return Err(format!(
            "the extension metadata is longer than {EXT_METADATA_MAX} bytes"
        ));
    }
    let end = name_end.max(metadata.1).max(module.1);
    if end > body.len() {
        return Err("the metadata or module isn't inside the image".into());
    }
    if end != body.len() {
        return Err("the body has bytes after the extension image".into());
    }
    Ok(())
}
