#!/usr/bin/env bash
#
# Test the published crates. ci/rust-tests.sh tests the whole workspace.
#
# Usage: ci/test-crates.sh
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/../rust"

cargo test -p airfrog-client -p picoboot-airfrog -p airfrog-cli -p airfrog \
    -p airfrog-ext-api -p airfrog-fake --features airfrog-cli/recovery
