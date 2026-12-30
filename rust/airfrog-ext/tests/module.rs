// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! Tests for the WASM module checks, compiling with wamrc, and packaging and
//! publishing an extension with a WASM module.

use std::fs::{self, File};
use std::io::{Read, Write};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};

use airfrog_ext::image::{Image, MODULE_ALIGN};
use airfrog_ext::meta::Metadata;
use airfrog_ext::module::{self, Module, RAM_MAX};
use airfrog_ext::package;
use airfrog_ext::repository::{LIST, Repository};
use airfrog_ext::wamrc::{MODELS, WAMR, Wamrc, target_options};
use serde_json::{Value, json};
use sha2::{Digest, Sha256};
use tempfile::TempDir;
use url::Url;
use wasm_encoder::{
    CodeSection, ConstExpr, DataSection, EntityType, ExportKind, ExportSection, Function,
    FunctionSection, GlobalSection, GlobalType, ImportSection, Instruction, MemorySection,
    MemoryType, RefType, TableSection, TableType, TypeSection, ValType,
};
use zip::ZipArchive;

const BASE: &str = "https://extensions.example.com/";
const PAGE: u64 = 65536;

// ---------------------------------------------------------------------------
// Test modules
// ---------------------------------------------------------------------------

/// A WASM module, as a linker would write it.
#[derive(Clone)]
struct Wasm {
    imports: Vec<(&'static str, &'static str)>,
    /// Initial and maximum pages.
    memory: Option<(u64, Option<u64>)>,
    heap_base: Option<u32>,
    data_end: Option<u32>,
    data: Vec<(u32, usize)>,
    /// Exports of afx_start under other names.
    exports: Vec<&'static str>,
    /// Exports of functions with these parameters and results.
    typed_exports: Vec<(&'static str, Vec<ValType>, Vec<ValType>)>,
    /// Initial and maximum elements, and whether the table is 64-bit.
    tables: Vec<(u64, Option<u64>, bool)>,
    memory64: bool,
    grows: bool,
}

impl Wasm {
    /// A module the templates' link options would build: 1 page, an 8 KB
    /// stack and 100 bytes of data after it. wasm-ld rounds `__heap_base` up
    /// to 16.
    fn good() -> Self {
        Self {
            imports: vec![("afx", "afx_log"), ("afx", "afx_timer_start")],
            memory: Some((1, Some(1))),
            heap_base: Some(8304),
            data_end: Some(8292),
            data: vec![(8192, 100)],
            exports: vec![],
            typed_exports: vec![],
            tables: vec![],
            memory64: false,
            grows: false,
        }
    }

