#!/usr/bin/env bash
#
# Bundle the home page's Ed25519, SHA-512 and SHA-256, from noble-ed25519 and
# noble-hashes, into build/noble/noble.js. It is a script that sets the global
# `noble` to { verify, sha256 }. Their licences go to build/noble/LICENSES.md.
# apps/airfrog/main/CMakeLists.txt puts noble.js in the home page.
#
# The versions of noble-ed25519, noble-hashes and esbuild are pinned in
# ci/<package>-version. npm runs from the Node.js pinned in ci/node-version,
# with install scripts disabled. Downloads go to build/noble/work/. A bundle
# of the pinned versions is kept.
#
# Usage: ci/vendor-noble.sh
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
OUT="${ROOT}/build/noble"
WORK="${OUT}/work"

pin() {
    tr -d '[:space:]' < "${SCRIPT_DIR}/$1-version"
}

ED25519="$(pin noble-ed25519)"
HASHES="$(pin noble-hashes)"
ESBUILD="$(pin esbuild)"
VERSIONS="${ED25519} ${HASHES} ${ESBUILD}"
if [ -f "${OUT}/noble.js" ] && [ "$(cat "${OUT}/versions" 2>/dev/null)" = "${VERSIONS}" ]; then
    exit 0
fi

export PATH="$("${SCRIPT_DIR}/install-node.sh"):${PATH}"

rm -rf "${OUT}"
mkdir -p "${WORK}"
cat > "${WORK}/package.json" <<JSON
{
  "private": true,
  "dependencies": { "@noble/ed25519": "${ED25519}", "@noble/hashes": "${HASHES}" },
  "devDependencies": { "esbuild": "${ESBUILD}" }
}
JSON
cat > "${WORK}/entry.js" <<'JS'
import * as ed from '@noble/ed25519';
import { sha256, sha512 } from '@noble/hashes/sha2.js';
ed.hashes.sha512 = sha512;
globalThis.noble = { verify: (signature, message, key) => ed.verify(signature, message, key), sha256 };
JS

echo "Installing @noble/ed25519 ${ED25519}, @noble/hashes ${HASHES} and esbuild ${ESBUILD}..." >&2
(cd "${WORK}" && npm install --ignore-scripts --no-audit --no-fund --loglevel=error >&2)

check() {
    local got
    got="$(node -p "require('${WORK}/node_modules/$1/package.json').version")"
    if [ "${got}" != "$2" ]; then
        echo "npm installed $1 ${got}, not the pinned $2" >&2
        exit 1
    fi
}
check @noble/ed25519 "${ED25519}"
check @noble/hashes "${HASHES}"
check esbuild "${ESBUILD}"

"${WORK}/node_modules/.bin/esbuild" "${WORK}/entry.js" --bundle --format=iife \
    --platform=browser --target=es2020 --minify --legal-comments=none --log-level=warning \
    --banner:js="// @noble/ed25519 ${ED25519} and @noble/hashes ${HASHES}, MIT. ci/vendor-noble.sh" \
    --outfile="${OUT}/noble.js"

{
    printf '# Licences\n\n`noble.js` contains these packages, bundled by `ci/vendor-noble.sh`.\n\n'
    for p in "@noble/ed25519 ${ED25519}" "@noble/hashes ${HASHES}"; do
        set -- ${p}
        printf '## %s %s\n\n```\n%s\n```\n\n' "$1" "$2" "$(cat "${WORK}/node_modules/$1/LICENSE")"
    done
} > "${OUT}/LICENSES.md"

echo "${VERSIONS}" > "${OUT}/versions"
echo "Wrote ${OUT}/noble.js and ${OUT}/LICENSES.md" >&2
