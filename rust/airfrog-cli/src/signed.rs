// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! Signed files: a firmware or extension image, then 0 to 3 zero bytes to a
//! 4-byte boundary, `AFSG` and the image's 74-byte signature.  A file that
//! ends with its image is unsigned.

use airfrog_client::{Airfrog, SIGNATURE_LEN};

use crate::schema::SIGNATURE_MAGIC;

/// An image and its signature, `None` for an unsigned file.
#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct Signed {
    pub image: Vec<u8>,
    pub signature: Option<[u8; SIGNATURE_LEN]>,
}

impl Signed {
    /// The signature to send to `airfrog`: this file's when its key ID is one
    /// of Airfrog's release keys, otherwise `None`.  An image signed with
    /// another key then installs unsigned where Airfrog allows that.
    pub(crate) fn signature_for(&self, airfrog: &Airfrog) -> Option<&[u8; SIGNATURE_LEN]> {
        self.signature.as_ref().filter(|signature| {
            airfrog
                .release_keys()
                .iter()
                .any(|key| key[..8] == signature[2..10])
        })
    }
}

/// Splits `file` into the image of `image_len` bytes and its signature, or
/// `None` for anything else after the image.
fn split(mut file: Vec<u8>, image_len: usize) -> Option<Signed> {
    if file.len() == image_len {
        return Some(Signed {
            image: file,
            signature: None,
        });
    }
    let block = image_len.next_multiple_of(4);
    let rest = file.get(image_len..)?;
    let (padding, after) = rest.split_at_checked(block - image_len)?;
    let signature = after.strip_prefix(SIGNATURE_MAGIC.as_bytes())?;
    if padding.iter().any(|&b| b != 0) || signature.len() != SIGNATURE_LEN {
        return None;
    }
    let signature = signature.try_into().expect("SIGNATURE_LEN bytes");
    file.truncate(image_len);
    Some(Signed {
        image: file,
        signature: Some(signature),
    })
}

/// ESP-IDF's image header and its segment header.
const IMAGE_HEADER: usize = 24;
const SEGMENT_HEADER: usize = 8;
const SEGMENT_COUNT_OFFSET: usize = 1;
/// The image header's hash_appended: a SHA-256 follows the checksum.
const HASH_APPENDED_OFFSET: usize = 23;
const HASH_LEN: usize = 32;
/// The checksum byte ends a 16-byte block.
const CHECKSUM_ALIGN: usize = 16;

/// The length of the ESP-IDF image starting `data`, from its segment headers,
/// as ESP-IDF's `esp_image_format.c` finds it.  `None` when the headers
/// don't fit in `data`.
fn firmware_len(data: &[u8]) -> Option<usize> {
    let count = *data.get(SEGMENT_COUNT_OFFSET)?;
    let mut end = IMAGE_HEADER;
    for _ in 0..count {
        let header = data.get(end..end + SEGMENT_HEADER)?;
        let len = u32::from_le_bytes(header[4..8].try_into().unwrap()) as usize;
        end = end.checked_add(SEGMENT_HEADER)?.checked_add(len)?;
    }
    let mut len = (end + 1).next_multiple_of(CHECKSUM_ALIGN);
    if *data.get(HASH_APPENDED_OFFSET)? == 1 {
        len += HASH_LEN;
    }
    (len <= data.len()).then_some(len)
}

/// A firmware file read as a signed file.  `None` when the file isn't an
/// ESP-IDF image or has anything other than a signature block after it.
pub(crate) fn firmware(file: Vec<u8>) -> Option<Signed> {
    let len = firmware_len(&file)?;
    split(file, len)
}

/// The length of the extension image starting `data`: the end of its name,
/// its metadata or its module, whichever is last.
fn extension_len(data: &[u8]) -> Option<usize> {
    use airfrog_client::ExtensionImage;
    Some(ExtensionImage::parse(data)?.end())
}

/// An extension image file read as a signed file.  `None` when the file
/// isn't an extension image or has anything other than a signature block
/// after it.
pub(crate) fn extension(file: Vec<u8>) -> Option<Signed> {
    let len = extension_len(&file)?;
    split(file, len)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn signed(image: &[u8], signature: [u8; SIGNATURE_LEN]) -> Vec<u8> {
        let mut file = image.to_vec();
        file.resize(image.len().next_multiple_of(4), 0);
        file.extend_from_slice(b"AFSG");
        file.extend_from_slice(&signature);
        file
    }

    #[test]
    fn a_file_that_ends_with_its_image_is_unsigned() {
        let s = split(vec![1; 10], 10).unwrap();
        assert_eq!(s.image, [1; 10]);
        assert_eq!(s.signature, None);
    }

    #[test]
    fn the_signature_follows_the_padding_and_magic() {
        for len in 8..12 {
            let image = vec![1; len];
            let s = split(signed(&image, [5; SIGNATURE_LEN]), len).unwrap();
            assert_eq!(s.image, image);
            assert_eq!(s.signature, Some([5; SIGNATURE_LEN]));
        }
    }

    #[test]
    fn anything_else_after_the_image_is_invalid() {
        let image = vec![1; 10];
        let good = signed(&image, [5; SIGNATURE_LEN]);
        let mut bad_padding = good.clone();
        bad_padding[10] = 1;
        let mut bad_magic = good.clone();
        bad_magic[12] = b'X';
        let mut long = good.clone();
        long.push(0);
        let mut short = good.clone();
        short.pop();
        let mut extra = image.clone();
        extra.push(0);
        for file in [bad_padding, bad_magic, long, short, extra, vec![1; 9]] {
            assert_eq!(split(file, 10), None);
        }
    }

    /// An ESP-IDF image with segments of `lens` bytes.
    fn esp_image(lens: &[usize], hash: bool) -> Vec<u8> {
        let mut image = vec![0; IMAGE_HEADER];
        image[0] = 0xE9;
        image[SEGMENT_COUNT_OFFSET] = lens.len() as u8;
        image[HASH_APPENDED_OFFSET] = u8::from(hash);
        for &len in lens {
            image.extend_from_slice(&[0; 4]);
            image.extend_from_slice(&(len as u32).to_le_bytes());
            image.extend(std::iter::repeat_n(0xAA, len));
        }
        image.resize((image.len() + 1).next_multiple_of(16), 0x5C);
        if hash {
            image.extend_from_slice(&[0x77; 32]);
        }
        image
    }

    #[test]
    fn a_firmware_image_ends_after_its_checksum_and_hash() {
        for (lens, hash) in [(&[100, 7][..], true), (&[15][..], false), (&[][..], true)] {
            let image = esp_image(lens, hash);
            assert_eq!(firmware_len(&image), Some(image.len()));
            let s = firmware(signed(&image, [3; SIGNATURE_LEN])).unwrap();
            assert_eq!(s.image, image);
            assert_eq!(s.signature, Some([3; SIGNATURE_LEN]));
            assert_eq!(firmware(image.clone()).unwrap().signature, None);
        }
    }

    #[test]
    fn a_truncated_firmware_image_is_invalid() {
        let image = esp_image(&[100], true);
        assert_eq!(firmware(image[..image.len() - 1].to_vec()), None);
        assert_eq!(firmware(image[..30].to_vec()), None);
    }
}
