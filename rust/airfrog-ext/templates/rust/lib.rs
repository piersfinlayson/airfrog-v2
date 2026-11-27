//! The {{name}} extension's WASM module. Logs each event.

#![no_std]

use airfrog_ext_api::{Module, client, info, target};

struct Extension;

impl Module for Extension {
    fn start() -> Self {
        info!("started");
        let _ = target::on_target();
        let _ = client::on_command();
        let _ = client::on_disconnect();
        Extension
    }

    fn target(&mut self, target: &target::Target) {
        info!(
            "target {}, firmware {}",
            target.state().name().unwrap_or("unknown"),
            target.firmware().name().unwrap_or("unknown")
        );
    }

    fn command(&mut self, client: client::Client, data: &[u8]) {
        info!("command from {:?}, {} bytes", client, data.len());
    }

    fn disconnect(&mut self, client: client::Client) {
        info!("{:?} disconnected", client);
    }
}

airfrog_ext_api::main!(Extension);