    fn bytes(&self) -> Vec<u8> {
        let mut module = wasm_encoder::Module::new();
        let mut types = TypeSection::new();
        types.ty().function([], []);
        for (_, params, results) in &self.typed_exports {
            types.ty().function(params.clone(), results.clone());
        }
        module.section(&types);
        let mut imports = ImportSection::new();
        for (from, name) in &self.imports {
            imports.import(from, name, EntityType::Function(0));
        }
        module.section(&imports);
        let mut functions = FunctionSection::new();
        functions.function(0);
        for index in 0..self.typed_exports.len() {
            functions.function(index as u32 + 1);
        }
        module.section(&functions);
        if !self.tables.is_empty() {
            let mut tables = TableSection::new();
            for &(minimum, maximum, table64) in &self.tables {
                tables.table(TableType {
                    element_type: RefType::FUNCREF,
                    table64,
                    minimum,
                    maximum,
                    shared: false,
                });
            }
            module.section(&tables);
        }
        if let Some((minimum, maximum)) = self.memory {
            let mut memories = MemorySection::new();
            memories.memory(MemoryType {
                minimum,
                maximum,
                memory64: self.memory64,
                shared: false,
                page_size_log2: None,
            });
            module.section(&memories);
        }
        let mut globals = GlobalSection::new();
        let mut exports = ExportSection::new();
        let start = self.imports.len() as u32;
        exports.export("afx_start", ExportKind::Func, start);
        for name in &self.exports {
            exports.export(name, ExportKind::Func, start);
        }
        for (index, (name, _, _)) in self.typed_exports.iter().enumerate() {
            exports.export(name, ExportKind::Func, start + 1 + index as u32);
        }
        let stack = GlobalType {
            val_type: ValType::I32,
            mutable: true,
            shared: false,
        };
        globals.global(stack, &ConstExpr::i32_const(8192));
        for (index, (name, value)) in [
            ("__heap_base", self.heap_base),
            ("__data_end", self.data_end),
        ]
        .into_iter()
        .filter_map(|(name, value)| Some((name, value?)))
        .enumerate()
        {
            let ty = GlobalType {
                val_type: ValType::I32,
                mutable: false,
                shared: false,
            };
            globals.global(ty, &ConstExpr::i32_const(value as i32));
            exports.export(name, ExportKind::Global, index as u32 + 1);
        }
        module.section(&globals);
        module.section(&exports);
        let mut code = CodeSection::new();
        let mut function = Function::new([]);
        if self.grows {
            function
                .instruction(&Instruction::I32Const(1))
                .instruction(&Instruction::MemoryGrow(0))
                .instruction(&Instruction::Drop);
        }
        function.instruction(&Instruction::End);
        code.function(&function);
        for (_, _, results) in &self.typed_exports {
            let mut function = Function::new([]);
            for _ in results {
                function.instruction(&Instruction::I32Const(0));
            }
            function.instruction(&Instruction::End);
            code.function(&function);
        }
        module.section(&code);
        if !self.data.is_empty() {
            let mut data = DataSection::new();
            for &(offset, len) in &self.data {
                data.active(0, &ConstExpr::i32_const(offset as i32), vec![7; len]);
            }
            module.section(&data);
        }
        module.finish()
    }
}

// ---------------------------------------------------------------------------
// Module checks
// ---------------------------------------------------------------------------

fn ram(wasm: &Wasm) -> u64 {
    module::check(&wasm.bytes()).unwrap().ram
}

#[test]
fn a_module_linked_as_the_templates_link_is_accepted() {
    assert_eq!(
        module::check(&Wasm::good().bytes()),
        Ok(Module { ram: 8304 })
    );
}

/// RAM is the first memory's initial size, or `__heap_base` rounded up to 8
/// when WAMR shrinks the memory to it.
#[test]
fn ram_is_the_memory_wamr_allocates() {
    let good = Wasm::good();
    let without = |f: fn(&mut Wasm)| {
        let mut wasm = good.clone();
        f(&mut wasm);
        wasm
    };
    assert_eq!(ram(&without(|w| w.heap_base = None)), PAGE);
    assert_eq!(ram(&without(|w| w.data_end = None)), PAGE);
    assert_eq!(ram(&without(|w| w.grows = true)), PAGE);
    // __data_end, rounded up to 16, is over __heap_base.
    assert_eq!(ram(&without(|w| w.data_end = Some(8305))), PAGE);
    let no_memory = without(|w| {
        w.memory = None;
        w.data.clear();
    });
    assert_eq!(ram(&no_memory), 0);
    let two_pages = Wasm {
        memory: Some((2, Some(2))),
        ..good.clone()
    };
    assert_eq!(ram(&two_pages), 8304);
    assert_eq!(
        module::check(
            &Wasm {
                heap_base: None,
                ..two_pages
            }
            .bytes()
        ),
        Err(format!(
            "The WASM module uses {} bytes of RAM. The limit is {RAM_MAX}.",
            2 * PAGE
        ))
    );
}

#[test]
fn a_module_over_64_kb_of_ram_is_refused() {
    let wasm = Wasm {
        memory: Some((2, Some(2))),
        heap_base: Some(65552),
        data_end: Some(65540),
        ..Wasm::good()
    };
    assert_eq!(
        module::check(&wasm.bytes()).unwrap_err(),
        "The WASM module uses 65552 bytes of RAM. The limit is 65536."
    );
    let wasm = Wasm {
        heap_base: Some(65536),
        data_end: Some(65536),
        ..wasm
    };
    assert_eq!(ram(&wasm), 65536);
}

#[test]
fn a_module_whose_memory_can_grow_is_refused() {
    for memory in [(1, None), (1, Some(2))] {
        let wasm = Wasm {
            memory: Some(memory),
            ..Wasm::good()
        };
        assert_eq!(
            module::check(&wasm.bytes()).unwrap_err(),
            "The WASM module's memory must not grow. Link it with --max-memory equal to --initial-memory."
        );
    }
}

#[test]
fn a_module_importing_from_outside_afx_is_refused() {
    let mut wasm = Wasm::good();
    wasm.imports.push(("env", "abort"));
    assert_eq!(
        module::check(&wasm.bytes()).unwrap_err(),
        "The WASM module imports abort from env. It must only import from afx."
    );
}

fn allocator_failure(name: &str) -> String {
    format!("The WASM module must not export {name}.")
}

#[test]
fn a_module_exporting_malloc_or_free_is_refused() {
    for name in ["malloc", "free"] {
        let wasm = Wasm {
            exports: vec![name],
            ..Wasm::good()
        };
        assert_eq!(
            module::check(&wasm.bytes()).unwrap_err(),
            allocator_failure(name)
        );
    }
}

/// WAMR 2.4.5 also uses AssemblyScript's exports as malloc and free, when
/// their types match.
#[test]
fn a_module_exporting_what_wamr_takes_as_malloc_or_free_is_refused() {
    use ValType::I32;
    let typed = |exports: &[(&'static str, &[ValType], &[ValType])]| Wasm {
        typed_exports: exports
            .iter()
            .map(|(name, params, results)| (*name, params.to_vec(), results.to_vec()))
            .collect(),
        ..Wasm::good()
    };
    let new = ("__new", &[I32, I32][..], &[I32][..]);
    for (exports, failure) in [
        (vec![new, ("__retain", &[I32][..], &[I32][..])], "__new"),
        (vec![new, ("__pin", &[I32][..], &[I32][..])], "__new"),
        (vec![("__release", &[I32][..], &[][..])], "__release"),
        (vec![("__unpin", &[I32][..], &[][..])], "__unpin"),
    ] {
        assert_eq!(
            module::check(&typed(&exports).bytes()).unwrap_err(),
            allocator_failure(failure)
        );
    }
    for exports in [
        vec![new],
        vec![new, ("__retain", &[I32, I32][..], &[I32][..])],
        vec![
            ("__new", &[I32][..], &[I32][..]),
            ("__pin", &[I32][..], &[I32][..]),
        ],
        vec![("__release", &[I32][..], &[I32][..])],
        vec![("__unpin", &[][..], &[][..])],
    ] {
        module::check(&typed(&exports).bytes()).unwrap();
    }
}

/// Airfrog calls each `afx_call_*` export with i32 parameters and no
/// result.
#[test]
fn a_module_exporting_a_callback_with_another_type_is_refused() {
    use ValType::{I32, I64};
    let typed = |name: &'static str, params: &[ValType], results: &[ValType]| Wasm {
        typed_exports: vec![(name, params.to_vec(), results.to_vec())],
        ..Wasm::good()
    };
    for (wasm, failure) in [
        (
            typed("afx_call_timer", &[I32, I32], &[]),
            "afx_call_timer must take 3 i32 parameters",
        ),
        (
            typed("afx_call_timer", &[I32, I32, I64], &[]),
            "afx_call_timer must take 3 i32 parameters",
        ),
        (
            typed("afx_call_socket", &[I32; 7], &[I32]),
            "afx_call_socket must take 7 i32 parameters",
        ),
        (
            typed("afx_start", &[I32], &[]),
            "afx_start must take no parameters",
        ),
    ] {
        assert_eq!(
            module::check(&wasm.bytes()).unwrap_err(),
            format!("The WASM module's {failure} and return nothing.")
        );
    }
    module::check(&typed("afx_call_done", &[I32; 5], &[]).bytes()).unwrap();
}

#[test]
fn tables_count_towards_ram() {
    let wasm = Wasm {
        tables: vec![(10, Some(10), false), (0, Some(0), false)],
        ..Wasm::good()
    };
    assert_eq!(ram(&wasm), 8304 + 24 + 4 * 10 + 24);
    let wasm = Wasm {
        tables: vec![(15000, Some(15000), false)],
        ..Wasm::good()
    };
    assert_eq!(
        module::check(&wasm.bytes()).unwrap_err(),
        "The WASM module uses 68328 bytes of RAM. The limit is 65536."
    );
}

#[test]
fn a_module_whose_table_can_grow_is_refused() {
    for table in [(1, None, false), (1, Some(2), false)] {
        let wasm = Wasm {
            tables: vec![table],
            ..Wasm::good()
        };
        assert_eq!(
            module::check(&wasm.bytes()).unwrap_err(),
            "The WASM module's table must not grow. Link it without --growable-table."
        );
    }
}

#[test]
fn a_module_with_64_bit_memory_is_refused() {
    let wasm = Wasm {
        memory64: true,
        memory: Some((1 << 48, Some(1 << 48))),
        ..Wasm::good()
    };
    assert_eq!(
        module::check(&wasm.bytes()).unwrap_err(),
        "The WASM module's memory must be 32-bit."
    );
}

#[test]
fn sizes_past_u64_dont_panic() {
    let wasm = Wasm {
        tables: vec![(u64::MAX / 2, Some(u64::MAX / 2), true)],
        ..Wasm::good()
    };
    assert_eq!(
        module::check(&wasm.bytes()).unwrap_err(),
        "The WASM module uses more than 65536 bytes of RAM."
    );
}

/// Every byte of a module changed to each of a few values. The checks
/// return without panicking.
#[test]
fn a_damaged_module_doesnt_panic() {
    let wasm = Wasm {
        tables: vec![(2, Some(2), false)],
        typed_exports: vec![("__release", vec![ValType::I32], vec![])],
        ..Wasm::good()
    }
    .bytes();
    for at in 0..wasm.len() {
        for value in [0x00, 0x01, 0x7f, 0x80, 0xff] {
            let mut damaged = wasm.clone();
            damaged[at] = value;
            let _ = module::check(&damaged);
        }
    }
}

#[test]
fn a_module_over_1_mib_is_refused() {
    let wasm = vec![0; 1024 * 1024 + 1];
    assert_eq!(
        module::check(&wasm).unwrap_err(),
        "The WASM module is 1048577 bytes. The limit is 1048576."
    );
}

#[test]
fn a_module_with_data_outside_its_memory_is_refused() {
    let wasm = Wasm {
        data: vec![(8250, 100)],
        ..Wasm::good()
    };
    assert_eq!(
        module::check(&wasm.bytes()).unwrap_err(),
        "The WASM module's data at 8250 to 8350 is outside its 8304 bytes of memory."
    );
}

#[test]
fn a_file_that_isnt_a_module_is_refused() {
    for bytes in [&b""[..], b"\0asm", b"not wasm", &Wasm::good().bytes()[..20]] {
        let error = module::check(bytes).unwrap_err();
        assert!(
            error.starts_with("Invalid WASM module (") && error.ends_with(")."),
            "{error}"
        );
    }
}

#[test]
fn a_component_is_refused() {
    assert_eq!(
        module::check(b"\0asm\x0d\x00\x01\x00").unwrap_err(),
        "The WASM module must be a core module not a component."
    );
}

// ---------------------------------------------------------------------------
// wamrc
// ---------------------------------------------------------------------------

/// A wamrc that writes its options, other than the input and output, as the
/// compiled module. `version` is the output of --version and `help` the
/// output of --help. With `fail`, compiling fails.
fn fake_wamrc(dir: &Path, version: &str, help: &str, fail: bool) -> Wamrc {
    let path = dir.join("wamrc");
    let compile = if fail {
        "echo 'WASM module load failed' >&2; exit 1"
    } else {
        r#"out=""; options=""
    while [ $# -gt 0 ]; do
        case "$1" in
            -o) out="$2"; shift ;;
            *.wasm) ;;
            *) options="${options} $1" ;;
        esac
        shift
    done
    printf 'aot%s' "${options}" > "${out}""#
    };
    write_script(
        &path,
        &format!(
            "#!/bin/sh\ncase \"$1\" in\n--version) echo '{version}' ;;\n--help) echo '{help}'; exit 1 ;;\n*)\n    {compile} ;;\nesac\n"
        ),
    );
    Wamrc::new(path)
}

