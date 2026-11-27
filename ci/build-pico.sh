#!/usr/bin/env bash
#
# Build the Pico's serial adapter firmware into build/pico/. One UF2,
# build/pico/pico-airfrog-serial-adapter.uf2, contains the Pico's firmware and
# the Pico 2's.
#
# Usage: ci/build-pico.sh
#   PICO_SDK_PATH  pico-sdk with TinyUSB (default: the version in
#                  ci/pico-sdk-version, cloned into build/pico-sdk)
#
# arm-none-eabi-gcc must be on PATH. pico-sdk builds picotool when it isn't
# installed.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
SDK_VERSION="$(cat "${SCRIPT_DIR}/pico-sdk-version")"
OUT="${ROOT}/build/pico"
NAME=pico-airfrog-serial-adapter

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

for chip in rp2040 rp2350; do
    case "${chip}" in
        # boot2_generic_03h reads any QSPI flash a Pico clone might have.
        rp2040) board=(-DPICO_BOARD=pico -DPICO_DEFAULT_BOOT_STAGE2=boot2_generic_03h) ;;
        rp2350) board=(-DPICO_BOARD=pico2) ;;
    esac
    cmake -S "${ROOT}/pico" -B "${OUT}/${chip}" -DPICO_SDK_PATH="${PICO_SDK_PATH}" \
        "${board[@]}" >/dev/null
    cmake --build "${OUT}/${chip}" -j >/dev/null
done

# Each chip's bootloader ignores the blocks with the other chip's family ID.
cat "${OUT}/rp2040/${NAME}.uf2" "${OUT}/rp2350/${NAME}.uf2" >"${OUT}/${NAME}.uf2"
