#!/usr/bin/env bash
#
# Build the test module and package test/extensions/qemu-module-1.0.0.afx,
# qemu-idle-1.0.0.afx and qemu-import-1.0.0.afx from it with airfrog-ext.
#
# qemu-idle's module is qemu-module's. test/qemu_ws.py sets its flag.
#
# Usage: test/modules/build.sh
#   AIRFROG_WAMRC  wamrc (default: build/wamrc/wamrc, from ci/build-wamrc.sh)
#   OUT            where the builds go (default: build/test-modules)
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${HERE}/../.." && pwd)"
TARGET="${OUT:-${ROOT}/build/test-modules}"
export AIRFROG_WAMRC="${AIRFROG_WAMRC:-${ROOT}/build/wamrc/wamrc}"

# From rust/, so this directory's .cargo/config.toml doesn't apply.
(cd "${ROOT}/rust" && cargo build -q --release -p airfrog-ext --target-dir "${TARGET}/host")
ext="${TARGET}/host/release/airfrog-ext"

build() {
    local name=$1 features=$2
    # From here, so .cargo/config.toml applies.
    (cd "${HERE}" && cargo build -q --release --target-dir "${TARGET}/${name}" \
        --features "${features}")
    cp "${TARGET}/${name}/wasm32-unknown-unknown/release/qemu_module.wasm" \
        "${HERE}/${name}/${name}.wasm"
    (cd "${HERE}/${name}" && "${ext}" package >/dev/null)
    rm "${HERE}/${name}/${name}.wasm"
    mv "${HERE}/${name}/${name}-1.0.0.afx" "${ROOT}/test/extensions/"
}

build qemu-module ""
build qemu-idle ""
build qemu-import unknown-import
