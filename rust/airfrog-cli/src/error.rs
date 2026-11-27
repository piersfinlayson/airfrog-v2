// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

use airfrog_client::AirfrogError;

use crate::schema::text;

/// A command's failure, displayed as its message alone.
#[derive(Debug, thiserror::Error)]
#[non_exhaustive]
pub enum Error {
    /// A failure with its text.
    #[error("{0}")]
    Message(String),

    /// A download failed.
    #[error("{}", text::download::failed(.url, .reason))]
    Download { url: String, reason: String },

    /// Airfrog failed.
    #[error("{}", text::select::failed(.host, &.source.to_string()))]
    Airfrog { host: String, source: AirfrogError },

    /// Airfrog has a password, and neither `--airfrog-password` nor a
    /// terminal to prompt on was provided.
    #[error("{}", text::select::password_required(.0))]
    PasswordRequired(String),

    /// A failure the command has displayed.  The CLI exits with a failure
    /// without displaying more.
    #[error("")]
    Reported,
}

impl Error {
    pub(crate) fn message(text: impl Into<String>) -> Self {
        Error::Message(text.into())
    }

    /// The failure `source` of the Airfrog at `host`.  Firmware asking for
    /// too few PBKDF2 iterations is unsupported firmware, as is firmware with
    /// another manifest address or other release keys.
    pub(crate) fn airfrog(host: &str, source: AirfrogError) -> Self {
        if let AirfrogError::IterationsTooLow(_) = source {
            return Error::message(crate::schema::text::select::unsupported_firmware(host));
        }
        Error::Airfrog {
            host: host.to_string(),
            source,
        }
    }
}
