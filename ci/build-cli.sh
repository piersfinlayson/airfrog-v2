#!/usr/bin/env bash
#
# Build the airfrog CLI into build/cli/, with the file names airfrog-site's
# ci/release-cli.py matches.
#
# On macOS, airfrog-cli-VERSION-macos.zip: a universal binary, signed with
# CODESIGN_IDENTITY and notarized with keychain profile onerom-notarization.
#
# On Ubuntu 24.04 or later, or Debian, airfrog-cli_VERSION-1_ARCH.deb for
# amd64, arm64 and armhf. zig links each against the glibc version in
# ci/linux-min-glibc-version, so it installs on that version or later.
#
# ci/build-cli.ps1 builds the Windows files.
#
# Usage: ci/build-cli.sh [nodeps] [nosign]
#   nodeps  don't install the Rust targets, and on Linux cargo-deb and each
#           architecture's libc6. zig and cargo-zigbuild are still installed
#           when missing.
#   nosign  don't sign or notarize the macOS binary. The debs aren't signed.
#
# On Linux, the apt sources and libc6 of each other architecture are added,
# as cargo-deb reads libc6 to work out a package's dependencies. apt runs with
# sudo when this isn't run as root.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
OUT="${ROOT}/build/cli"

DEPS=true
SIGN=true
for arg in "$@"; do
    case "${arg}" in
        nodeps) DEPS=false ;;
        nosign) SIGN=false ;;
        *)
            echo "Usage: $0 [nodeps] [nosign]" >&2
            exit 1
            ;;
    esac
done
if [ "$(uname -s)" = Darwin ] && [ "${SIGN}" = true ] && [ -z "${CODESIGN_IDENTITY:-}" ]; then
    echo "Set CODESIGN_IDENTITY, or use nosign" >&2
    exit 1
fi

VERSION="$(sed -n 's/^version = "\(.*\)"/\1/p' "${ROOT}/rust/airfrog/Cargo.toml")"
cd "${ROOT}/rust"
mkdir -p "${OUT}"

# The binaries are stripped as they are built. cargo-deb's own strip runs this
# machine's strip, which can't read another architecture's binary.
export CARGO_PROFILE_RELEASE_STRIP=true

build_macos() {
    local targets=(aarch64-apple-darwin x86_64-apple-darwin)
    if [ "${DEPS}" = true ]; then
        rustup target add "${targets[@]}"
    fi
    for target in "${targets[@]}"; do
        cargo build -p airfrog --release --target "${target}"
    done
    local target_dir dir
    target_dir="$(cargo metadata --format-version 1 --no-deps |
        python3 -c 'import json, sys; print(json.load(sys.stdin)["target_directory"])')"
    dir="$(mktemp -d)"
    lipo -create -output "${dir}/airfrog" \
        "${target_dir}/aarch64-apple-darwin/release/airfrog" \
        "${target_dir}/x86_64-apple-darwin/release/airfrog"
    if [ "${SIGN}" = true ]; then
        codesign --force --options runtime --timestamp --sign "${CODESIGN_IDENTITY}" "${dir}/airfrog"
        if ! codesign -dvv "${dir}/airfrog" 2>&1 | grep -q "Authority=Developer ID Application"; then
            echo "airfrog isn't signed with a Developer ID Application certificate" >&2
            exit 1
        fi
    fi
    local zip="${OUT}/airfrog-cli-${VERSION}-macos.zip"
    rm -f "${zip}"
    zip -j "${zip}" "${dir}/airfrog"
    rm -rf "${dir}"
    if [ "${SIGN}" = true ]; then
        xcrun notarytool submit "${zip}" --keychain-profile onerom-notarization --wait \
            --output-format json |
            python3 -c 'import json, sys; s = json.load(sys.stdin)["status"]; print(s); sys.exit(s != "Accepted")'
    fi
}

install_libc() {
    local sudo=""
    if [ "$(id -u)" -ne 0 ]; then
        sudo=sudo
    fi
    local os codename host
    os="$(. /etc/os-release && echo "${ID}")"
    codename="$(. /etc/os-release && echo "${VERSION_CODENAME}")"
    host="$(dpkg --print-architecture)"

    ${sudo} apt-get update
    ${sudo} apt-get install -y curl dpkg-dev python3 xz-utils

    local arches=() arch
    for arch in amd64 arm64 armhf; do
        if [ "${arch}" != "${host}" ]; then
            arches+=("${arch}")
            ${sudo} dpkg --add-architecture "${arch}"
        fi
    done

    if [ "${os}" = ubuntu ]; then
        # Ubuntu publishes amd64 at archive.ubuntu.com and the other
        # architectures at ports.ubuntu.com, so the existing sources are
        # limited to this machine's architecture.
        local sources=/etc/apt/sources.list.d/ubuntu.sources
        if [ ! -f "${sources}" ]; then
            echo "The Linux packages build on Ubuntu 24.04 or later, or Debian" >&2
            exit 1
        fi
        ${sudo} sed -i '/^Architectures:/d' "${sources}"
        ${sudo} sed -i "/^Types:/a Architectures: ${host}" "${sources}"
        local list=/etc/apt/sources.list.d/airfrog-cli.list url suite
        ${sudo} rm -f "${list}"
        for arch in "${arches[@]}"; do
            if [ "${arch}" = amd64 ]; then
                url=http://archive.ubuntu.com/ubuntu
            else
                url=http://ports.ubuntu.com/ubuntu-ports
            fi
            for suite in "${codename}" "${codename}-updates" "${codename}-security"; do
                echo "deb [arch=${arch}] ${url} ${suite} main universe" |
                    ${sudo} tee -a "${list}" > /dev/null
            done
        done
    elif [ "${os}" != debian ]; then
        echo "The Linux packages build on Ubuntu 24.04 or later, or Debian" >&2
        exit 1
    fi

    ${sudo} apt-get update
    ${sudo} apt-get install -y "${arches[@]/#/libc6:}"
}

build_linux() {
    local targets=(x86_64-unknown-linux-gnu aarch64-unknown-linux-gnu armv7-unknown-linux-gnueabihf)
    if [ "${DEPS}" = true ]; then
        install_libc
        rustup target add "${targets[@]}"
        cargo install cargo-deb --locked
    fi
    local bin glibc target
    bin="$("${SCRIPT_DIR}/install-zig.sh")"
    export PATH="${bin}:${PATH}"
    # cargo-zigbuild uses a Python ziglang package before zig on PATH.
    export CARGO_ZIGBUILD_ZIG_PATH="${bin}/zig"
    glibc="$(tr -d '[:space:]' < "${SCRIPT_DIR}/linux-min-glibc-version")"
    for target in "${targets[@]}"; do
        cargo zigbuild -p airfrog --release --target "${target}.${glibc}"
        cargo deb -p airfrog --no-build --no-strip --target "${target}" --output "${OUT}"
    done
}

case "$(uname -s)" in
    Darwin) build_macos ;;
    Linux) build_linux ;;
    *)
        echo "Use ci/build-cli.ps1 on Windows" >&2
        exit 1
        ;;
esac

ls -l "${OUT}"