/// Writes the executable script at `path` from a `sh` child. Tests run in
/// parallel threads, and a process another test starts inherits any file this
/// process has open for writing until it execs. Linux won't run a file that is
/// open for writing ("Text file busy"), so this process never opens it.
fn write_script(path: &Path, script: &str) {
    let mut sh = Command::new("sh")
        .args(["-c", "cat > \"$0\" && chmod 755 \"$0\""])
        .arg(path)
        .stdin(Stdio::piped())
        .spawn()
        .unwrap();
    sh.stdin
        .take()
        .unwrap()
        .write_all(script.as_bytes())
        .unwrap();
    assert!(sh.wait().unwrap().success());
}

fn wamrc(dir: &Path) -> Wamrc {
    fake_wamrc(
        dir,
        &format!("wamrc {WAMR}"),
        "  --enable-termination-checks",
        false,
    )
}

/// The module the fake wamrc writes for `target`.
fn compiled(target: &str) -> Vec<u8> {
    let mut module = b"aot".to_vec();
    for option in target_options(target)
        .unwrap()
        .iter()
        .chain(&["--xip", "--enable-termination-checks"])
    {
        module.push(b' ');
        module.extend_from_slice(option.as_bytes());
    }
    module
}

#[test]
fn every_model_has_wamrc_options() {
    assert!(!MODELS.is_empty());
    for model in MODELS {
        assert!(target_options(model.target).is_some(), "{model:?}");
    }
    assert_eq!(MODELS[0].number, 1);
    assert_eq!(MODELS[0].target, "esp32c3");
}

