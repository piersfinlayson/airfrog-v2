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
    /// Create an extension project in this directory.
    New {
        /// The extension's name.
        name: String,

        /// The project's language.
        #[arg(long, value_enum)]
        lang: LangArg,
    },

    /// Update this C project's WASM API headers.
    Api,

    /// Check and package the extension in this directory.
    Package {
        #[command(flatten)]
        wamrc: WamrcArgs,
    },

    /// Publish an extension package to the Airfrog Extension Repository.
    Publish {
        /// The extension package.
        package: PathBuf,

        #[command(flatten)]
        repository: RepositoryArgs,

        /// Repository address. If not provided the address in airfrog-site's
        /// urls.toml is used.
        #[arg(long, value_name = "URL")]
        url: Option<Url>,

        /// The airfrog-site directory. If not provided the airfrog-site beside
        /// airfrog-v2 is used.
        #[arg(long, env = "SITE", value_name = "DIR", hide_default_value = true,
              default_value = concat!(env!("CARGO_MANIFEST_DIR"), "/../../../airfrog-site"))]
        site: PathBuf,

        #[command(flatten)]
        wamrc: WamrcArgs,
    },

    /// Depublish an extension.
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
    /// Path to wamrc. If not provided, wamrc in airfrog-ext's directory is
    /// used.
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
            let files = project::new(Path::new("."), &name, lang)?;
            println!("Created {name}:");
            list(&files);
            println!("See {name}/{}.", project::README);
        }
        Command::Api => {
            let files = project::api(Path::new("."))?;
            println!("Updated:");
            list(&files);
        }
        Command::Package { wamrc } => {
            let path = package::package(Path::new("."), &wamrc.wamrc())?;
            let name = path.file_name().unwrap_or_default();
            println!("Created {}.", name.to_string_lossy());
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

/// Displays each of `files` on its own indented line.
fn list(files: &[String]) {
    for file in files {
        println!("  {file}");
    }
}

fn unsigned() {
    println!("{LIST} isn't signed. Sign it with airfrog-site's ci/release-extensions.py.");
}
