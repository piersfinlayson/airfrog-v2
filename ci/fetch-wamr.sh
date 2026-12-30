#!/usr/bin/env bash
#
# Check out WAMR at the commit in wamr/commit, tagged WAMR-<wamr/version>,
# into build/wamr/ and apply wamr/patches/runtime/*.patch. components/wamr
# builds the firmware's WAMR from there.
#
# Usage: ci/fetch-wamr.sh
#   WAMR_SRC  a clone of WAMR containing the tag (default: WAMR's GitHub
#             repository)
#
# Prints the checkout's directory. A checkout already at the commit is kept.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
TAG="WAMR-$(cat "${ROOT}/wamr/version")"
COMMIT="$(cat "${ROOT}/wamr/commit")"
SRC="${WAMR_SRC:-https://github.com/wasm-micro-runtime/wasm-micro-runtime.git}"
dir="${ROOT}/build/wamr"

if [ "$(git -C "${dir}" rev-parse HEAD 2>/dev/null)" != "${COMMIT}" ]; then
    rm -rf "${dir}"
    git init -q "${dir}"
    git -C "${dir}" fetch -q --depth 1 "${SRC}" "refs/tags/${TAG}:refs/tags/${TAG}" >&2
    git -C "${dir}" -c advice.detachedHead=false checkout -q "${TAG}^{commit}"
    if [ "$(git -C "${dir}" rev-parse HEAD)" != "${COMMIT}" ]; then
        echo "${TAG} in ${SRC} isn't commit ${COMMIT}" >&2
        rm -rf "${dir}"
        exit 1
    fi
fi
for patch in "${ROOT}"/wamr/patches/runtime/*.patch; do
    if ! git -C "${dir}" apply --reverse --check "${patch}" 2>/dev/null; then
        git -C "${dir}" apply "${patch}"
    fi
done
echo "${dir}"
