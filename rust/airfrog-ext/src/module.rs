// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! The checks of an extension's WASM module.

use wasmparser::{
    ConstExpr, DataKind, Encoding, ExternalKind, FuncType, GlobalType, MemoryType, Operator,
    Parser, Payload, TableType, TypeRef, ValType,
};

/// The import module of every import.
pub const IMPORT_MODULE: &str = "afx";

/// The most RAM a module can use, in bytes.
pub const RAM_MAX: u64 = 64 * 1024;

/// The largest WASM module, in bytes. A module's extension image must fit
/// Airfrog's 640 KB of extension images.
pub const WASM_MAX: u64 = 1024 * 1024;

const PAGE: u64 = 64 * 1024;

/// Each export Airfrog calls and its number of i32 parameters. None has a
/// result. Airfrog's `runtime.c` doesn't start a module that exports one with
/// another type.
const EXPORTS: [(&str, usize); 7] = [
    ("afx_start", 0),
    ("afx_call_timer", 3),
    ("afx_call_target", 3),
    ("afx_call_done", 5),
    ("afx_call_command", 5),
    ("afx_call_disconnect", 3),
    ("afx_call_socket", 7),
];

/// WAMR's table instance on a 32-bit chip: a 24-byte header, then 4 bytes
/// per element (`WASMTableInstance` in WAMR's `wasm_runtime.h`).
const TABLE_HEAD: u64 = 24;
const TABLE_ELEMENT: u64 = 4;

/// A module that passed the checks.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Module {
    /// The RAM WAMR allocates for the module's memory and tables, in bytes.
    pub ram: u64,
}

