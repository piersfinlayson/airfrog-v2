#!/usr/bin/env python3
"""Checks that airfrog_ext.h and airfrog-ext-api declare every WASM import alike.

Compiles a C file that refers to every AFX_API function in airfrog_ext.h, and
airfrog-ext-api, to wasm32 objects. Each import in module afx must be an
AFX_API function, with the same WASM signature in both.

Each --module is a linked extension module. Its imports must be in module afx,
match the header and have the header's signatures. Its memory must be at most
64 KB and not able to grow, and it must export afx_start, __heap_base and
__data_end and not export malloc or free.

Usage: check_imports.py [--clang CLANG] [--module FILE.wasm]...

CLANG is a clang with the wasm32 target, by default $WASM_CLANG or clang.
"""

import argparse
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
RUST = os.path.normpath(os.path.join(HERE, "..", ".."))
V2 = os.path.normpath(os.path.join(RUST, ".."))
INCLUDE = os.path.join(V2, "components", "extensions", "include")
PROTOCOL = os.path.join(V2, "components", "protocol")
HEADER = os.path.join(INCLUDE, "airfrog_ext.h")

VALTYPES = {0x7F: "i32", 0x7E: "i64", 0x7D: "f32", 0x7C: "f64"}
PAGE = 65536


def leb(b, i, signed=False):
    result = shift = 0
    while True:
        byte = b[i]
        i += 1
        result |= (byte & 0x7F) << shift
        shift += 7
        if not byte & 0x80:
            break
    if signed and byte & 0x40:
        result -= 1 << shift
    return result, i


def name(b, i):
    n, i = leb(b, i)
    return b[i:i + n].decode(), i + n


def limits(b, i):
    flags, i = leb(b, i)
    lo, i = leb(b, i)
    hi = None
    if flags & 1:
        hi, i = leb(b, i)
    return (lo, hi), i


def parse(path):
    """Returns the module's function imports, memory limits, exports and globals."""
    b = open(path, "rb").read()
    if b[:4] != b"\0asm":
        sys.exit(f"{path}: not a WASM file")
    i = 8
    types, imports, memories, exports, globals_ = [], [], [], {}, []
    imported_globals = 0
    while i < len(b):
        sid = b[i]
        size, i = leb(b, i + 1)
        end = i + size
        if sid == 1:
            count, i = leb(b, i)
            for _ in range(count):
                i += 1
                n, i = leb(b, i)
                params = [VALTYPES[x] for x in b[i:i + n]]
                i += n
                n, i = leb(b, i)
                results = [VALTYPES[x] for x in b[i:i + n]]
                i += n
                types.append(f"({', '.join(params)}) -> ({', '.join(results)})")
        elif sid == 2:
            count, i = leb(b, i)
            for _ in range(count):
                module, i = name(b, i)
                field, i = name(b, i)
                kind = b[i]
                i += 1
                if kind == 0:
                    t, i = leb(b, i)
                    imports.append((module, field, types[t]))
                elif kind == 1:
                    _, i = limits(b, i + 1)
                elif kind == 2:
                    lim, i = limits(b, i)
                    memories.append(lim)
                elif kind == 3:
                    i += 2
                    imported_globals += 1
        elif sid == 5:
            count, i = leb(b, i)
            for _ in range(count):
                lim, i = limits(b, i)
                memories.append(lim)
        elif sid == 6:
            count, i = leb(b, i)
            for _ in range(count):
                i += 2
                value = None
                if b[i] == 0x41:
                    value, i = leb(b, i + 1, signed=True)
                else:
                    while b[i] != 0x0B:
                        i += 1
                i += 1
                globals_.append(value)
        elif sid == 7:
            count, i = leb(b, i)
            for _ in range(count):
                field, i = name(b, i)
                kind = b[i]
                index, i = leb(b, i + 1)
                exports[field] = (kind, index)
        i = end
    return imports, memories, exports, globals_, imported_globals


def header_functions():
    text = re.sub(r"/\*.*?\*/", "", open(HEADER).read(), flags=re.S)
    text = text.replace("#define AFX_API", "")
    return re.findall(r"\bAFX_API\b[^;]*?\b(afx_\w+)\s*\(", text)


