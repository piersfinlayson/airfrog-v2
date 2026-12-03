#!/usr/bin/env bash
#
# Install Espressif's QEMU release pinned in ci/qemu-version, for the ESP32-C3
# (qemu-system-riscv32) and the ESP32-S3 (qemu-system-xtensa).
#
# ESP-IDF v6.1 pins esp-develop-9.2.2-20260417. When one ESP32-S3 core changes
# the flash cache's mapping, it clears the other core's TLB on its own thread
# (espressif/qemu issue 175). QEMU has hung there in malloc holding its lock,
# ignoring SIGTERM. esp-develop-9.2.2-20261109 fixes it.
#
# Usage: ci/install-qemu.sh [install-dir]
#   install-dir  where to install (default: /opt/espressif)
#
# QEMU goes to <install-dir>/qemu-<pin>/. Progress goes to stderr and the two
# bin directories to stdout, separated by a colon, so the caller can do:
#
#   export PATH="$(ci/install-qemu.sh):$PATH"
#
# Re-running with the version already present doesn't reinstall.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

INSTALL_DIR="${1:-/opt/espressif}"
PIN="$(tr -d '[:space:]' < "${SCRIPT_DIR}/qemu-version")"
# The release esp-develop-9.2.2-20261109 names its files esp_develop_9.2.2_20261109.
NAME="$(echo "${PIN}" | tr '-' '_')"

case "$(uname -s)/$(uname -m)" in
    Linux/x86_64)   ARCH="x86_64-linux-gnu" ;;
    Linux/aarch64)  ARCH="aarch64-linux-gnu" ;;
    Linux/arm64)    ARCH="aarch64-linux-gnu" ;;
    Darwin/arm64)   ARCH="aarch64-apple-darwin" ;;
    Darwin/x86_64)  ARCH="x86_64-apple-darwin" ;;
    *)
        echo "Unsupported host $(uname -s)/$(uname -m) - no QEMU build for it" >&2
        exit 1
        ;;
esac

BASE_URL="https://github.com/espressif/qemu/releases/download/${PIN}"
TARGET="${INSTALL_DIR}/qemu-${PIN}"
SUMS="qemu-${NAME}-checksum.sha256"
tmp=
trap 'rm -rf "${tmp}"' EXIT

bins=()
for cpu in riscv32 xtensa; do
    dir="${TARGET}/${cpu}"
    if [ ! -x "${dir}/qemu/bin/qemu-system-${cpu}" ]; then
        if [ ! -w "${INSTALL_DIR}" ]; then
            echo "${INSTALL_DIR} doesn't exist or isn't writable" >&2
            exit 1
        fi
        echo "Installing QEMU ${PIN} for ${cpu} (${ARCH}) into ${dir}..." >&2
        tarball="qemu-${cpu}-softmmu-${NAME}-${ARCH}.tar.xz"
        tmp="$(mktemp -d)"
        curl -fsSL -o "${tmp}/${tarball}" "${BASE_URL}/${tarball}"
        curl -fsSL -o "${tmp}/${SUMS}" "${BASE_URL}/${SUMS}"
        echo "Verifying checksum..." >&2
        awk -v f="*${tarball}" '$2 == f { print $1 "  " substr($2, 2) }' "${tmp}/${SUMS}" \
            > "${tmp}/${tarball}.sha256"
        if [ ! -s "${tmp}/${tarball}.sha256" ]; then
            echo "${tarball} isn't in the release's ${SUMS}" >&2
            exit 1
        fi
        if command -v sha256sum >/dev/null 2>&1; then
            ( cd "${tmp}" && sha256sum -c "${tarball}.sha256" >&2 )
        else
            ( cd "${tmp}" && shasum -a 256 -c "${tarball}.sha256" >&2 )
        fi
        # Unpack to a temporary name and move into place, so an interrupted
        # install can't leave a partial tree that the next run takes as good.
        mkdir "${tmp}/unpacked"
        tar -xJf "${tmp}/${tarball}" -C "${tmp}/unpacked"
        mkdir -p "${TARGET}"
        rm -rf "${dir}.partial"
        mv "${tmp}/unpacked" "${dir}.partial"
        rm -rf "${dir}"
        mv "${dir}.partial" "${dir}"
        rm -rf "${tmp}"
        tmp=
    fi
    actual="$("${dir}/qemu/bin/qemu-system-${cpu}" --version | head -n 1)"
    case "${actual}" in
        *"(${NAME})"*) ;;
        *)
            echo "${dir} contains ${actual}, not ${NAME}" >&2
            exit 1
            ;;
    esac
    echo "${actual}" >&2
    bins+=("${dir}/qemu/bin")
done

echo "${bins[0]}:${bins[1]}"
