#!/usr/bin/env bash
#
# Build the Rust crates' documentation, with warnings as errors.
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/../rust"

echo "Documenting the Rust crates..."
RUSTDOCFLAGS="-D warnings" cargo doc --workspace --all-features --no-deps

echo "Rust documentation passed."
