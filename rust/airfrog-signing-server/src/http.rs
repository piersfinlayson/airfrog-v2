// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! The server's HTTP interface. `README.md` specifies it.

use std::error::Error as StdError;
use std::net::SocketAddr;
use std::time::{SystemTime, UNIX_EPOCH};

use http_body_util::Full;
use hyper::body::{Body, Bytes, Incoming};
use hyper::{Method, Request, Response, StatusCode};
use log::info;
use piers_rocks_signing_server::http::{
    Handler, bearer, bytes, method_not_allowed, read_body, sign, text, unauthorized,
};
use piers_rocks_signing_server::keys::KeyId;

use crate::keys::{Key, KeyName, Keys};
use crate::minisign;
use crate::{image, manifest};

pub use piers_rocks_signing_server::http::serve;

/// What a signing request signs.
#[derive(Debug, Clone, Copy)]
enum File {
    Manifest,
    Firmware,
    Extension,
}

impl File {
    /// The endpoint, `sign-` and the file's kind.
    fn parse(endpoint: &str) -> Option<Self> {
        match endpoint.strip_prefix("sign-")? {
            "manifest" => Some(Self::Manifest),
            "firmware" => Some(Self::Firmware),
            "extension" => Some(Self::Extension),
            _ => None,
        }
    }

    /// The file's kind in the trusted comment.
    fn as_str(self) -> &'static str {
        match self {
            Self::Manifest => "manifest",
            Self::Firmware => "firmware",
            Self::Extension => "extension",
        }
    }

    /// The largest request body.
    fn max_body(self) -> usize {
        match self {
            Self::Manifest => 1024 * 1024,
            Self::Firmware | Self::Extension => 4 * 1024 * 1024,
        }
    }

    /// Checks `body` is a file of this kind, or why it isn't.
    fn check(self, body: &[u8]) -> Result<String, String> {
        match self {
            Self::Manifest => manifest::check(body).map(|kind| format!("the {kind} manifest")),
            Self::Firmware => image::firmware(body).map(|()| "firmware".to_string()),
            Self::Extension => image::extension(body).map(|()| "an extension".to_string()),
        }
    }
}

/// The signing server.
pub struct Server {
    keys: Keys,
}

impl Server {
    pub fn new(keys: Keys) -> Self {
        Self { keys }
    }

    /// The response to `request` from `peer`.
    pub async fn handle<B>(&self, request: Request<B>, peer: SocketAddr) -> Response<Full<Bytes>>
    where
        B: Body<Data = Bytes>,
        B::Error: Into<Box<dyn StdError + Send + Sync>>,
    {
        let (name, endpoint) = match request.uri().path().split('/').collect::<Vec<_>>()[..] {
            ["", "v1", name, endpoint] => (KeyName::parse(name), endpoint),
            _ => return text(StatusCode::NOT_FOUND, "the path doesn't exist"),
        };
        let Some((name, key)) = name.and_then(|name| Some((name, self.keys.get(&name)?))) else {
            return text(StatusCode::NOT_FOUND, "the key doesn't exist");
        };
        match (endpoint, File::parse(endpoint), request.method()) {
            ("public-key", _, &Method::GET) => bytes(key.public().as_bytes().to_vec()),
            ("public-key", _, _) => method_not_allowed("GET"),
            (_, Some(file), &Method::POST) => self.sign(name, key, file, request, peer).await,
            (_, Some(_), _) => method_not_allowed("POST"),
            _ => text(StatusCode::NOT_FOUND, "the path doesn't exist"),
        }
    }

    /// Key `name`'s minisign signature file of the body of `request`, a
    /// `file`.
    async fn sign<B>(
        &self,
        name: KeyName,
        key: &Key,
        file: File,
        request: Request<B>,
        peer: SocketAddr,
    ) -> Response<Full<Bytes>>
    where
        B: Body<Data = Bytes>,
        B::Error: Into<Box<dyn StdError + Send + Sync>>,
    {
        let Some(pin) = bearer(request.headers()).map(str::to_owned) else {
            return unauthorized("the PIN must be provided in Authorization: Bearer PIN");
        };
        let body = match read_body(request.into_body(), file.max_body()).await {
            Ok(body) => body,
            Err(response) => return *response,
        };
        let what = match file.check(&body) {
            Ok(what) => what,
            Err(error) => return text(StatusCode::BAD_REQUEST, error),
        };

        let signature = match sign(key.clone(), name, pin.clone(), body.to_vec(), peer).await {
            Ok(signature) => signature,
            Err(response) => return *response,
        };
        let timestamp = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map_or(0, |since| since.as_secs());
        let trusted = minisign::trusted_comment(timestamp, file.as_str());
        let message = minisign::global_message(&signature, &trusted);
        let global = match sign(key.clone(), name, pin, message, peer).await {
            Ok(global) => global,
            Err(response) => return *response,
        };
        info!("{peer}: key {name} signed {what}");
        let public = key.public().to_bytes();
        bytes(minisign::file(&public, &signature, &trusted, &global).into_bytes())
    }
}

impl Handler for Server {
    async fn response(
        &self,
        request: Request<Incoming>,
        peer: SocketAddr,
    ) -> Response<Full<Bytes>> {
        self.handle(request, peer).await
    }
}