#[test]
fn wamrc_compiles_with_each_models_options() {
    let dir = TempDir::new().unwrap();
    let wamrc = wamrc(dir.path());
    for &model in MODELS {
        assert_eq!(
            wamrc.compile(&Wasm::good().bytes(), model).unwrap(),
            compiled(model.target)
        );
    }
    let c3 = String::from_utf8(compiled("esp32c3")).unwrap();
    assert_eq!(
        c3,
        "aot --target=riscv32 --target-abi=ilp32 --cpu=generic-rv32 --cpu-features=+m,+c --xip --enable-termination-checks"
    );
    let s3 = String::from_utf8(compiled("esp32s3")).unwrap();
    assert_eq!(
        s3,
        "aot --target=xtensa --cpu=esp32s3 --mllvm=-mtext-section-literals --enable-builtin-intrinsics=i64.common,f64.common --xip --enable-termination-checks"
    );
}

#[test]
fn another_wamrc_is_refused() {
    let dir = TempDir::new().unwrap();
    let wasm = Wasm::good().bytes();
    let required = |what: String| {
        format!(
            "wamrc {WAMR} with --enable-termination-checks is required ({what}). Use --wamrc or AIRFROG_WAMRC to select it."
        )
    };
    let path = dir.path().join("wamrc");
    let wrong = fake_wamrc(
        dir.path(),
        "wamrc 2.4.4",
        "  --enable-termination-checks",
        false,
    );
    assert_eq!(
        wrong.compile(&wasm, MODELS[0]).unwrap_err(),
        required(format!("{} is \"wamrc 2.4.4\"", path.display()))
    );
    let unpatched = fake_wamrc(dir.path(), &format!("wamrc {WAMR}"), "  --xip", false);
    assert_eq!(
        unpatched.compile(&wasm, MODELS[0]).unwrap_err(),
        required(format!(
            "{} doesn't have --enable-termination-checks",
            path.display()
        ))
    );
    let missing = Wamrc::new(dir.path().join("missing"));
    let error = missing.compile(&wasm, MODELS[0]).unwrap_err();
    assert!(
        error.starts_with("Can't run wamrc (")
            && error.ends_with("). Use --wamrc or AIRFROG_WAMRC to select it."),
        "{error}"
    );
}

