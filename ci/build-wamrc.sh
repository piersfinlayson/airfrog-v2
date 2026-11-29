#!/usr/bin/env bash
#
# Build wamrc, WAMR's AOT compiler, which airfrog-ext runs to compile
# extension WASM modules. It is built from ci/fetch-wamr.sh's WAMR checkout,
# which must be at the commit in wamr/commit, with wamr/patches/*.patch
# applied, into build/wamrc/wamrc. The checkout's source isn't changed.
#
# Usage: ci/build-wamrc.sh
#   WAMR_SRC      as for ci/fetch-wamr.sh
#   WAMR_LLVM     the LLVM build directory wamrc links with. It must have the
#                 RISCV and Xtensa targets, as Espressif's LLVM does. Without
#                 it, Espressif's LLVM is built in the checkout by WAMR's
#                 build-scripts/build_llvm.py, which downloads it and requires
#                 ninja, unless it is already built there.
#   INSTALL_DIR   where ci/install-python.sh installs Python, with
#                 ci/build-llvm-requirements.txt's packages, for
#                 build_llvm.py (default: /opt/espressif)
#
# The patched tree is build/wamrc/src.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
OUT="${ROOT}/build/wamrc"
VERSION="$(cat "${ROOT}/wamr/version")"
COMMIT="$(cat "${ROOT}/wamr/commit")"
# LLVM targets for the ESP32-C3 and the ESP32-S3.
LLVM_TARGETS="RISCV Xtensa"

checkout="$("${SCRIPT_DIR}/fetch-wamr.sh")"
if [ "$(git -C "${checkout}" rev-parse HEAD)" != "${COMMIT}" ]; then
    echo "${checkout} isn't at wamr/commit ${COMMIT}" >&2
    exit 1
fi
if [ -z "${WAMR_LLVM:-}" ]; then
    WAMR_LLVM="${checkout}/core/deps/llvm/build"
    if [ ! -f "${WAMR_LLVM}/lib/cmake/llvm/LLVMConfig.cmake" ]; then
        if ! command -v ninja >/dev/null; then
            echo "Building LLVM requires ninja on PATH." >&2
            exit 1
        fi
        python="$("${SCRIPT_DIR}/install-python.sh" "${INSTALL_DIR:-/opt/espressif}")/python3"
        "${python}" -m pip install --quiet --disable-pip-version-check --require-hashes -r "${SCRIPT_DIR}/build-llvm-requirements.txt"
        (cd "${checkout}" && "${python}" build-scripts/build_llvm.py --platform xtensa --arch RISCV)
    fi
fi
config="${WAMR_LLVM}/lib/cmake/llvm/LLVMConfig.cmake"
if [ ! -f "${config}" ]; then
    echo "${WAMR_LLVM} isn't an LLVM build." >&2
    exit 1
fi
targets="$(sed -n 's/^set(LLVM_TARGETS_TO_BUILD \(.*\))$/\1/p' "${config}")"
for target in ${LLVM_TARGETS}; do
    case ";${targets};" in
        *";${target};"*) ;;
        *)
            echo "${WAMR_LLVM} is LLVM without the ${target} target. wamrc requires Espressif's LLVM with ${LLVM_TARGETS// / and }, from WAMR's build-scripts/build_llvm.py --platform xtensa --arch RISCV." >&2
            exit 1
            ;;
    esac
done

rm -rf "${OUT}"
mkdir -p "${OUT}/src"
git -C "${checkout}" archive HEAD | tar -x -C "${OUT}/src"
cd "${OUT}/src"
# Its own repository, so git apply doesn't apply paths relative to a
# repository around build/.
git init -q
for patch in "${ROOT}"/wamr/patches/*.patch; do
    git apply "${patch}"
done

cmake -S wamr-compiler -B wamr-compiler/build -DCMAKE_BUILD_TYPE=Release \
    -DWAMR_BUILD_WITH_CUSTOM_LLVM=1 -DLLVM_DIR="${WAMR_LLVM}/lib/cmake/llvm" >/dev/null
cmake --build wamr-compiler/build --parallel >/dev/null
cp wamr-compiler/build/wamrc "${OUT}/wamrc"

if [ "$("${OUT}/wamrc" --version)" != "wamrc ${VERSION}" ]; then
    echo "${OUT}/wamrc isn't WAMR ${VERSION}: $("${OUT}/wamrc" --version)" >&2
    exit 1
fi
echo "Built ${OUT}/wamrc"
