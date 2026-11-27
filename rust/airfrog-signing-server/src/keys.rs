// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! The server's signing key, `release`: the release key.

use std::fmt;
use std::path::Path;

use piers_rocks_signing_server::keys::KeyId;

pub use piers_rocks_signing_server::keys::{Error, Key, SignError};

/// The server's keys, by name.
pub type Keys = piers_rocks_signing_server::keys::Keys<KeyName>;

/// A key's name. It is the key's directory name and its URL path segment.
#[derive(Debug, Clone, Copy, PartialEq, Eq, PartialOrd, Ord)]
pub enum KeyName {
    /// Signs the manifests, Airfrog firmware and extension images.
    Release,
}

impl KeyName {
    pub const ALL: [Self; 1] = [Self::Release];

    pub fn as_str(self) -> &'static str {
        match self {
            Self::Release => "release",
        }
    }
}

impl fmt::Display for KeyName {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(self.as_str())
    }
}

impl KeyId for KeyName {
    const DESCRIPTION: &'static str = "release";

    fn parse(text: &str) -> Option<Self> {
        Self::ALL.into_iter().find(|name| name.as_str() == text)
    }
}

/// Loads the release key in `dir`. Another key's directory fails.
pub fn load(dir: &Path) -> Result<Keys, Error> {
    Keys::load(dir)
}