#[test]
fn a_wamrc_failure_is_reported() {
    let dir = TempDir::new().unwrap();
    let failing = fake_wamrc(
        dir.path(),
        &format!("wamrc {WAMR}"),
        "  --enable-termination-checks",
        true,
    );
    assert_eq!(
        failing
            .compile(&Wasm::good().bytes(), MODELS[0])
            .unwrap_err(),
        "wamrc failed to compile the WASM module for model 1 (esp32c3):\nWASM module load failed\n"
    );
}

// ---------------------------------------------------------------------------
// Extension images
// ---------------------------------------------------------------------------

fn metadata() -> Value {
    json!({
        "name": "hello",
        "display_name": "Hello",
        "version": "1.0.0",
        "description": "Says hello",
        "author": "Ada Lovelace",
        "contact": "https://github.com/ada",
        "source": "https://github.com/ada/hello",
        "homepage": "https://ada.github.io/hello/about/",
        "license": "MIT",
        "firmware": [],
        "build_output": "build/hello.wasm",
        "ui": "https://ada.github.io/hello/"
    })
}

fn text(value: &Value) -> Vec<u8> {
    serde_json::to_vec_pretty(value).unwrap()
}

fn u32_at(bytes: &[u8], offset: usize) -> usize {
    u32::from_le_bytes(bytes[offset..offset + 4].try_into().unwrap()) as usize
}

fn hex(bytes: &[u8]) -> String {
    Sha256::digest(bytes)
        .iter()
        .map(|b| format!("{b:02x}"))
        .collect()
}

/// Checks `image` is `metadata` and `module` for `model`, with the module
/// at the next multiple of 4 after the metadata.
fn check_image(image: &[u8], model: u16, metadata: &[u8], module: &[u8]) {
    assert_eq!(&image[0..4], b"AFXI");
    assert_eq!(&image[4..6], &model.to_le_bytes(), "model");
    assert_eq!(&image[8..11], &WAMR.0, "wamr");
    let (metadata_offset, metadata_len) = (u32_at(image, 12), u32_at(image, 16));
    assert_eq!(
        &image[metadata_offset..metadata_offset + metadata_len],
        metadata
    );
    let end = metadata_offset + metadata_len;
    let (module_offset, module_len) = (u32_at(image, 20), u32_at(image, 24));
    assert_eq!(module_offset % 4, 0);
    assert!(module_offset >= end && module_offset < end + 4);
    assert!(image[end..module_offset].iter().all(|&b| b == 0), "padding");
    assert_eq!(module_len, module.len());
    assert_eq!(&image[module_offset..], module);
}

/// The module starts 4-byte aligned, after zeros, whatever the metadata's
/// length.
#[test]
fn a_module_starts_4_byte_aligned() {
    assert_eq!(MODULE_ALIGN, 4);
    for pad in 0..4 {
        let mut bytes = text(&metadata());
        bytes.extend(std::iter::repeat_n(b' ', pad));
        let metadata = Metadata::parse(bytes.clone()).unwrap();
        let image = Image::new(1, WAMR, &metadata, b"module");
        check_image(&image.bytes, 1, &bytes, b"module");
    }
}

// ---------------------------------------------------------------------------
// Packaging
// ---------------------------------------------------------------------------

/// A project directory with `value` as its extension metadata and `wasm` at
/// its build_output.
fn project(value: &Value, wasm: &[u8]) -> TempDir {
    let dir = TempDir::new().unwrap();
    fs::write(dir.path().join("extension-meta.json"), text(value)).unwrap();
    fs::create_dir(dir.path().join("build")).unwrap();
    fs::write(dir.path().join("build/hello.wasm"), wasm).unwrap();
    dir
}

