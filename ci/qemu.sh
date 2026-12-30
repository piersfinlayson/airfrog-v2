#!/usr/bin/env bash
#
# Build the product firmware with QEMU's Ethernet in place of WiFi, boot it in
# QEMU and run test/qemu_ws.py against its HTTP server and WebSocket.
#
# Usage: ci/qemu.sh [model...]
#        ci/qemu.sh --serve model
#   model  a model's key in airfrog-site's schema.toml, for example mini
#            (default: every model)
#   --serve  boots the firmware and leaves it running without the tests, for
#            a client, for example onerom, on 127.0.0.1:PORT. Airfrog accepts
#            Host 127.0.0.1 once it is one of its host aliases.
#   TEST_PINS  the key of a model. Builds and tests the test models of
#            airfrog-site's tests/fixtures/models.toml (`ci/schema.py
#            --test`), named as model arguments, with this model's pin
#            table and sdkconfig.model file, which must be for the same
#            ESP-IDF target. For tests only.
#
# The firmware is built with swdhost's simulated RP2350 in place of One ROM
# (CONFIG_AIRFROG_QEMU_TARGET), from the swdhost repository beside this one.
# QEMU's flash is 8 MB, and the simulated RP2350's flash is above Airfrog's
# 4 MB.
#
# Each model boots from its release files (ci/release-files.py), as
# commissioning writes them, with the factory app built for it. test/qemu_ws.py
# runs first. QEMU is then stopped and started again on the same flash, and
# test/qemu_ws.py --restarted checks what the extension it left installed
# kept. test/qemu_ota.py, which uses serial and updates the firmware, runs next,
# in a run that allows restarts. test/qemu_recovery.py runs last, once for each
# of its cases, each on the flash the case requires: the main app under the
# bootloader versions 1 and 2, and the factory app, with the factory app
# built again with sdkconfig.qemu-pattern and sdkconfig.qemu-button for the
# reason the bootloader records. Each factory app build has sdkconfig.qemu, as
# QEMU reads every GPIO low.
#
# test/release_files_test.py runs first.
#
# SITE is airfrog-site (default: beside this repository), whose schema.toml
# defines the models and each one's ESP-IDF target.
#
# QEMU is Espressif's release in ci/qemu-version, which ci/install-qemu.sh
# installs. Builds go to OUT/<model>/ (default: build/qemu). QEMU's serial port
# is TCP port SERIAL_PORT. Each run's serial output also goes to its own log
# in OUT/<model>/: uart.log with --serve, else uart-ws.log, uart-restarted.log,
# uart-ota.log and uart-recovery-<case>.log. QEMU only logs serial output while
# something is connected to the serial port.
#
# Each test run also records the packets of QEMU's network, in a .pcap file
# beside its log, and the network card's receive events, in a -card.log file.
# When a test fails, the last 200 lines of the log are printed, then
# ci/qemu-packets.py displays the recording's last packets, and both files are
# kept. A passing run's are removed.
#
# WAMR's source comes from ci/fetch-wamr.sh, which WAMR_SRC is passed to,
# Monocypher's from ci/fetch-monocypher.sh and the home page's noble.js from
# ci/vendor-noble.sh.
#
# test/make_keys.py generates the tests' keys into build/test-keys once. The
# firmware is built with its test release key and backup key, and the
# Airfrog manifest's address http://127.0.0.1:MANIFEST_PORT/manifest.json
# (default port 18190), where test/qemu_home_page.py serves it.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
INSTALL_DIR="${INSTALL_DIR:-/opt/espressif}"
PORT="${PORT:-18080}"
SERIAL_PORT="${SERIAL_PORT:-18082}"
SITE="${SITE:-${ROOT}/../airfrog-site}"
OUT="${OUT:-${ROOT}/build/qemu}"

