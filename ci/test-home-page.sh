#!/usr/bin/env bash
#
# Test Airfrog's home page in a headless Chrome against the firmware in QEMU
# (ci/qemu.sh --serve), with test/qemu_home_page.py serving the Airfrog
# manifest, the UI manifest and the firmware manifest on MANIFEST_PORT
# (default 18190), signed with the test keys that test/make_keys.py generates.
#
# Usage: ci/test-home-page.sh [model...]
#   model  a model's key in airfrog-site's schema.toml, for example mini
#            (default: every model). It must be released, as the firmware
#            manifest lists only released models. Without models, one not
#            released is skipped.
#   CHROME  Chrome's executable (default: Google Chrome on macOS, else
#           google-chrome or chromium on PATH)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
INSTALL_DIR="${INSTALL_DIR:-/opt/espressif}"
PORT="${PORT:-18080}"
export MANIFEST_PORT="${MANIFEST_PORT:-18190}"

chrome="${CHROME:-}"
if [ -z "${chrome}" ]; then
    mac="/Applications/Google Chrome.app/Contents/MacOS/Google Chrome"
    if [ -x "${mac}" ]; then
        chrome="${mac}"
    else
        chrome="$(command -v google-chrome || command -v chromium || true)"
    fi
fi
if [ -z "${chrome}" ]; then
    echo "Chrome not found. Set CHROME." >&2
    exit 1
fi

# The firmware contains apps/airfrog/main/vendor/setup.js and base.css. They
# must be built from airfrog-site's js/setup as it is now.
SITE="${SITE:-${ROOT}/../airfrog-site}"
"${SITE}/ci/build-setup.sh" 2>/dev/null
for file in setup.js base.css; do
    if ! cmp -s "${SITE}/build/setup/${file}" "${ROOT}/apps/airfrog/main/vendor/${file}"; then
        echo "apps/airfrog/main/vendor/${file} is out of date. Run ci/vendor-setup.sh." >&2
        exit 1
    fi
done

python_bin="$("${SCRIPT_DIR}/install-python.sh" "${INSTALL_DIR}")"
models=("$@")
if [ ${#models[@]} -eq 0 ]; then
    keys="$("${python_bin}/python3" "${SITE}/ci/schema.py" models)"
    models=(${keys})
    given=0
else
    given=1
fi
serve_pid=
cleanup() {
    if [ -n "${serve_pid}" ]; then
        pkill -P "${serve_pid}" 2>/dev/null || true
        kill "${serve_pid}" 2>/dev/null || true
        pkill -f "file=${ROOT}/build/qemu/${model}/flash.bin" 2>/dev/null || true
    fi
}
trap cleanup EXIT

for model in "${models[@]}"; do
    released="$("${python_bin}/python3" "${SITE}/ci/schema.py" model "${model}" released)"
    if [ "${released}" != true ]; then
        echo "Model ${model} isn't released, so a firmware manifest can't list it." >&2
        if [ "${given}" = 1 ]; then
            exit 1
        fi
        continue
    fi
    log="${ROOT}/build/qemu/${model}/serve.log"
    mkdir -p "$(dirname "${log}")"
    PORT="${PORT}" "${SCRIPT_DIR}/qemu.sh" --serve "${model}" >"${log}" 2>&1 &
    serve_pid=$!
    until grep -q "Airfrog on 127.0.0.1" "${log}"; do
        if ! kill -0 "${serve_pid}" 2>/dev/null; then
            cat "${log}" >&2
            exit 1
        fi
        sleep 1
    done
    echo "Testing ${model}" >&2
    "${python_bin}/python3" -I -u "${ROOT}/test/qemu_home_page.py" "${PORT}" "${chrome}" \
        "${ROOT}/build/qemu/${model}/release/airfrog-${model}.bin" "${model}"
    cleanup
    serve_pid=
done