fn entries(path: &Path) -> Vec<(String, Vec<u8>)> {
    let mut zip = ZipArchive::new(File::open(path).unwrap()).unwrap();
    let mut entries: Vec<_> = (0..zip.len())
        .map(|i| {
            let mut entry = zip.by_index(i).unwrap();
            let mut bytes = Vec::new();
            entry.read_to_end(&mut bytes).unwrap();
            (entry.name().unwrap().into_owned(), bytes)
        })
        .collect();
    entries.sort();
    entries
}

#[test]
fn a_package_contains_the_metadata_the_module_and_an_image_for_each_model() {
    let wasm = Wasm::good().bytes();
    let dir = project(&metadata(), &wasm);
    let tools = TempDir::new().unwrap();
    let path = package::package(dir.path(), &wamrc(tools.path())).unwrap();
    let entries = entries(&path);
    let mut names = vec![
        "extension-meta.json".to_owned(),
        "extension.wasm".to_owned(),
    ];
    for model in MODELS {
        names.push(format!("images/model-{}-wamr-{WAMR}.bin", model.number));
    }
    assert_eq!(
        entries.iter().map(|(n, _)| n.clone()).collect::<Vec<_>>(),
        names
    );
    assert_eq!(entries[0].1, text(&metadata()));
    assert_eq!(entries[1].1, wasm);
    for (model, (_, image)) in MODELS.iter().zip(&entries[2..]) {
        check_image(
            image,
            model.number,
            &text(&metadata()),
            &compiled(model.target),
        );
    }
    let (read, module) = package::read(&path).unwrap();
    assert_eq!(read.name, "hello");
    assert_eq!(module, Some(wasm));
}

#[test]
fn a_module_failing_a_check_isnt_packaged() {
    let mut wasm = Wasm::good();
    wasm.imports.push(("wasi_snapshot_preview1", "fd_write"));
    let dir = project(&metadata(), &wasm.bytes());
    let tools = TempDir::new().unwrap();
    assert_eq!(
        package::package(dir.path(), &wamrc(tools.path())).unwrap_err(),
        "The WASM module imports fd_write from wasi_snapshot_preview1. It must only import from afx."
    );
    assert!(!dir.path().join("hello-1.0.0.afx").exists());
}

#[test]
fn a_missing_build_output_isnt_packaged() {
    let dir = project(&metadata(), b"");
    fs::remove_file(dir.path().join("build/hello.wasm")).unwrap();
    let tools = TempDir::new().unwrap();
    let error = package::package(dir.path(), &wamrc(tools.path())).unwrap_err();
    assert!(
        error.starts_with(&format!(
            "Can't read {}: ",
            dir.path().join("build/hello.wasm").display()
        )),
        "{error}"
    );
}

/// An extension without a module doesn't run wamrc.
#[test]
fn an_extension_without_a_module_doesnt_need_wamrc() {
    let dir = TempDir::new().unwrap();
    let mut value = metadata();
    value.as_object_mut().unwrap().remove("build_output");
    fs::write(dir.path().join("extension-meta.json"), text(&value)).unwrap();
    let wamrc = Wamrc::new(dir.path().join("missing"));
    let path = package::package(dir.path(), &wamrc).unwrap();
    assert_eq!(package::read(&path).unwrap().1, None);
}

fn zip_of(path: &Path, files: &[(&str, &[u8])]) {
    let mut zip = zip::ZipWriter::new(File::create(path).unwrap());
    for (name, bytes) in files {
        zip.start_file(*name, zip::write::SimpleFileOptions::default())
            .unwrap();
        zip.write_all(bytes).unwrap();
    }
    zip.finish().unwrap();
}

#[test]
fn a_package_needs_a_module_exactly_when_it_has_build_output() {
    let dir = TempDir::new().unwrap();
    let path = dir.path().join("hello-1.0.0.afx");
    let with = text(&metadata());
    zip_of(&path, &[("extension-meta.json", &with)]);
    assert_eq!(
        package::read(&path).unwrap_err(),
        format!(
            "{} doesn't contain extension.wasm, which its extension-meta.json build_output requires.",
            path.display()
        )
    );
    let mut value = metadata();
    value.as_object_mut().unwrap().remove("build_output");
    zip_of(
        &path,
        &[
            ("extension-meta.json", &text(&value)),
            ("extension.wasm", b"\0asm"),
        ],
    );
    assert_eq!(
        package::read(&path).unwrap_err(),
        format!(
            "{} contains extension.wasm but its extension-meta.json doesn't have build_output.",
            path.display()
        )
    );
}

