#!/usr/bin/env bash
#
# Build and run the host tests of components/protocol, components/bootrom,
# components/target, components/extensions, components/leds and
# components/recovery, into OUT.
# The bootrom and target tests run against swdhost's simulated target, the
# relay and target tests against test/model.c's model of One ROM's I2C device,
# and the factory app's request handling against the recovery firmware's own
# I2C device (onerom/src/oricp.c). Then
# runs airfrog-site's ci/urls.py check of this repository, which fails when a
# file contains a full airfrog.org or images.airfrog.org address, and its
# ci/schema.py check, which fails when a file this repository generates from
# airfrog-site's schema.toml, or a table in docs/websocket-protocol.md,
# differs from it.
# It also runs ci/schema.py's names check, which fails when a file contains the
# name of an unreleased model. It fails when apps/airfrog/main/vendor/setup.js
# or base.css differs from airfrog-site's ci/build-setup.sh's build.
# test/commit_test.sh tests the firmware build's commit ID,
# test/release_check_test.py ci/release-check.py and test/qemu_packets_test.py
# ci/qemu-packets.py.
# Monocypher comes from ci/fetch-monocypher.sh.
#
# Usage: ci/test.sh
#   CC       the host C compiler (default: cc)
#   OUT      where the tests are built (default: build/test)
#   SWDHOST  the swdhost repository (default: ../swdhost)
#   SITE     airfrog-site (default: ../airfrog-site), whose pinned Python runs
#            the checks and whose ci/build-setup.sh builds the setup module
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
SWDHOST="${SWDHOST:-${ROOT}/../swdhost}"
OUT="${OUT:-${ROOT}/build/test}"
mkdir -p "${OUT}"

FLAGS=(-std=c11 -D_POSIX_C_SOURCE=200809L -O1 -g -Wall -Wextra -Werror -pedantic
    -fsanitize=address,undefined -fno-sanitize-recover=all)
