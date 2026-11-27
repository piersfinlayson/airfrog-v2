// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

use std::path::{Path, PathBuf};
use std::process::ExitCode;

use clap::{Parser, Subcommand};
use url::Url;

use airfrog_ext::project::{self, Lang};
use airfrog_ext::repository::{LIST, Repository};
use airfrog_ext::wamrc::Wamrc;
use airfrog_ext::{package, repository_url};

/// Makes, packages and publishes Airfrog extensions.
#[derive(Parser)]
#[command(version)]
struct Args {
    #[command(subcommand)]
    command: Command,
}

#[derive(Subcommand)]
enum Command {
    /// Makes the extension project NAME in this directory. Its WASM module
    /// logs each event.
    New {
        /// The extension's name.
        name: String,

        /// The project's language.
        #[arg(long, value_enum)]
        lang: LangArg,
    },

    /// Replaces the WASM API headers in this C project's include directory
    /// with this airfrog-ext's.
    Api,

    /// Checks extension-meta.json and the WASM module in this directory and
    /// writes the extension package NAME-VERSION.afx.
    Package {
        #[command(flatten)]
        wamrc: WamrcArgs,
    },

    /// Publishes an extension package in the Airfrog Extension Repository.
    Publish {
        /// The extension package.
        package: PathBuf,

        #[command(flatten)]
        repository: RepositoryArgs,

        /// The repository's address. Default: the directory of
        /// EXTENSIONS_MANIFEST in airfrog-site's urls.toml.
        #[arg(long, value_name = "URL")]
        url: Option<Url>,

        /// The airfrog-site directory.
        #[arg(long, env = "SITE", value_name = "DIR",
              default_value = concat!(env!("CARGO_MANIFEST_DIR"), "/../../../airfrog-site"))]
        site: PathBuf,

        #[command(flatten)]
        wamrc: WamrcArgs,
    },

    /// Marks an extension depublished in the signed list.
    Depublish {
        /// The extension's name.
        name: String,

        #[command(flatten)]
        repository: RepositoryArgs,
    },
}

#[derive(Clone, Copy, clap::ValueEnum)]
enum LangArg {
    C,
    Rust,
}

#[derive(clap::Args)]
struct WamrcArgs {
    /// wamrc, built by airfrog-v2's ci/build-wamrc.sh. Default: wamrc in
    /// airfrog-ext's directory.
    #[arg(long = "wamrc", env = "AIRFROG_WAMRC", value_name = "PATH")]
    path: Option<PathBuf>,
}

impl WamrcArgs {
    fn wamrc(self) -> Wamrc {
        Wamrc::new(self.path.unwrap_or_else(Wamrc::beside_this_program))
    }
}

#[derive(clap::Args)]
struct RepositoryArgs {
    /// The repository directory.
    #[arg(long, value_name = "DIR", default_value = ".")]
    repository: PathBuf,
}

fn main() -> ExitCode {
    match run(Args::parse().command) {
        Ok(()) => ExitCode::SUCCESS,
        Err(error) => {
            eprintln!("{error}");
            ExitCode::FAILURE
        }
    }
}

fn run(command: Command) -> Result<(), String> {
    match command {
        Command::New { name, lang } => {
            let lang = match lang {
                LangArg::C => Lang::C,
                LangArg::Rust => Lang::Rust,
            };
            project::new(Path::new("."), &name, lang)?;
            let build = lang.build_command();
            let dir = match lang {
                Lang::C => ", where DIR is wasi-sdk's directory",
                Lang::Rust => "",
            };
            println!(
                "Wrote {name}. In {name}, build it with {build}{dir}, then package it with airfrog-ext package."
            );
        }
        Command::Api => {
            let files = project::api(Path::new("."))?;
            println!("Wrote {}.", files.join(", "));
        }
        Command::Package { wamrc } => {
            let path = package::package(Path::new("."), &wamrc.wamrc())?;
            let name = path.file_name().unwrap_or_default();
            println!("Wrote {}.", name.to_string_lossy());
        }
        Command::Publish {
            package,
            repository,
            url,
            site,
            wamrc,
        } => {
            let (metadata, wasm) = package::read(&package)?;
            let url = match url {
                Some(url) if url.path().ends_with('/') => url,
                Some(url) => return Err(format!("--url {url} doesn't end in /.")),
                None => repository_url(&site)?,
            };
            let mut repository = Repository::open(&repository.repository)?;
            repository.publish(&metadata, wasm.as_deref(), &url, &wamrc.wamrc())?;
            repository.save()?;
            println!("Published {} {}.", metadata.name, metadata.version);
            unsigned();
        }
        Command::Depublish { name, repository } => {
            let mut repository = Repository::open(&repository.repository)?;
            repository.depublish(&name)?;
            repository.save()?;
            println!("Depublished {name}.");
            unsigned();
        }
    }
    Ok(())
}

fn unsigned() {
    println!("{LIST} isn't signed. Sign it with airfrog-site's ci/release-extensions.py.");
}