/// A package's entries are read up to their limits, whatever the zip file
/// states.
#[test]
fn a_package_entry_over_its_limit_isnt_read() {
    let dir = TempDir::new().unwrap();
    let path = dir.path().join("hello-1.0.0.afx");
    let big = vec![0; 1024 * 1024 + 1];
    zip_of(
        &path,
        &[
            ("extension-meta.json", &text(&metadata())),
            ("extension.wasm", &big),
        ],
    );
    assert!(fs::metadata(&path).unwrap().len() < 10_000);
    assert_eq!(
        package::read(&path).unwrap_err(),
        "The WASM module is 1048577 bytes. The limit is 1048576."
    );
    let mut meta = text(&metadata());
    meta.resize(5000, b' ');
    zip_of(&path, &[("extension-meta.json", &meta)]);
    assert_eq!(
        package::read(&path).unwrap_err(),
        "extension-meta.json is 5000 bytes. The limit is 2048."
    );
}

// ---------------------------------------------------------------------------
// Publishing
// ---------------------------------------------------------------------------

fn repository() -> TempDir {
    let dir = TempDir::new().unwrap();
    fs::write(
        dir.path().join(LIST),
        r#"{"type": "extensions", "version": 1, "extensions": {}}"#,
    )
    .unwrap();
    dir
}

/// Publish keeps the metadata and the module, discards the package's images
/// and compiles the module for every model.
#[test]
fn publish_compiles_the_module_for_every_model() {
    let wasm = Wasm::good().bytes();
    let dir = TempDir::new().unwrap();
    let path = dir.path().join("hello-1.0.0.afx");
    zip_of(
        &path,
        &[
            ("extension-meta.json", &text(&metadata())),
            ("extension.wasm", &wasm),
            ("images/model-1-wamr-2.4.5.bin", b"the author's image"),
        ],
    );
    let (metadata, module) = package::read(&path).unwrap();
    let repo_dir = repository();
    let tools = TempDir::new().unwrap();
    let mut repository = Repository::open(repo_dir.path()).unwrap();
    repository
        .publish(
            &metadata,
            module.as_deref(),
            &Url::parse(BASE).unwrap(),
            &wamrc(tools.path()),
        )
        .unwrap();
    repository.save().unwrap();

    let root = repo_dir.path();
    assert_eq!(
        fs::read(root.join("hello/1.0.0/extension.wasm")).unwrap(),
        wasm
    );
    assert_eq!(
        fs::read(root.join("hello/1.0.0/extension-meta.json")).unwrap(),
        metadata.bytes
    );
    let mut images = Vec::new();
    for model in MODELS {
        let path = format!("hello/1.0.0/wamr-{WAMR}/model-{}.bin", model.number);
        let image = fs::read(root.join(&path)).unwrap();
        check_image(
            &image,
            model.number,
            &metadata.bytes,
            &compiled(model.target),
        );
        images.push(json!({
            "model": model.number,
            "wamr": WAMR.to_string(),
            "url": format!("{BASE}{path}"),
            "size": image.len(),
            "sha256": hex(&image),
        }));
    }
    let list: Value = serde_json::from_slice(&fs::read(root.join(LIST)).unwrap()).unwrap();
    assert_eq!(
        list["extensions"]["hello"]["versions"][0]["images"],
        Value::Array(images)
    );
}

#[test]
fn a_module_failing_a_check_isnt_published() {
    let wasm = Wasm {
        exports: vec!["malloc"],
        ..Wasm::good()
    };
    let repo_dir = repository();
    let tools = TempDir::new().unwrap();
    let metadata = Metadata::parse(text(&metadata())).unwrap();
    let mut repository = Repository::open(repo_dir.path()).unwrap();
    assert!(
        repository
            .publish(
                &metadata,
                Some(&wasm.bytes()),
                &Url::parse(BASE).unwrap(),
                &wamrc(tools.path()),
            )
            .unwrap_err()
            .starts_with("The WASM module must not export malloc.")
    );
    assert!(!repo_dir.path().join("hello").exists());
    assert_eq!(repository.list.version, 1);
}