def c_imports(clang, functions, tmp):
    source = os.path.join(tmp, "imports.c")
    with open(source, "w") as f:
        f.write('#include "airfrog_ext.h"\n\nvoid afx_start(void) {}\n\n')
        f.write("void *const afx_imports[] = {\n")
        f.writelines(f"    (void *){fn},\n" for fn in functions)
        f.write("};\n")
    obj = os.path.join(tmp, "imports-c.o")
    if subprocess.run([clang, "--target=wasm32-unknown-unknown", "-mcpu=mvp", "-ffreestanding",
                       "-std=c11", "-Wall", "-Werror", "-I", INCLUDE, "-I", PROTOCOL, "-c",
                       source, "-o", obj]).returncode:
        sys.exit(f"{clang} failed to compile airfrog_ext.h for wasm32")
    return parse(obj)[0]


def rust_imports(tmp):
    obj = os.path.join(tmp, "imports-rust.o")
    build = subprocess.run(["cargo", "rustc", "-q", "-p", "airfrog-ext-api", "--lib",
                            "--target", "wasm32-unknown-unknown", "--target-dir",
                            os.path.join(tmp, "target"), "--", "-C", "codegen-units=1",
                            "-C", "target-cpu=mvp", f"--emit=obj={obj}"],
                           cwd=RUST, capture_output=True, text=True)
    if build.returncode:
        sys.exit(build.stderr)
    return parse(obj)[0]


def afx(imports, what=None, errors=None):
    """Returns the function imports in module afx, by name. An object's other
    imports are resolved when it is linked. A module's are errors."""
    found = {}
    for module, field, sig in imports:
        if module == "afx":
            found[field] = sig
        elif what:
            errors.append(f"{what}: {module}.{field} isn't in module afx")
    return found


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--clang", default=os.environ.get("WASM_CLANG", "clang"))
    parser.add_argument("--module", action="append", default=[])
    args = parser.parse_args()

    errors = []
    functions = header_functions()
    with tempfile.TemporaryDirectory() as tmp:
        c = afx(c_imports(args.clang, functions, tmp))
        rust = afx(rust_imports(tmp))

    for fn in functions:
        if fn not in c:
            errors.append(f"C: {fn} isn't imported")
        if fn not in rust:
            errors.append(f"Rust: {fn} isn't imported")
        elif c.get(fn) != rust[fn]:
            errors.append(f"{fn}: C {c.get(fn)}, Rust {rust[fn]}")
    for fn in set(c) | set(rust):
        if fn not in functions:
            errors.append(f"{fn} is imported but isn't an AFX_API function")

    print("| Import | WASM signature |\n|---|---|")
    for fn in functions:
        print(f"| `{fn}` | `{c.get(fn)}` |")

    for path in args.module:
        what = os.path.basename(path)
        imports, memories, exports, globals_, imported_globals = parse(path)
        used = afx(imports, what, errors)
        for fn, sig in used.items():
            if fn not in c:
                errors.append(f"{what}: {fn} isn't an AFX_API function")
            elif sig != c[fn]:
                errors.append(f"{what}: {fn} is {sig}, the header's is {c[fn]}")
        for lo, hi in memories:
            if hi is None or hi != lo or hi * PAGE > 64 * 1024:
                errors.append(f"{what}: memory {lo} to {hi} pages")
        for export in ("afx_start", "__heap_base", "__data_end"):
            if export not in exports:
                errors.append(f"{what}: doesn't export {export}")
        for export in ("malloc", "free"):
            if export in exports:
                errors.append(f"{what}: exports {export}")
        value = {g: globals_[exports[g][1] - imported_globals]
                 for g in ("__heap_base", "__data_end") if g in exports}
        print(f"\n{what}: imports {', '.join(sorted(used))}")
        if len(value) == 2:
            print(f"{what}: __stack_pointer {globals_[0]}, __data_end "
                  f"{value['__data_end']}, __heap_base {value['__heap_base']}, "
                  f"memory pages (min, max) {memories}")

    for e in errors:
        print(e, file=sys.stderr)
    sys.exit(1 if errors else 0)


if __name__ == "__main__":
    main()
