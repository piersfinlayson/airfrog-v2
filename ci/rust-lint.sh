#!/usr/bin/env bash
#
# Check the Rust crates' formatting and lints.
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/../rust"

echo "Checking formatting (cargo fmt)..."
cargo fmt --all -- --check

echo "Running clippy..."
cargo clippy --workspace --all-targets --all-features -- -D warnings

echo "Rust lint passed."
