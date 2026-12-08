#!/usr/bin/env bash
#
# Install zig and cargo-zigbuild, which link the CLI's Linux packages against
# the glibc version in ci/linux-min-glibc-version, not the build machine's.
# The versions are in ci/zig-version and ci/cargo-zigbuild-version.
#
# Usage: ci/install-zig.sh [DIR]
#   DIR  where to install (default: ~/zig-toolchain)
#
# Writes the directory containing zig and cargo-zigbuild to stdout, and
# progress to stderr:
#
#   export PATH="$(ci/install-zig.sh):${PATH}"
#
# A version already installed isn't installed again.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
INSTALL_DIR="${1:-${HOME}/zig-toolchain}"
ZIG_VERSION="$(tr -d '[:space:]' < "${SCRIPT_DIR}/zig-version")"
ZIGBUILD_VERSION="$(tr -d '[:space:]' < "${SCRIPT_DIR}/cargo-zigbuild-version")"

case "$(uname -s)/$(uname -m)" in
    Linux/x86_64)  HOST=x86_64-linux ;;
    Linux/aarch64) HOST=aarch64-linux ;;
    *)
        echo "The Linux packages build only on x86_64 or aarch64 Linux" >&2
        exit 1
        ;;
esac

NAME="zig-${HOST}-${ZIG_VERSION}"
TARGET="${INSTALL_DIR}/${NAME}"
BIN="${INSTALL_DIR}/bin"

if [ ! -x "${TARGET}/zig" ]; then
    echo "Installing zig ${ZIG_VERSION} into ${INSTALL_DIR}..." >&2
    mkdir -p "${INSTALL_DIR}"
    tmp="$(mktemp -d)"
    trap 'rm -rf "${tmp}"' EXIT

    # ziglang.org's index contains each release's address and sha256.
    curl -fsSL -o "${tmp}/index.json" https://ziglang.org/download/index.json
    read -r URL SHA256 < <(python3 - "${tmp}/index.json" "${ZIG_VERSION}" "${HOST}" <<'EOF'
import json, sys
entry = json.load(open(sys.argv[1]))[sys.argv[2]][sys.argv[3]]
print(entry["tarball"], entry["shasum"])
EOF
)
    curl -fsSL -o "${tmp}/${NAME}.tar.xz" "${URL}"
    echo "${SHA256}  ${tmp}/${NAME}.tar.xz" | sha256sum -c - >&2

    # Unpacked under another name first, so an interrupted install isn't
    # taken for a complete one.
    tar -xf "${tmp}/${NAME}.tar.xz" -C "${tmp}"
    rm -rf "${TARGET}.partial" "${TARGET}"
    mv "${tmp}/${NAME}" "${TARGET}.partial"
    mv "${TARGET}.partial" "${TARGET}"
fi

mkdir -p "${BIN}"
ln -sfn "${TARGET}/zig" "${BIN}/zig"

if [ "$("${BIN}/cargo-zigbuild" --version 2>/dev/null)" != "cargo-zigbuild ${ZIGBUILD_VERSION}" ]; then
    echo "Installing cargo-zigbuild ${ZIGBUILD_VERSION} into ${INSTALL_DIR}..." >&2
    cargo install cargo-zigbuild --version "${ZIGBUILD_VERSION}" --locked --force \
        --root "${INSTALL_DIR}" >&2
fi

echo "${BIN}"