/// Publish compiles every stored module without images for this
/// airfrog-ext's WAMR version, depublished or not, and leaves the other
/// versions' images.
#[test]
fn publish_compiles_stored_modules_for_this_wamr_version() {
    let repo_dir = repository();
    let root = repo_dir.path();
    let tools = TempDir::new().unwrap();
    let wamrc = wamrc(tools.path());
    let url = Url::parse(BASE).unwrap();
    let mut repository = Repository::open(root).unwrap();
    let hello = Metadata::parse(text(&metadata())).unwrap();
    repository
        .publish(&hello, Some(&Wasm::good().bytes()), &url, &wamrc)
        .unwrap();
    let mut ui_only = metadata();
    ui_only.as_object_mut().unwrap().remove("build_output");
    ui_only["name"] = json!("ui-only");
    let ui_only = Metadata::parse(text(&ui_only)).unwrap();
    repository.publish(&ui_only, None, &url, &wamrc).unwrap();
    repository.depublish("hello").unwrap();
    repository.save().unwrap();

    // As if hello 1.0.0 had been published by an airfrog-ext with WAMR 2.4.4.
    let mut list: Value = serde_json::from_slice(&fs::read(root.join(LIST)).unwrap()).unwrap();
    let older = json!([{
        "model": 1,
        "wamr": "2.4.4",
        "url": format!("{BASE}hello/1.0.0/wamr-2.4.4/model-1.bin"),
        "size": 3,
        "sha256": hex(b"old"),
    }]);
    list["extensions"]["hello"]["versions"][0]["images"] = older.clone();
    fs::write(root.join(LIST), serde_json::to_vec(&list).unwrap()).unwrap();
    fs::remove_dir_all(root.join(format!("hello/1.0.0/wamr-{WAMR}"))).unwrap();
    let ui_only_images = list["extensions"]["ui-only"]["versions"][0]["images"].clone();

    let mut repository = Repository::open(root).unwrap();
    let mut other = metadata();
    other.as_object_mut().unwrap().remove("build_output");
    other["name"] = json!("other");
    let other = Metadata::parse(text(&other)).unwrap();
    repository.publish(&other, None, &url, &wamrc).unwrap();
    repository.save().unwrap();

    let list: Value = serde_json::from_slice(&fs::read(root.join(LIST)).unwrap()).unwrap();
    let mut expected = older.as_array().unwrap().clone();
    for model in MODELS {
        let path = format!("hello/1.0.0/wamr-{WAMR}/model-{}.bin", model.number);
        let image = fs::read(root.join(&path)).unwrap();
        check_image(&image, model.number, &hello.bytes, &compiled(model.target));
        expected.push(json!({
            "model": model.number,
            "wamr": WAMR.to_string(),
            "url": format!("{BASE}{path}"),
            "size": image.len(),
            "sha256": hex(&image),
        }));
    }
    assert_eq!(
        list["extensions"]["hello"]["versions"][0]["images"],
        Value::Array(expected)
    );
    assert_eq!(
        list["extensions"]["ui-only"]["versions"][0]["images"],
        ui_only_images
    );
}

/// A version published without `homepage` is still compiled.
#[test]
fn publish_compiles_a_stored_module_without_a_homepage() {
    let repo_dir = repository();
    let root = repo_dir.path();
    let tools = TempDir::new().unwrap();
    let wamrc = wamrc(tools.path());
    let url = Url::parse(BASE).unwrap();
    let mut repository = Repository::open(root).unwrap();
    let hello = Metadata::parse(text(&metadata())).unwrap();
    repository
        .publish(&hello, Some(&Wasm::good().bytes()), &url, &wamrc)
        .unwrap();
    repository.save().unwrap();

    // As if hello 1.0.0 had been published without `homepage`, by an
    // airfrog-ext with another WAMR version.
    let mut old = metadata();
    old.as_object_mut().unwrap().remove("homepage");
    fs::write(root.join("hello/1.0.0/extension-meta.json"), text(&old)).unwrap();
    let mut list: Value = serde_json::from_slice(&fs::read(root.join(LIST)).unwrap()).unwrap();
    let version = &mut list["extensions"]["hello"]["versions"][0];
    version["metadata"] = old;
    version["images"] = json!([]);
    fs::write(root.join(LIST), serde_json::to_vec(&list).unwrap()).unwrap();

    let mut repository = Repository::open(root).unwrap();
    let mut other = metadata();
    other.as_object_mut().unwrap().remove("build_output");
    other["name"] = json!("other");
    let other = Metadata::parse(text(&other)).unwrap();
    repository.publish(&other, None, &url, &wamrc).unwrap();
    repository.save().unwrap();

    let list: Value = serde_json::from_slice(&fs::read(root.join(LIST)).unwrap()).unwrap();
    assert_eq!(
        list["extensions"]["hello"]["versions"][0]["images"]
            .as_array()
            .unwrap()
            .len(),
        MODELS.len()
    );
}

// ---------------------------------------------------------------------------
// The real wamrc
// ---------------------------------------------------------------------------

/// wamrc from `ci/build-wamrc.sh`, or AIRFROG_WAMRC.
fn real_wamrc() -> PathBuf {
    std::env::var_os("AIRFROG_WAMRC").map_or_else(
        || Path::new(env!("CARGO_MANIFEST_DIR")).join("../../build/wamrc/wamrc"),
        PathBuf::from,
    )
}

#[test]
#[ignore = "requires wamrc from airfrog-v2's ci/build-wamrc.sh"]
fn the_real_wamrc_compiles_for_every_model() {
    let dir = project(&metadata(), &Wasm::good().bytes());
    let path = package::package(dir.path(), &Wamrc::new(real_wamrc())).unwrap();
    let entries = entries(&path);
    for (model, (_, image)) in MODELS.iter().zip(&entries[2..]) {
        let offset = u32_at(image, 20);
        assert_eq!(&image[4..6], &model.number.to_le_bytes());
        assert_eq!(&image[offset..offset + 4], b"\0aot", "{model:?}");
    }
}
