#!/usr/bin/env bash
#
# Tests apps/airfrog/main/commit.cmake in a temporary git repository.
#
# Usage: test/commit_test.sh
set -euo pipefail
# Variables git exports to a hook would point git at another repository.
unset $(git rev-parse --local-env-vars)

SCRIPT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/apps/airfrog/main/commit.cmake"
TMP="$(mktemp -d)"
trap 'rm -rf "${TMP}"' EXIT
REPO="${TMP}/repo"
OUTSIDE="${TMP}/outside"
HEADER="${TMP}/airfrog_commit.h"
mkdir "${REPO}" "${OUTSIDE}"
export GIT_CEILING_DIRECTORIES="${TMP}"

checks=0
failures=0
check() {
    checks=$((checks + 1))
    if ! eval "$1"; then
        failures=$((failures + 1))
        echo "FAIL $2" >&2
    fi
}
run() {
    cmake -DDIR="$1" -DOUT="${HEADER}" -P "${SCRIPT}"
}
commit() {
    git -C "${REPO}" -c user.name=test -c user.email=test@example.com -c commit.gpgsign=false \
        -c core.hooksPath=/dev/null commit -q --allow-empty -m "$1"
}
expected() {
    printf '#define AIRFROG_COMMIT "%s"\n' "$1"
}

git -C "${REPO}" init -q
commit first
run "${REPO}"
first="$(git -C "${REPO}" rev-parse --short HEAD)"
check '[ "$(cat "${HEADER}")" = "$(expected "${first}")" ]' "the first commit's ID"

touch -t 200001010000 "${HEADER}" "${TMP}/old"
run "${REPO}"
check '! [ "${HEADER}" -nt "${TMP}/old" ]' "a run without a new commit leaves the header untouched"

commit second
run "${REPO}"
second="$(git -C "${REPO}" rev-parse --short HEAD)"
check '[ "${second}" != "${first}" ] && [ "$(cat "${HEADER}")" = "$(expected "${second}")" ]' \
    "the new commit's ID"

run "${OUTSIDE}"
check '[ "$(cat "${HEADER}")" = "$(expected "")" ]' "an empty ID outside a git repository"

echo "commit: ${checks} checks, ${failures} failed"
[ "${failures}" = 0 ]
