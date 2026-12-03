// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! Signs Airfrog manifests, firmware images and extension images with the
//! release key. Its interface and setup are in `README.md`.

pub mod http;
pub mod image;
pub mod keys;
pub mod manifest;
pub mod minisign;
mod models;

pub use piers_rocks_signing_server::tls;