export IDF_TOOLS_PATH="${IDF_TOOLS_PATH:-${INSTALL_DIR}/tools}"
export IDF_PYTHON_CHECK_CONSTRAINTS=no
python_bin="$("${SCRIPT_DIR}/install-python.sh" "${INSTALL_DIR}")"
export PATH="${python_bin}:${PATH}"
idf_dir="$("${SCRIPT_DIR}/install-esp-idf.sh" "${INSTALL_DIR}")"
qemu_bin="$("${SCRIPT_DIR}/install-qemu.sh" "${INSTALL_DIR}")"
# export.sh reads unset variables.
set +u
. "${idf_dir}/export.sh" >/dev/null
set -u
export PATH="${qemu_bin}:${PATH}"
"${SCRIPT_DIR}/fetch-wamr.sh" >/dev/null
"${SCRIPT_DIR}/fetch-monocypher.sh" >/dev/null
"${SCRIPT_DIR}/vendor-noble.sh"
# The build and the tests read both.
AIRFROG_KEYS="$(python -I "${ROOT}/test/make_keys.py" --keys)"
AIRFROG_MANIFEST="http://127.0.0.1:${MANIFEST_PORT:-18190}/manifest.json"
export AIRFROG_KEYS AIRFROG_MANIFEST

serve=0
if [ "${1:-}" = --serve ]; then
    serve=1
    shift
    if [ $# -ne 1 ]; then
        echo "--serve takes one model" >&2
        exit 1
    fi
fi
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

status=0
if [ "${serve}" = 0 ] && ! python -I "${ROOT}/test/release_files_test.py"; then
    status=1
fi
for model in "${models[@]}"; do
    target="$(python "${schema[@]}" model "${model}" target)"
    build="${OUT}/${model}"
    # ESP-IDF reads the defaults files only into a new sdkconfig and keeps an
    # existing one, so a changed default wouldn't reach an old build.
    rm -f "${build}/sdkconfig"
    idf.py -C "${ROOT}/apps/airfrog" -B "${build}" -DIDF_TARGET="${target}" \
        -DAF_MODEL_KEY="${model}" ${test_args[@]+"${test_args[@]}"} -DSDKCONFIG="${build}/sdkconfig" \
        -DAIRFROG_SDKCONFIG_EXTRA="${ROOT}/apps/airfrog/sdkconfig.qemu" \
        -DAIRFROG_KEYS="${AIRFROG_KEYS}" -DAIRFROG_MANIFEST="${AIRFROG_MANIFEST}" build
    for factory_case in "" pattern button; do
        factory_build="${OUT}/${model}-factory${factory_case:+-${factory_case}}"
        extra="${ROOT}/apps/factory/sdkconfig.qemu"
        if [ -n "${factory_case}" ]; then
            extra="${extra};${ROOT}/apps/factory/sdkconfig.qemu-${factory_case}"
        fi
        rm -f "${factory_build}/sdkconfig"
        idf.py -C "${ROOT}/apps/factory" -B "${factory_build}" -DIDF_TARGET="${target}" \
            -DAF_MODEL_KEY="${model}" ${test_args[@]+"${test_args[@]}"} \
            -DSDKCONFIG="${factory_build}/sdkconfig" \
            -DAIRFROG_SDKCONFIG_EXTRA="${extra}" build
    done
    export AIRFROG_SDKCONFIG="${build}/sdkconfig"
    # The app commissioning writes to ota_0, whose SHA-256 GET_FW_INFO returns.
    export AIRFROG_APP="${build}/release/airfrog-${model}.bin"
    AIRFROG_MODEL="$(python "${schema[@]}" model "${model}" value)"
    export AIRFROG_MODEL
    export AIRFROG_FACTORY_APP="${OUT}/${model}-factory/airfrog-factory.bin"
    rm -rf "${build}/release"
    python "${SCRIPT_DIR}/release-files.py" ${test_args[@]+--test} "${model}" "${build}" "${OUT}/${model}-factory" \
        "${build}/release"
    factory="${build}/release/airfrog-${model}.factory.bin"
    flash() {
        python -c "import sys; d = open(sys.argv[1], 'rb').read(); \
open(sys.argv[2], 'wb').write(d + b'\xff' * ((8 << 20) - len(d)))" \
            "${factory}" "${build}/flash.bin"
    }
    # Writes each FILE at OFFSET in the flash, or zeroes 4 KB there for -.
    write_flash() {
        python -c "import sys
f = open(sys.argv[1], 'r+b')
for i in range(2, len(sys.argv), 2):
    f.seek(int(sys.argv[i], 0))
    f.write(bytes(4096) if sys.argv[i + 1] == '-' else open(sys.argv[i + 1], 'rb').read())" \
            "${build}/flash.bin" "$@"
    }

    if [ "${target}" = esp32c3 ]; then
        qemu=qemu-system-riscv32
    else
        qemu=qemu-system-xtensa
    fi
    qemu_args=(-M "${target}" -m 4M -nographic
        -drive "file=${build}/flash.bin,if=mtd,format=raw"
        -nic "user,id=net,model=open_eth,hostfwd=tcp:127.0.0.1:${PORT}-:80"
        -monitor none)
    # Sets serial_args to QEMU's serial port with its output in log $2. With
    # $1 on, QEMU waits for a client before it starts the firmware.
    serial() {
        serial_args=(-chardev
            "socket,id=serial,host=127.0.0.1,port=${SERIAL_PORT},server=on,wait=$1,logfile=$2"
            -serial chardev:serial)
    }
    # Sets record_args to record the network's packets in pcap and the card's
    # receive events in card_log, both beside log $1.
    record() {
        pcap="${1%.log}.pcap"
        card_log="${1%.log}-card.log"
        keep_pcap=0
        record_args=(-object "filter-dump,id=dump,netdev=net,file=${pcap}"
            -trace "open_eth_receive*" -msg timestamp=on -D "${card_log}")
    }
    # A test failed. Prints the last 200 lines of its run's log.
    failed() {
        status=1
        keep_pcap=1
        echo "Last 200 lines of $1:" >&2
        tail -n 200 "$1" >&2
    }
    # Stops QEMU. A QEMU whose CPU thread hangs holding its lock doesn't act
    # on SIGTERM, so it is killed after 10 s and the run fails. After a failed
    # test, displays the recording's last packets.
    stop_qemu() {
        kill "${qemu_pid}" 2>/dev/null || true
        for _ in $(seq 1 50); do
            kill -0 "${qemu_pid}" 2>/dev/null || break
            sleep 0.2
        done
        if kill -0 "${qemu_pid}" 2>/dev/null; then
            echo "QEMU didn't stop on SIGTERM within 10 s, so it was killed" >&2
            kill -9 "${qemu_pid}" 2>/dev/null || true
            status=1
        fi
        wait "${qemu_pid}" 2>/dev/null || true
        if [ "${keep_pcap}" = 0 ]; then
            rm -f "${pcap}" "${card_log}"
        else
            "${python_bin}/python3" -I "${SCRIPT_DIR}/qemu-packets.py" "${pcap}" "${card_log}" >&2 ||
                echo "Couldn't display ${pcap}" >&2
        fi
    }
    flash
    if [ "${serve}" = 1 ]; then
        log="${build}/uart.log"
        serial off "${log}"
        echo "Airfrog on 127.0.0.1:${PORT}, serial on 127.0.0.1:${SERIAL_PORT}, its log in ${log}" >&2
        exec "${qemu}" "${qemu_args[@]}" "${serial_args[@]}"
    fi
    rm -f "${build}"/uart-*.pcap "${build}"/uart-*-card.log
    log="${build}/uart-ws.log"
    serial off "${log}"
    record "${log}"
    "${qemu}" -no-reboot "${qemu_args[@]}" "${serial_args[@]}" "${record_args[@]}" &
    qemu_pid=$!
    echo "Testing ${model}" >&2
    if ! "${python_bin}/python3" -I -u "${ROOT}/test/qemu_ws.py" "${PORT}" \
        "${SERIAL_PORT}"; then
        failed "${log}"
    fi
    stop_qemu

    log="${build}/uart-restarted.log"
    serial off "${log}"
    record "${log}"
    "${qemu}" -no-reboot "${qemu_args[@]}" "${serial_args[@]}" "${record_args[@]}" &
    qemu_pid=$!
    echo "Testing ${model} after a restart" >&2
    if ! "${python_bin}/python3" -I -u "${ROOT}/test/qemu_ws.py" "${PORT}" \
        "${SERIAL_PORT}" --restarted; then
        failed "${log}"
    fi
    stop_qemu

    flash
    log="${build}/uart-ota.log"
    serial off "${log}"
    record "${log}"
    "${qemu}" "${qemu_args[@]}" "${serial_args[@]}" "${record_args[@]}" &
    qemu_pid=$!
    echo "Testing ${model}'s serial and update" >&2
    if ! "${python_bin}/python3" -I -u "${ROOT}/test/qemu_ota.py" "${PORT}" "${SERIAL_PORT}" \
        "${build}/release/airfrog-${model}.bin"; then
        failed "${log}"
    fi
    stop_qemu

    app="${build}/release/airfrog-${model}.bin"
    for recovery_case in v2 button v1 fallback selected idle pattern damaged erased nocommit; do
        reboot=()
        case "${recovery_case}" in
            v2) flash ;;
            # On v2's flash, with the extension it installed.
            button) write_flash 0x0 "${OUT}/${model}-factory-button/bootloader/bootloader.bin" ;;
            v1) flash; write_flash 0x0 "${build}/bootloader/bootloader.bin" ;;
            fallback) flash; write_flash 0x1d0000 "${app}" 0x50000 -; reboot=(-no-reboot) ;;
            # On fallback's flash.
            selected) ;;
            idle) flash; write_flash 0x50000 - ;;
            pattern)
                flash
                write_flash 0x0 "${OUT}/${model}-factory-pattern/bootloader/bootloader.bin" \
                    0x10000 "${OUT}/${model}-factory-pattern/airfrog-factory.bin"
                ;;
            damaged)
                flash
                write_flash 0x0 "${OUT}/${model}-factory-pattern/bootloader/bootloader.bin" \
                    0x10000 -
                ;;
            erased)
                flash
                python -c "import sys; open(sys.argv[1], 'wb').write(b'\xff' * 0x40000)" "${build}/erased.bin"
                write_flash 0x10000 "${build}/erased.bin"
                ;;
            nocommit)
                flash
                # The released bootloader with zeros for its commit, and the
                # image's checksum and SHA-256 to match.
                python -c "import hashlib, sys
