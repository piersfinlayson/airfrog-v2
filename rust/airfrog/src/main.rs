// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! airfrog - Airfrog command-line interface

use clap::{Parser, Subcommand, ValueEnum};

use airfrog_cli::args::{Command, parse_host};
use airfrog_cli::self_cmd::{self, SelfArgs};
use airfrog_cli::{Context, ManifestSource, Terminal};

/// Command line interface for Airfrog.
///
/// Manages the settings and firmware of an Airfrog, and the target Airfrog is
/// connected to.
#[derive(Debug, Parser)]
#[command(name = "airfrog", version = concat!("v", env!("CARGO_PKG_VERSION")), about, long_about)]
#[command(
    subcommand_value_name = "COMMAND",
    subcommand_help_heading = "Commands"
)]
#[command(next_help_heading = "Global options")]
struct Cli {
    /// The Airfrog hostname, with or without .local, or its IP address. Without
    /// it, the only Airfrog on the local network is used.
    #[arg(global = true, long, short = 'A', visible_alias = "af", value_name = "HOST", value_parser = parse_host)]
    airfrog: Option<String>,

    /// The Airfrog password. Without it the password is prompted for if Airfrog
    /// has one.
    #[arg(global = true, long, value_name = "PASSWORD", value_parser = clap::builder::NonEmptyStringValueParser::new())]
    airfrog_password: Option<String>,

    /// Answers yes to every prompt.
    #[arg(global = true, long, short)]
    yes: bool,

    /// Displays more detail.
    #[arg(global = true, long, short)]
    verbose: bool,

    /// Logging level.
    #[arg(global = true, long, value_name = "LEVEL", value_enum, default_value_t = LogLevel::Warn)]
    log_level: LogLevel,

    #[command(subcommand)]
    command: Commands,
}

#[derive(Debug, Subcommand)]
enum Commands {
    #[command(flatten)]
    Airfrog(Command),

    /// Check for and download Airfrog CLI releases
    #[command(
        name = "self",
        subcommand_value_name = "COMMAND",
        subcommand_help_heading = "Commands"
    )]
    SelfCmd(SelfArgs),
}

#[derive(Debug, Clone, Copy, ValueEnum)]
enum LogLevel {
    Warn,
    Info,
    Debug,
    Trace,
}

impl From<LogLevel> for log::LevelFilter {
    fn from(level: LogLevel) -> Self {
        match level {
            LogLevel::Warn => log::LevelFilter::Warn,
            LogLevel::Info => log::LevelFilter::Info,
            LogLevel::Debug => log::LevelFilter::Debug,
            LogLevel::Trace => log::LevelFilter::Trace,
        }
    }
}

#[tokio::main]
async fn main() {
    let cli = Cli::parse();
    env_logger::Builder::from_default_env()
        .filter_level(cli.log_level.into())
        .init();
    let mut terminal = Terminal { yes: cli.yes };
    let mut ctx = Context {
        cli: "airfrog",
        airfrog: cli.airfrog,
        airfrog_password: cli.airfrog_password,
        serial_adapter: None,
        verbose: cli.verbose,
        console: &mut terminal,
        manifests: ManifestSource::default(),
    };
    let result = match &cli.command {
        Commands::Airfrog(command) => airfrog_cli::run(command, &mut ctx).await,
        Commands::SelfCmd(args) => {
            self_cmd::run(&args.command, &mut ctx, env!("CARGO_PKG_VERSION")).await
        }
    };
    match result {
        Ok(()) => {}
        Err(airfrog_cli::Error::Reported) => std::process::exit(1),
        Err(e) => {
            eprintln!("{e}");
            std::process::exit(1);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use clap::CommandFactory;

    #[test]
    fn verify_cli() {
        Cli::command().debug_assert();
    }

    /// commission's --airfrog-password is the password set, in place of the
    /// global option.
    #[test]
    fn commission_has_its_own_airfrog_password() {
        for line in [
            "airfrog commission --model mini --airfrog-password frog",
            "airfrog --airfrog-password frog commission --model mini",
        ] {
            let cli = Cli::try_parse_from(line.split_whitespace()).unwrap();
            let Commands::Airfrog(Command::Commission(args)) = cli.command else {
                panic!("{line}");
            };
            assert_eq!(args.airfrog_password.as_deref(), Some("frog"), "{line}");
        }
    }

    #[test]
    fn serial_adapter_is_read_at_any_depth() {
        for line in [
            "airfrog wifi scan --serial-adapter p",
            "airfrog wifi --serial-adapter p scan",
            "airfrog target-settings inspect --serial-adapter p",
            "airfrog extension list --serial-adapter p",
            "airfrog inspect --serial-adapter p",
            "airfrog reboot --serial-adapter p",
            "airfrog target-board list --serial-adapter p",
            "airfrog available-extension --serial-adapter p list",
            "airfrog target inspect --serial-adapter p",
        ] {
            let cli = Cli::try_parse_from(line.split_whitespace()).unwrap();
            let Commands::Airfrog(command) = cli.command else {
                panic!("{line}");
            };
            assert_eq!(command.serial_adapter(), Some("p"), "{line}");
        }
        // Over WiFi only.
        for line in [
            "airfrog program --serial-adapter p",
            "airfrog target --serial-adapter p inspect",
            "airfrog target reset --serial-adapter p",
            "airfrog target peek --address 0 --length 4 --serial-adapter p",
            "airfrog target poke --address 0 --data 00 --serial-adapter p",
            "airfrog target program --firmware f.uf2 --serial-adapter p",
            "airfrog scan --serial-adapter p",
        ] {
            assert!(
                Cli::try_parse_from(line.split_whitespace())
                    .is_err_and(|e| e.kind() == clap::error::ErrorKind::UnknownArgument),
                "{line}"
            );
        }
    }
}
