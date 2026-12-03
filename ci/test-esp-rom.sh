#!/usr/bin/env bash
#
# Test the airfrog CLI's ROM loader client (rust/airfrog-cli/src/esp_rom.rs)
# against QEMU's ESP32-C3 in download mode, which runs the real ROM loader. The
# driver, examples/esp_rom.rs, writes factory files over random flash through
# QEMU's serial port, so USB, DTR and RTS aren't tested. Every byte of flash is
# checked afterwards. Responses are lost on the way to the client.
#
# Usage: ci/test-esp-rom.sh [DIR]
#   DIR  the factory files (default: build/airfrog/mini/release/airfrog-mini.factory)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
INSTALL_DIR="${INSTALL_DIR:-/opt/espressif}"
PORT="${PORT:-18082}"
OUT="${ROOT}/build/test"
RELEASE="${1:-${ROOT}/build/airfrog/mini/release/airfrog-mini.factory}"
mkdir -p "${OUT}"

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

(cd "${ROOT}/rust" && cargo build -q --release -p airfrog-cli --example esp_rom)
driver="${CARGO_TARGET_DIR:-${ROOT}/rust/target}/release/examples/esp_rom"

flash="${OUT}/esp-rom-flash.bin"
qemu_pid=
cleanup() {
    [ -z "${qemu_pid}" ] || kill "${qemu_pid}" 2>/dev/null || true
    wait 2>/dev/null || true
    qemu_pid=
}
trap cleanup EXIT

# run NAME TIMEOUTS [OP:N ...]
run() {
    local name="$1" timeouts="$2"
    shift 2
    "${python_bin}/python3" -c \
        "import os, sys; open(sys.argv[1], 'wb').write(os.urandom(4 << 20))" "${flash}"
    qemu-system-riscv32 -M esp32c3 -nographic -no-reboot \
        -drive "file=${flash},if=mtd,format=raw" \
        -global driver=esp32c3.gpio,property=strap_mode,value=0x02 \
        -serial "tcp:127.0.0.1:${PORT},server=on,wait=off" -monitor none &
    qemu_pid=$!
    sleep 1
    local status=0
    "${driver}" --tcp "${PORT}" "$@" "${RELEASE}" >"${OUT}/esp-rom-${name}.out" 2>&1 || status=$?
    cleanup
    if [ "${status}" -ne 0 ] ||
        [[ "$(tail -n 1 "${OUT}/esp-rom-${name}.out")" != *", ${timeouts} timeouts" ]]; then
        cat "${OUT}/esp-rom-${name}.out"
        echo "FAIL ${name}: expected a pass with ${timeouts} timeouts"
        exit 1
    fi
    "${python_bin}/python3" -I - "${flash}" "${RELEASE}" <<'EOF'
import json, os, sys
flash = open(sys.argv[1], 'rb').read()
release = json.load(open(os.path.join(sys.argv[2], 'commission.json')))
expected = bytearray(b'\xff' * len(flash))
for f in release['files']:
    data = open(os.path.join(sys.argv[2], f['file']), 'rb').read()
    expected[f['offset']:f['offset'] + len(data)] = data
diff = [i for i in range(len(flash)) if flash[i] != expected[i]]
if diff:
    sys.exit('Flash differs at %d bytes, the first at 0x%06x' % (len(diff), diff[0]))
EOF
    echo "pass ${name}: $(tail -n 1 "${OUT}/esp-rom-${name}.out")"
}

# Each OP:N loses the Nth response to ROM loader request OP: SPI_ATTACH 0d,
# CHANGE_BAUDRATE 0f, FLASH_BEGIN 02, FLASH_DEFL_BEGIN 10, SPI_FLASH_MD5 13,
# FLASH_DEFL_DATA 11, GET_SECURITY_INFO 14, SPI_SET_PARAMS 0b, READ_REG 0a and
# WRITE_REG 09.
run clean 0
run writes 6 0d:1 0f:1 02:2 10:2 13:3 11:11
run connect 5 14:1 0b:1 11:197 11:394 11:591
run registers 4 0a:1 0a:8 09:1 09:6
echo "The ROM loader client passes against QEMU"
