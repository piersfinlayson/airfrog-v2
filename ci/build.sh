#!/usr/bin/env bash
#
# Build each app for each model, into build/<app>/<model>/, on the
# model's chip's ESP-IDF target.
#
# Usage: ci/build.sh [model...]
#   model  a model's key in airfrog-site's schema.toml, for example mini
#            (default: every model)
#   APPS     the apps to build (default: "factory airfrog")
#   SITE     airfrog-site (default: beside this repository)
#   TEST_PINS  the key of a model. Builds the test models of
#            airfrog-site's tests/fixtures/models.toml (`ci/schema.py
#            --test`), named as model arguments, with this model's pin
#            table and sdkconfig.model file, which must be for the same
#            ESP-IDF target. For tests only.
#
# The apps are apps/factory, the factory app and the bootloader, and
# apps/airfrog, the product firmware. The files that commission an Airfrog, from
# builds of both, go to build/airfrog/<model>/release/
# (ci/release-files.py). Airfrog's internal JS setup module, which the product
# firmware embeds, goes to build/airfrog/<model>/setup.js.
#
# Installs or checks the pinned ESP-IDF and Python first, through
# ci/install-esp-idf.sh and ci/install-python.sh. INSTALL_DIR is where they go
# (default: /opt/espressif). WAMR's source comes from ci/fetch-wamr.sh, which
# WAMR_SRC is passed to, Monocypher's from ci/fetch-monocypher.sh and the home
# page's noble.js from ci/vendor-noble.sh.
#
# AIRFROG_KEYS and AIRFROG_MANIFEST replace the release keys and the Airfrog
# manifest's address built into the firmware (apps/airfrog/release-keys.cmake).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
INSTALL_DIR="${INSTALL_DIR:-/opt/espressif}"
SITE="${SITE:-${ROOT}/../airfrog-site}"

export IDF_TOOLS_PATH="${IDF_TOOLS_PATH:-${INSTALL_DIR}/tools}"
export IDF_PYTHON_CHECK_CONSTRAINTS=no
export PATH="$("${SCRIPT_DIR}/install-python.sh" "${INSTALL_DIR}"):${PATH}"
idf_dir="$("${SCRIPT_DIR}/install-esp-idf.sh" "${INSTALL_DIR}")"
# export.sh reads unset variables.
set +u
. "${idf_dir}/export.sh" >/dev/null
set -u
"${SCRIPT_DIR}/fetch-wamr.sh" >/dev/null
"${SCRIPT_DIR}/fetch-monocypher.sh" >/dev/null
"${SCRIPT_DIR}/vendor-noble.sh"

schema=("${SITE}/ci/schema.py")
test_args=()
if [ -n "${TEST_PINS:-}" ]; then
    if [ $# -eq 0 ]; then
        echo "TEST_PINS requires the models to build" >&2
        exit 1
    fi
    schema=("${SITE}/ci/schema.py" --test)
    test_args=(-DAF_MODEL_TEST=ON -DAF_MODEL_PINS="${TEST_PINS}")
fi

models=("$@")
if [ ${#models[@]} -eq 0 ]; then
    keys="$(python "${schema[@]}" models)"
    models=(${keys})
fi

for app in ${APPS:-factory airfrog}; do
    for model in "${models[@]}"; do
        target="$(python "${schema[@]}" model "${model}" target)"
        build="${ROOT}/build/${app}/${model}"
        # ESP-IDF reads the defaults files and Kconfig defaults only into a new
        # sdkconfig and keeps an existing one. Removing it makes ESP-IDF
        # recompile almost everything, so it is removed only when one of them
        # is newer.
        for defaults in "${ROOT}/sdkconfig.defaults" "${ROOT}/sdkconfig.boot" \
                        "${ROOT}/apps/${app}"/sdkconfig.defaults* \
                        "${ROOT}/apps/${app}/sdkconfig.model.${TEST_PINS:-${model}}" \
                        "${ROOT}/apps/${app}"/main/Kconfig.projbuild; do
            if [ -f "${defaults}" ] && [ "${defaults}" -nt "${build}/sdkconfig" ]; then
                rm -f "${build}/sdkconfig"
                break
            fi
        done
        keys=()
        if [ "${app}" = airfrog ]; then
            keys=(-DAIRFROG_KEYS="${AIRFROG_KEYS:-}" -DAIRFROG_MANIFEST="${AIRFROG_MANIFEST:-}")
        fi
        idf.py -C "${ROOT}/apps/${app}" -B "${build}" -DIDF_TARGET="${target}" \
            -DAF_MODEL_KEY="${model}" ${test_args[@]+"${test_args[@]}"} ${keys[@]+"${keys[@]}"} \
            -DSDKCONFIG="${build}/sdkconfig" build
        if [ "${app}" = airfrog ]; then
            rm -rf "${build}/release"
            python "${SCRIPT_DIR}/release-files.py" ${test_args[@]+--test} "${model}" "${build}" \
                "${ROOT}/build/factory/${model}" "${build}/release"
            cp "${ROOT}/apps/airfrog/main/vendor/setup.js" "${build}/setup.js"
        fi
    done
done