/// The parts of a module the checks read.
#[derive(Default)]
struct Parts<'a> {
    /// Each import's module and name.
    imports: Vec<(&'a str, &'a str)>,
    types: Vec<FuncType>,
    /// Each imported function's type.
    imported_functions: Vec<u32>,
    /// Each function's type, after the imported functions.
    functions: Vec<u32>,
    memories: Vec<MemoryType>,
    tables: Vec<TableType>,
    imported_globals: u32,
    globals: Vec<(GlobalType, ConstExpr<'a>)>,
    exports: Vec<(&'a str, ExternalKind, u32)>,
    data: Vec<(u64, u64)>,
    uses_memory_size_or_grow: bool,
    component: bool,
}

/// Checks the WASM module in `wasm`.
pub fn check(wasm: &[u8]) -> Result<Module, String> {
    if wasm.len() as u64 > WASM_MAX {
        return Err(too_large(wasm.len() as u64));
    }
    let parts = parse(wasm).map_err(|e| format!("The WASM module isn't valid: {e}."))?;
    if parts.component {
        return Err("The WASM module is a component. Build a core module.".into());
    }
    if let Some((module, name)) = parts.imports.iter().find(|(m, _)| *m != IMPORT_MODULE) {
        return Err(format!(
            "The WASM module imports {name} from {module}. A module imports only from {IMPORT_MODULE}."
        ));
    }
    if let Some((name, params)) = parts.mistyped_export() {
        let params = match params {
            0 => "without parameters".to_string(),
            n => format!("with {n} i32 parameters"),
        };
        return Err(format!(
            "The WASM module exports {name} with another type. Airfrog calls it {params} and without a result."
        ));
    }
    if let Some(name) = parts.allocator() {
        return Err(format!(
            "The WASM module exports {name}. WAMR would use it to manage the memory of the data Airfrog passes to callbacks."
        ));
    }
    if parts.memories.iter().any(|m| m.memory64) {
        return Err("The WASM module's memory is 64-bit. Build it with 32-bit memory.".into());
    }
    if parts
        .memories
        .iter()
        .any(|m| m.maximum.is_none_or(|max| max > m.initial))
    {
        return Err("The WASM module's memory can grow. Link it with --max-memory equal to --initial-memory.".into());
    }
    if parts
        .tables
        .iter()
        .any(|t| t.maximum.is_none_or(|max| max > t.initial))
    {
        return Err("The WASM module's table can grow. Link it without --growable-table.".into());
    }
    let memory = parts.memory().ok_or_else(over_limit)?;
    if let Some(&(start, len)) = parts
        .data
        .iter()
        .find(|(start, len)| start.saturating_add(*len) > memory)
    {
        return Err(format!(
            "The WASM module's data at {start} to {} is outside its {memory} bytes of memory.",
            start.saturating_add(len)
        ));
    }
    let ram = parts
        .tables()
        .and_then(|tables| memory.checked_add(tables))
        .ok_or_else(over_limit)?;
    if ram > RAM_MAX {
        return Err(format!(
            "The WASM module uses {ram} bytes of RAM. The limit is {RAM_MAX}."
        ));
    }
    Ok(Module { ram })
}

/// The failure for a WASM module of `len` bytes, over the limit.
pub fn too_large(len: u64) -> String {
    format!("The WASM module is {len} bytes. The limit is {WASM_MAX}.")
}

fn over_limit() -> String {
    format!("The WASM module uses more than {RAM_MAX} bytes of RAM.")
}

fn parse(wasm: &[u8]) -> wasmparser::Result<Parts<'_>> {
    let mut parts = Parts::default();
    for payload in Parser::new(0).parse_all(wasm) {
        match payload? {
            Payload::Version {
                encoding: Encoding::Component,
                ..
            } => parts.component = true,
            Payload::TypeSection(reader) => {
                for ty in reader.into_iter_err_on_gc_types() {
                    parts.types.push(ty?);
                }
            }
            Payload::ImportSection(reader) => {
                for import in reader.into_imports() {
                    let import = import?;
                    parts.imports.push((import.module, import.name));
                    match import.ty {
                        TypeRef::Func(ty) | TypeRef::FuncExact(ty) => {
                            parts.imported_functions.push(ty);
                        }
                        TypeRef::Memory(memory) => parts.memories.push(memory),
                        TypeRef::Table(table) => parts.tables.push(table),
                        TypeRef::Global(_) => parts.imported_globals += 1,
                        TypeRef::Tag(_) => {}
                    }
                }
            }
            Payload::FunctionSection(reader) => {
                for ty in reader {
                    parts.functions.push(ty?);
                }
            }
            Payload::TableSection(reader) => {
                for table in reader {
                    parts.tables.push(table?.ty);
                }
            }
            Payload::MemorySection(reader) => {
                for memory in reader {
                    parts.memories.push(memory?);
                }
            }
            Payload::GlobalSection(reader) => {
                for global in reader {
                    let global = global?;
                    parts.globals.push((global.ty, global.init_expr));
                }
            }
            Payload::ExportSection(reader) => {
                for export in reader {
                    let export = export?;
                    parts.exports.push((export.name, export.kind, export.index));
                }
            }
            Payload::DataSection(reader) => {
                for data in reader {
                    let data = data?;
                    if let DataKind::Active {
                        memory_index: 0,
                        offset_expr,
                    } = data.kind
                        && let Some(start) = i32_const(&offset_expr)
                    {
                        parts.data.push((start.into(), data.data.len() as u64));
                    }
                }
            }
            Payload::CodeSectionEntry(body) => {
                let mut operators = body.get_operators_reader()?;
                while !operators.eof() {
                    if let Operator::MemorySize { .. } | Operator::MemoryGrow { .. } =
                        operators.read()?
                    {
                        parts.uses_memory_size_or_grow = true;
                    }
                }
            }
            _ => {}
        }
    }
    Ok(parts)
}