sys.path.insert(0, sys.argv[1])
import awp
d = bytearray(open(sys.argv[2], 'rb').read())
at = slice(awp.BOOTLOADER_COMMIT_OFFSET, awp.BOOTLOADER_COMMIT_OFFSET + awp.IMAGE_COMMIT_LEN)
for byte in d[at]:
    d[-33] ^= byte
d[at] = bytes(awp.IMAGE_COMMIT_LEN)
d[-32:] = hashlib.sha256(d[:-32]).digest()
open(sys.argv[3], 'wb').write(d)" "${SCRIPT_DIR}" "${OUT}/${model}-factory/bootloader/bootloader.bin" \
                    "${build}/nocommit.bin"
                write_flash 0x0 "${build}/nocommit.bin"
                ;;
        esac
        # QEMU starts the firmware once test/qemu_recovery.py connects to its
        # serial port, so the test reads the bootloader's output.
        log="${build}/uart-recovery-${recovery_case}.log"
        serial on "${log}"
        record "${log}"
        "${qemu}" ${reboot[@]+"${reboot[@]}"} "${qemu_args[@]}" "${serial_args[@]}" \
            "${record_args[@]}" &
        qemu_pid=$!
        echo "Testing ${model}'s recovery: ${recovery_case}" >&2
        if ! "${python_bin}/python3" -I -u "${ROOT}/test/qemu_recovery.py" "${PORT}" \
            "${SERIAL_PORT}" "${recovery_case}"; then
            failed "${log}"
        fi
        stop_qemu
    done
done
exit "${status}"