SWD=(-I"${SWDHOST}/include" -I"${SWDHOST}/src" -I"${SWDHOST}/test"
    "${SWDHOST}"/src/*.c "${SWDHOST}"/test/sim.c)
MONOCYPHER="$("${SCRIPT_DIR}/fetch-monocypher.sh")/src"
# Monocypher isn't written for -pedantic.
MONO=(-I"${MONOCYPHER}" -I"${MONOCYPHER}/optional" "${OUT}/monocypher.o"
    "${OUT}/monocypher-ed25519.o")
"${CC:-cc}" -std=c11 -O1 -g -fsanitize=address,undefined -I"${MONOCYPHER}" \
    -c "${MONOCYPHER}/monocypher.c" -o "${OUT}/monocypher.o"
"${CC:-cc}" -std=c11 -O1 -g -fsanitize=address,undefined -I"${MONOCYPHER}" \
    -I"${MONOCYPHER}/optional" -c "${MONOCYPHER}/optional/monocypher-ed25519.c" \
    -o "${OUT}/monocypher-ed25519.o"

"${CC:-cc}" "${FLAGS[@]}" \
    -I"${ROOT}/components/protocol" -I"${ROOT}/test" "${MONO[@]}" \
    "${ROOT}"/components/protocol/*.c "${ROOT}"/test/test.c \
    "${ROOT}"/test/relay_test.c "${ROOT}"/test/model.c \
    -o "${OUT}/protocol-test"

"${CC:-cc}" "${FLAGS[@]}" \
    -I"${ROOT}/components/protocol" -I"${ROOT}/components/extensions" \
    -I"${ROOT}/components/extensions/include" -I"${ROOT}/test" "${MONO[@]}" \
    "${ROOT}"/components/extensions/module.c "${ROOT}"/test/extensions_module_test.c \
    -o "${OUT}/extensions-module-test"
"${OUT}/extensions-module-test"

"${CC:-cc}" "${FLAGS[@]}" \
    -I"${ROOT}/components/protocol" -I"${ROOT}/components/extensions" \
    -I"${ROOT}/components/extensions/include" -I"${ROOT}/test" "${MONO[@]}" \
    "${ROOT}"/components/extensions/net.c "${ROOT}"/test/extensions_net_test.c \
    -o "${OUT}/extensions-net-test"
"${OUT}/extensions-net-test"

"${CC:-cc}" "${FLAGS[@]}" \
    -I"${ROOT}/components/protocol" -I"${ROOT}/components/extensions" \
    -I"${ROOT}/test" "${MONO[@]}" \
    "${ROOT}"/components/extensions/extensions.c \
    "${ROOT}"/components/extensions/ext_command.c \
    "${ROOT}"/components/protocol/sha256.c "${ROOT}"/components/protocol/proto.c \
    "${ROOT}"/components/protocol/command.c "${ROOT}"/components/protocol/serial.c \
    "${ROOT}"/components/protocol/signature.c \
    "${ROOT}"/test/extensions_test.c \
    -o "${OUT}/extensions-test"
"${OUT}/extensions-test"
"${OUT}/protocol-test"

"${CC:-cc}" "${FLAGS[@]}" \
    -I"${ROOT}/components/protocol" -I"${ROOT}/components/bootrom" "${SWD[@]}" \
    "${MONO[@]}" "${ROOT}"/components/protocol/proto.c "${ROOT}"/components/protocol/sha256.c \
    "${ROOT}"/components/bootrom/bootrom.c "${ROOT}"/test/bootrom_test.c \
    -o "${OUT}/bootrom-test"
"${OUT}/bootrom-test"

"${CC:-cc}" "${FLAGS[@]}" \
    -I"${ROOT}/components/protocol" -I"${ROOT}/components/bootrom" "${SWD[@]}" \
    "${MONO[@]}" "${ROOT}"/components/protocol/proto.c "${ROOT}"/components/protocol/sha256.c \
    "${ROOT}"/components/bootrom/rp2040.c "${ROOT}"/test/rp2040_test.c \
    -o "${OUT}/rp2040-test"
"${OUT}/rp2040-test"

"${CC:-cc}" "${FLAGS[@]}" \
    -I"${ROOT}/components/protocol" -I"${ROOT}/components/bootrom" \
    -I"${ROOT}/components/target" -I"${ROOT}/components/pins" -I"${ROOT}/test" \
    "${SWD[@]}" "${MONO[@]}" \
    "${ROOT}"/components/protocol/*.c "${ROOT}"/components/bootrom/*.c \
    "${ROOT}"/components/target/*.c "${ROOT}"/test/target_test.c \
    "${ROOT}"/test/model.c \
    -o "${OUT}/target-test"
"${OUT}/target-test"

"${CC:-cc}" "${FLAGS[@]}" -I"${ROOT}/components/leds" -I"${ROOT}/components/protocol" \
    -I"${ROOT}/components/recovery" -I"${ROOT}/test" \
    "${ROOT}"/components/leds/status_led.c "${ROOT}"/test/leds_test.c \
    -o "${OUT}/leds-test"
"${OUT}/leds-test"

"${CC:-cc}" "${FLAGS[@]}" -I"${ROOT}/components/recovery" -I"${ROOT}/components/protocol" \
    -I"${ROOT}/test" "${ROOT}"/components/recovery/pattern.c "${ROOT}"/test/recovery_test.c \
    -o "${OUT}/recovery-test"
"${OUT}/recovery-test"

"${CC:-cc}" "${FLAGS[@]}" \
    -I"${ROOT}/components/recovery" -I"${ROOT}/components/protocol" \
    -I"${ROOT}/onerom/src" -I"${ROOT}/test" "${MONO[@]}" \
    "${ROOT}"/components/recovery/request.c "${ROOT}"/components/protocol/proto.c \
    "${ROOT}"/components/protocol/sha256.c "${ROOT}"/components/protocol/relay.c \
    "${ROOT}"/onerom/src/oricp.c "${ROOT}"/test/factory_test.c \
    -o "${OUT}/factory-test"
"${OUT}/factory-test"
"${ROOT}/test/commit_test.sh"

SITE="${SITE:-${ROOT}/../airfrog-site}"
PYTHON="$("${SITE}/ci/install-python.sh")/python3"
"${PYTHON}" "${ROOT}/test/release_check_test.py"
"${PYTHON}" "${ROOT}/test/qemu_packets_test.py"
"${PYTHON}" "${SITE}/ci/urls.py" check "${ROOT}"
"${PYTHON}" "${SITE}/ci/schema.py" check v2 "${ROOT}"
"${PYTHON}" "${SITE}/ci/schema.py" check names "${ROOT}"
"${SITE}/ci/build-setup.sh"
for file in setup.js base.css; do
    if ! cmp -s "${SITE}/build/setup/${file}" "${ROOT}/apps/airfrog/main/vendor/${file}"; then
        echo "apps/airfrog/main/vendor/${file} is out of date. Run ci/vendor-setup.sh." >&2
        exit 1
    fi
done
