#!/usr/bin/env bash
#
# Check out Monocypher 4.0.2, at the commit in ci/monocypher-commit, from the
# owner's fork into build/monocypher/. components/protocol builds its
# Ed25519 and SHA-512 from there. The checkout contains Monocypher's licence,
# LICENCE.md.
#
# Usage: ci/fetch-monocypher.sh
#   MONOCYPHER_SRC  a clone of Monocypher containing the commit (default: the
#                   fork's GitHub repository)
#
# Prints the checkout's directory. A checkout already at the commit is kept.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
COMMIT="$(tr -d '[:space:]' < "${SCRIPT_DIR}/monocypher-commit")"
SRC="${MONOCYPHER_SRC:-https://github.com/piersfinlayson/Monocypher.git}"
dir="${ROOT}/build/monocypher"

if [ "$(git -C "${dir}" rev-parse HEAD 2>/dev/null)" != "${COMMIT}" ]; then
    rm -rf "${dir}"
    git init -q "${dir}"
    git -C "${dir}" fetch -q --depth 1 "${SRC}" "${COMMIT}" >&2
    git -C "${dir}" -c advice.detachedHead=false checkout -q FETCH_HEAD
    if [ "$(git -C "${dir}" rev-parse HEAD)" != "${COMMIT}" ]; then
        echo "${SRC} doesn't have commit ${COMMIT}" >&2
        rm -rf "${dir}"
        exit 1
    fi
fi
echo "${dir}"