impl Parts<'_> {
    /// The export WAMR would use as the module's malloc or free, or an
    /// export named `malloc` or `free`. WAMR 2.4.5's `load_from_sections()`
    /// in `wasm_loader.c` uses as malloc a defined function exported as
    /// `__new` with type (i32, i32) -> i32 when one exported as `__retain` or
    /// `__pin` has type i32 -> i32, and as free one exported as `__release`
    /// or `__unpin` with type i32 -> ().
    fn allocator(&self) -> Option<&str> {
        use ValType::I32;
        if let Some(&(name, _, _)) = self
            .exports
            .iter()
            .find(|(name, _, _)| matches!(*name, "malloc" | "free"))
        {
            return Some(name);
        }
        let exported = |name: &str, params: &[ValType], results: &[ValType]| {
            self.exports.iter().any(|&(n, kind, index)| {
                n == name
                    && kind == ExternalKind::Func
                    && self
                        .defined_function_type(index)
                        .is_some_and(|ty| ty.params() == params && ty.results() == results)
            })
        };
        if exported("__new", &[I32, I32], &[I32])
            && (exported("__retain", &[I32], &[I32]) || exported("__pin", &[I32], &[I32]))
        {
            return Some("__new");
        }
        ["__release", "__unpin"]
            .into_iter()
            .find(|name| exported(name, &[I32], &[]))
    }

    /// An export Airfrog calls whose type isn't the type Airfrog calls it
    /// with, and that type's parameter count.
    fn mistyped_export(&self) -> Option<(&str, usize)> {
        EXPORTS.into_iter().find(|&(name, params)| {
            self.exports.iter().any(|&(n, kind, index)| {
                n == name
                    && kind == ExternalKind::Func
                    && self.function_type(index).is_none_or(|ty| {
                        ty.params() != vec![ValType::I32; params] || !ty.results().is_empty()
                    })
            })
        })
    }

    /// The type of function `index`, imported or defined.
    fn function_type(&self, index: u32) -> Option<&FuncType> {
        match self.imported_functions.get(usize::try_from(index).ok()?) {
            Some(&ty) => self.types.get(usize::try_from(ty).ok()?),
            None => self.defined_function_type(index),
        }
    }

    /// The type of function `index`, when the module defines it.
    fn defined_function_type(&self, index: u32) -> Option<&FuncType> {
        let imported = u32::try_from(self.imported_functions.len()).ok()?;
        let defined = index.checked_sub(imported)?;
        let ty = *self.functions.get(usize::try_from(defined).ok()?)?;
        self.types.get(usize::try_from(ty).ok()?)
    }

    /// The bytes WAMR allocates for the memories, or `None` past `u64`.
    /// WAMR shrinks the first memory to `__heap_base`, rounded up to 8, when
    /// the module:
    /// - exports `__heap_base` and `__data_end`, constant i32 globals, with
    ///   `__data_end`, rounded up to 16, at most `__heap_base`
    /// - doesn't use memory.size or memory.grow
    /// - has an initial size of at least that
    ///
    /// `wasm_loader.c`'s `load_from_sections()` in WAMR does this.
    fn memory(&self) -> Option<u64> {
        let mut sizes = self.memories.iter().map(|m| m.initial.checked_mul(PAGE));
        let first = sizes.next().unwrap_or(Some(0))?;
        let rest = sizes.try_fold(0u64, |sum, size| sum.checked_add(size?))?;
        let heap_base = self.exported_const("__heap_base");
        let data_end = self.exported_const("__data_end");
        let shrunk = match (heap_base, data_end) {
            (Some(heap_base), Some(data_end))
                if !self.uses_memory_size_or_grow && data_end.next_multiple_of(16) <= heap_base =>
            {
                Some(heap_base.next_multiple_of(8)).filter(|&shrunk| shrunk <= first)
            }
            _ => None,
        };
        shrunk.unwrap_or(first).checked_add(rest)
    }

    /// The bytes WAMR allocates for the tables, or `None` past `u64`. A
    /// table that can't grow has its initial size.
    fn tables(&self) -> Option<u64> {
        self.tables.iter().try_fold(0u64, |sum, table| {
            table
                .initial
                .checked_mul(TABLE_ELEMENT)?
                .checked_add(TABLE_HEAD)?
                .checked_add(sum)
        })
    }

    /// The value of the global exported as `name`, when it is defined in the
    /// module, immutable and an i32 constant.
    fn exported_const(&self, name: &str) -> Option<u64> {
        let &(_, _, index) = self
            .exports
            .iter()
            .find(|&&(n, kind, _)| n == name && kind == ExternalKind::Global)?;
        let (ty, init) = self
            .globals
            .get(usize::try_from(index.checked_sub(self.imported_globals)?).ok()?)?;
        if ty.mutable || ty.content_type != ValType::I32 {
            return None;
        }
        i32_const(init).map(u64::from)
    }
}

/// The value of `expr` when it is an i32 constant, as WAMR reads it.
fn i32_const(expr: &ConstExpr) -> Option<u32> {
    let mut reader = expr.get_operators_reader();
    let Ok(Operator::I32Const { value }) = reader.read() else {
        return None;
    };
    matches!(reader.read(), Ok(Operator::End)).then_some(value as u32)
}
