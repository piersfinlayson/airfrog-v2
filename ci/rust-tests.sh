#!/usr/bin/env bash
#
# Test the Rust crates.
#
#   SITE  airfrog-site (default: beside this repository)
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/../rust"

echo "Testing the Rust crates..."
cargo test --workspace --all-features

echo "Rust tests passed."
