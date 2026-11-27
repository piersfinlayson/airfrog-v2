#!/usr/bin/env bash
#
# Bundle Airfrog's internal JS setup module from airfrog-site's js/setup (its
# ci/build-setup.sh) into apps/airfrog/main/vendor/setup.js, which the
# firmware serves at /setup.js, and copy its base.css, which the build puts in
# Airfrog's home page as @BASE_CSS@. Run it after changing js/setup or the
# client library modules it imports.
#
# Usage: ci/vendor-setup.sh
#   SITE  airfrog-site (default: ../airfrog-site)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
SITE="${SITE:-${ROOT}/../airfrog-site}"

"${SITE}/ci/build-setup.sh"
cp "${SITE}/build/setup/setup.js" "${SITE}/build/setup/base.css" "${ROOT}/apps/airfrog/main/vendor/"
echo "Wrote ${ROOT}/apps/airfrog/main/vendor/setup.js and base.css" >&2
