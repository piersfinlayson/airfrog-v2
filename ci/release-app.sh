#!/usr/bin/env bash
#
# Publish a release of a model's Airfrog firmware from its signed app, in an
# images.airfrog.org checkout, at the paths airfrog-site's urls.toml defines:
# FIRMWARE_UPDATE_IMAGE, FIRMWARE_FACTORY_IMAGE and FIRMWARE_FACTORY_FILES,
# which ci/release-files.py --app makes in ESP-IDF's environment, and
# SETUP_MODULE, the Airfrog internal JS setup module the firmware serves. The
# release is the build's version. ci/release.sh runs this after its release key
# checks, with the app signed through the signing server. airfrog-site's
# ci/dev.py runs it with an app signed with the developer key.
#
# Usage: ci/release-app.sh SITE IMAGES MODEL APP
#   SITE    the airfrog-site directory, for example ../airfrog-site
#   IMAGES  the images.airfrog.org directory, for example ../images.airfrog.org
#   MODEL   a released model's key in airfrog-site's schema.toml, for example mini
#   APP     the model's app built by ci/build.sh, as a signed file
#
# Run ci/build.sh first. A release's files aren't changed once published, so
# this fails when a file of the release exists with other contents, and when a
# file contains a name of a model not released. ci/release.sh also uses
# publish() and at(), and sources this file for them.
set -euo pipefail

# Copies from, a file or a directory of files, to to, unless it is already
# there.
publish() {
    local from="$1" to="$2"
    "${python}" "${SITE}/ci/schema.py" check names "${from}"
    if [ -e "${to}" ]; then
        if ! diff -r -q "${from}" "${to}" >/dev/null; then
            echo "${to} exists with other contents" >&2
            exit 1
        fi
        echo "${to} is already published" >&2
        return
    fi
    if [ -d "${from}" ]; then
        mkdir -p "${to}"
        cp "${from}"/* "${to}/"
    else
        mkdir -p "$(dirname "${to}")"
        cp "${from}" "${to}"
    fi
    echo "Published ${to}" >&2
}

# An entry of urls.toml's path for this release, in IMAGES.
at() {
    echo "${IMAGES}/$("${python}" "${SITE}/ci/urls.py" path "$@" release="${version}")"
}

# Publishes model's release from app, its signed file.
release_app() {
    local model="$1" app="$2"
    local build="${ROOT}/build/airfrog/${model}"
    local release="${build}/release-signed"
    local copy
    copy="$(mktemp)"
    cp "${app}" "${copy}"
    rm -rf "${release}"
    mkdir -p "${release}"
    mv "${copy}" "${release}/signed.bin"
    INSTALL_DIR="${INSTALL_DIR:-/opt/espressif}"
    export IDF_TOOLS_PATH="${IDF_TOOLS_PATH:-${INSTALL_DIR}/tools}"
    export IDF_PYTHON_CHECK_CONSTRAINTS=no
    export PATH="$("${SCRIPT_DIR}/install-python.sh" "${INSTALL_DIR}"):${PATH}"
    local idf_dir
    idf_dir="$("${SCRIPT_DIR}/install-esp-idf.sh" "${INSTALL_DIR}")"
    # export.sh reads unset variables.
    set +u
    . "${idf_dir}/export.sh" >/dev/null
    set -u
    python "${SCRIPT_DIR}/release-files.py" --app "${release}/signed.bin" "${model}" "${build}" \
        "${ROOT}/build/factory/${model}" "${release}"
    rm "${release}/signed.bin"
    local built="${release}/airfrog-${model}"
    version="$("${python}" -c "import json, sys; print(json.load(open(sys.argv[1]))['version'])" \
        "${built}.factory/commission.json")"
    publish "${built}.bin" "$(at FIRMWARE_UPDATE_IMAGE model="${model}")"
    publish "${built}.factory.bin" "$(at FIRMWARE_FACTORY_IMAGE model="${model}")"
    publish "${built}.factory" "$(at FIRMWARE_FACTORY_FILES model="${model}")"
    # The setup module the firmware embeds (ci/build.sh).
    publish "${build}/setup.js" "$(at SETUP_MODULE model="${model}")"
}

if [ "${BASH_SOURCE[0]}" = "$0" ]; then
    if [ $# -ne 4 ]; then
        echo "Usage: ci/release-app.sh SITE IMAGES MODEL APP" >&2
        exit 1
    fi
    SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
    ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
    SITE="$(cd "$1" && pwd)"
    IMAGES="$(cd "$2" && pwd)"
    python="$("${SITE}/ci/install-python.sh")/python3"
    if [ "$("${python}" "${SITE}/ci/schema.py" model "$3" released 2>/dev/null)" != true ]; then
        echo "$3 isn't a released model" >&2
        exit 1
    fi
    release_app "$3" "$(cd "$(dirname "$4")" && pwd)/$(basename "$4")"
fi
