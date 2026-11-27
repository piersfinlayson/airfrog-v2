#!/usr/bin/env bash
#
# Build One ROM's recovery and serial firmware into build/onerom/.
#
# Usage: ci/build-onerom.sh
#   PICO_SDK_PATH  pico-sdk (default: the version in ci/pico-sdk-version,
#                  cloned into build/pico-sdk, which ci/build-pico.sh
#                  also uses)
#
# arm-none-eabi-gcc must be on PATH. pico-sdk builds picotool when it isn't
# installed.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
SDK_VERSION="$(cat "${SCRIPT_DIR}/pico-sdk-version")"
OUT="${ROOT}/build/onerom"

if [ -z "${PICO_SDK_PATH:-}" ]; then
    PICO_SDK_PATH="${ROOT}/build/pico-sdk"
    if [ ! -d "${PICO_SDK_PATH}" ]; then
        rm -rf "${PICO_SDK_PATH}.tmp"
        git -c advice.detachedHead=false clone --quiet --depth 1 --branch "${SDK_VERSION}" \
            https://github.com/raspberrypi/pico-sdk.git "${PICO_SDK_PATH}.tmp"
        git -C "${PICO_SDK_PATH}.tmp" submodule update --quiet --init --depth 1 lib/tinyusb
        mv "${PICO_SDK_PATH}.tmp" "${PICO_SDK_PATH}"
    fi
fi

cmake -S "${ROOT}/onerom" -B "${OUT}" -DPICO_SDK_PATH="${PICO_SDK_PATH}" "$@" >/dev/null
cmake --build "${OUT}" -j >/dev/null
