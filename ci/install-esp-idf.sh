#!/usr/bin/env bash
#
# Install the ESP-IDF version pinned in ci/esp-idf-version, with its tools for
# the ESP32-C3 and ESP32-S3, CMake, Ninja and the Python packages in
# ci/esp-idf-python.lock.
#
# CI and a developer's machine both install through this script, so every
# build uses the same ESP-IDF, tools, Python and Python packages. ESP-IDF's
# tools.json pins each tool's version and checksum. CMake and Ninja are
# installed from it too, rather than taken from the system. ESP-IDF's Python
# constraints are version ranges that it re-downloads daily, so this script
# installs exact versions from the lock instead and fails if the environment
# differs from it. Python comes from ci/install-python.sh.
#
# Usage: ci/install-esp-idf.sh [install-dir]
#   install-dir  where to install (default: /opt/espressif)
#
# ESP-IDF goes to <install-dir>/esp-idf-<version> so versions can sit side by
# side. Its tools go to $IDF_TOOLS_PATH, default <install-dir>/tools. The
# install directory must exist and be writable. Progress goes to stderr and
# the ESP-IDF directory to stdout, so the caller can do:
#
#   export IDF_TOOLS_PATH=/opt/espressif/tools IDF_PYTHON_CHECK_CONSTRAINTS=no
#   export PATH="$(ci/install-python.sh):$PATH"
#   . "$(ci/install-esp-idf.sh)/export.sh"
#
# export.sh finds the Python environment through the first python3 on PATH,
# which must be the pinned Python's major and minor version.
#
# Re-running with the version already present only checks the tools and the
# Python packages.
#
# To move the lock to new packages, after changing ci/esp-idf-version or
# ci/python-version:
#
#   rm ci/esp-idf-python.lock && ci/install-esp-idf.sh
#
# writes a fresh lock from what ESP-IDF's requirements resolve to.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

INSTALL_DIR="${1:-/opt/espressif}"
VERSION="$(cat "${SCRIPT_DIR}/esp-idf-version")"
LOCK="${SCRIPT_DIR}/esp-idf-python.lock"
CHIPS="esp32c3,esp32s3"

IDF_DIR="${INSTALL_DIR}/esp-idf-${VERSION}"
export IDF_TOOLS_PATH="${IDF_TOOLS_PATH:-${INSTALL_DIR}/tools}"
export IDF_PYTHON_CHECK_CONSTRAINTS=no

python_bin="$("${SCRIPT_DIR}/install-python.sh" "${INSTALL_DIR}")"

if [ ! -d "${IDF_DIR}/.git" ]; then
    echo "Cloning ESP-IDF ${VERSION} into ${IDF_DIR}..." >&2
    git clone --quiet --branch "${VERSION}" --depth 1 \
        --recurse-submodules --shallow-submodules \
        https://github.com/espressif/esp-idf.git "${IDF_DIR}" >&2
fi

actual="$(git -C "${IDF_DIR}" describe --tags --exact-match 2>/dev/null || true)"
if [ "${actual}" != "${VERSION}" ]; then
    echo "${IDF_DIR} is at '${actual}', not ${VERSION}" >&2
    exit 1
fi

idf_tools() {
    "${python_bin}/python3" "${IDF_DIR}/tools/idf_tools.py" "$@"
}

idf_tools install --targets="${CHIPS}" required cmake ninja >&2
# export only reports the Python environment once it exists.
venv_path() {
    echo "${IDF_PYTHON_ENV_PATH:-$(idf_tools export --format key-value \
        | sed -n 's/^IDF_PYTHON_ENV_PATH=//p')}"
}

# install-python-env upgrades every package ESP-IDF's version ranges allow, so
# it runs only to build the environment. It keeps a working environment
# whichever Python built it, so one built by another Python is rebuilt.
venv="$(venv_path)"
if [ -z "${venv}" ] || [ ! -x "${venv}/bin/python" ]; then
    idf_tools install-python-env >&2
    venv="$(venv_path)"
elif [ "$(sed -n 's/^home = //p' "${venv}/pyvenv.cfg")" != "${python_bin}" ]; then
    echo "Rebuilding ${venv} with the pinned Python..." >&2
    idf_tools install-python-env --reinstall >&2
fi

venv_python="${venv}/bin/python"

if [ ! -f "${LOCK}" ]; then
    "${venv_python}" -m pip freeze --all | LC_ALL=C sort > "${LOCK}"
    echo "Wrote ${LOCK}" >&2
fi

"${venv_python}" -m pip install --quiet -r "${LOCK}" >&2

# install-python-env installs the newest packages ESP-IDF's version ranges
# allow, and one can require a package that isn't in the lock.
package_names() {
    sed 's/[ =].*//' | LC_ALL=C sort
}
extra="$(LC_ALL=C comm -13 <(package_names < "${LOCK}") \
    <("${venv_python}" -m pip freeze --all | package_names))"
if [ -n "${extra}" ]; then
    # Unquoted, as each line is a package.
    "${venv_python}" -m pip uninstall --quiet --yes ${extra} >&2
fi

if ! diff -u "${LOCK}" <("${venv_python}" -m pip freeze --all | LC_ALL=C sort) >&2; then
    echo "The Python environment differs from ${LOCK}" >&2
    exit 1
fi

echo "${IDF_DIR}"
