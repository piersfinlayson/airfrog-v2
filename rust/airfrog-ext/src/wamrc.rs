// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! wamrc, WAMR's AOT compiler, built by airfrog-v2's `ci/build-wamrc.sh`
//! with Airfrog's patches in `wamr/patches/`.

use std::cell::OnceCell;
use std::env;
use std::fs;
use std::path::PathBuf;
use std::process::{Command, Output};

use crate::image::Wamr;

/// An Airfrog model.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Model {
    /// GET_HW_INFO's model.
    pub number: u16,
    /// ESP-IDF's target.
    pub target: &'static str,
}

include!(concat!(env!("OUT_DIR"), "/schema.rs"));

/// The wamrc option Airfrog's patch in `wamr/patches/` adds.
const TERMINATION_CHECKS: &str = "--enable-termination-checks";

/// wamrc's options for ESP-IDF target `target`.
pub fn target_options(target: &str) -> Option<&'static [&'static str]> {
    match target {
        "esp32c3" => Some(&[
            "--target=riscv32",
            "--target-abi=ilp32",
            "--cpu=generic-rv32",
            "--cpu-features=+m,+c",
        ]),
        // Literals are inline in .text because XIP fails the L32R relocations
        // a separate .literal section requires. Then i32 and f32 maths
        // doesn't use .rodata and stays native, and only i64 and f64 maths
        // calls the runtime.
        "esp32s3" => Some(&[
            "--target=xtensa",
            "--cpu=esp32s3",
            "--mllvm=-mtext-section-literals",
            "--enable-builtin-intrinsics=i64.common,f64.common",
        ]),
        _ => None,
    }
}

/// The wamrc program at a path. It is checked when it first compiles.
pub struct Wamrc {
    path: PathBuf,
    checked: OnceCell<Result<(), String>>,
}

impl Wamrc {
    pub fn new(path: PathBuf) -> Self {
        Self {
            path,
            checked: OnceCell::new(),
        }
    }

    /// `wamrc` in the directory of this program.
    pub fn beside_this_program() -> PathBuf {
        env::current_exe()
            .ok()
            .and_then(|exe| Some(exe.parent()?.join("wamrc")))
            .unwrap_or_else(|| PathBuf::from("wamrc"))
    }

    /// The module in `wasm` compiled for `model`.
    pub fn compile(&self, wasm: &[u8], model: Model) -> Result<Vec<u8>, String> {
        self.checked.get_or_init(|| self.check()).clone()?;
        let options = target_options(model.target).ok_or_else(|| {
            format!(
                "This airfrog-ext can't compile for model {} ({}).",
                model.number, model.target
            )
        })?;
        let dir = tempfile::tempdir().map_err(|e| format!("Can't make a directory: {e}."))?;
        let input = dir.path().join("extension.wasm");
        let output = dir.path().join("extension.aot");
        fs::write(&input, wasm).map_err(|e| format!("Can't write {}: {e}.", input.display()))?;
        let result = self.run(
            Command::new(&self.path)
                .args(options)
                .args(["--xip", TERMINATION_CHECKS, "-o"])
                .arg(&output)
                .arg(&input),
        )?;
        if !result.status.success() {
            return Err(format!(
                "wamrc failed to compile the WASM module for model {} ({}):\n{}{}",
                model.number,
                model.target,
                String::from_utf8_lossy(&result.stdout),
                String::from_utf8_lossy(&result.stderr)
            ));
        }
        fs::read(&output).map_err(|e| format!("Can't read {}: {e}.", output.display()))
    }

    /// Checks the program is wamrc of WAMR version [`WAMR`] with the
    /// termination checks option.
    fn check(&self) -> Result<(), String> {
        let wrong = |what: &str| {
            format!(
                "{} {what}. airfrog-ext requires wamrc {WAMR} with {TERMINATION_CHECKS}, built by airfrog-v2's ci/build-wamrc.sh. Use --wamrc or AIRFROG_WAMRC to select it.",
                self.path.display()
            )
        };
        let version = self.run(Command::new(&self.path).arg("--version"))?;
        let version = String::from_utf8_lossy(&version.stdout);
        let version = version.trim();
        if version != format!("wamrc {WAMR}") {
            return Err(wrong(&format!("is {version:?}")));
        }
        let help = self.run(Command::new(&self.path).arg("--help"))?;
        if !String::from_utf8_lossy(&help.stdout).contains(TERMINATION_CHECKS) {
            return Err(wrong(&format!("doesn't have {TERMINATION_CHECKS}")));
        }
        Ok(())
    }

    fn run(&self, command: &mut Command) -> Result<Output, String> {
        command.output().map_err(|e| {
            format!(
                "Can't run wamrc {}: {e}. Build it with airfrog-v2's ci/build-wamrc.sh and use --wamrc or AIRFROG_WAMRC to select it.",
                self.path.display()
            )
        })
    }
}
