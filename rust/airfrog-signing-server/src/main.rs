// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

use std::error::Error;
use std::net::SocketAddr;
use std::path::PathBuf;
use std::process::ExitCode;
use std::sync::Arc;

use clap::Parser;
use log::{error, info};
use tokio::net::TcpListener;

use airfrog_signing_server::http::{Server, serve};
use airfrog_signing_server::{keys, tls};

/// Signs Airfrog's manifests, firmware and extension images.
#[derive(Parser)]
#[command(version)]
struct Args {
    /// Directory containing the release key's subdirectory, release, which
    /// contains key.pem and public.pem.
    #[arg(long, value_name = "DIR")]
    keys: PathBuf,

    /// The TLS certificate chain in PEM.
    #[arg(long, value_name = "FILE")]
    tls_cert: PathBuf,

    /// The TLS certificate's private key in PEM.
    #[arg(long, value_name = "FILE")]
    tls_key: PathBuf,

    /// The address and port to listen on.
    #[arg(long, value_name = "ADDRESS", default_value = "0.0.0.0:8444")]
    listen: SocketAddr,
}

#[tokio::main]
async fn main() -> ExitCode {
    env_logger::Builder::from_env(env_logger::Env::default().default_filter_or("info")).init();
    match run(Args::parse()).await {
        Ok(()) => ExitCode::SUCCESS,
        Err(error) => {
            error!("{error}");
            ExitCode::FAILURE
        }
    }
}

async fn run(args: Args) -> Result<(), Box<dyn Error>> {
    let keys = keys::load(&args.keys)?;
    let tls = tls::acceptor(&args.tls_cert, &args.tls_key)?;
    let listener = TcpListener::bind(args.listen).await?;
    info!("listening on {}", args.listen);
    serve(listener, tls, Arc::new(Server::new(keys))).await;
    Ok(())
}
