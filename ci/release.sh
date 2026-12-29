#!/usr/bin/env bash
#
# Publish a release of one firmware in an images.airfrog.org checkout, at the
# paths airfrog-site's urls.toml defines. FIRMWARE is the firmware's folder on
# images.airfrog.org:
# - airfrog-MODEL, a released model's Airfrog firmware, MODEL being the
#   model's key in airfrog-site's schema.toml: FIRMWARE_UPDATE_IMAGE,
#   FIRMWARE_FACTORY_IMAGE and FIRMWARE_FACTORY_FILES (ci/release-files.py),
#   and SETUP_MODULE, the Airfrog internal JS setup module the firmware
#   serves. The release is the build's version. The app is signed through the
#   signing server (airfrog-site's ci/signing.py sign-firmware), and
#   ci/release-app.sh publishes the release files made from the signed file.
# - onerom-airfrog-recovery, ONEROM_RECOVERY_FIRMWARE (ci/build-onerom.sh).
#   The release is the version in onerom/recovery-version.
# - onerom-airfrog-serial-recovery, ONEROM_SERIAL_RECOVERY_FIRMWARE
#   (ci/build-onerom.sh). The release is the version in
#   onerom/serial-recovery-version.
# - pico-airfrog-serial-adapter, PICO_SERIAL_ADAPTER_FIRMWARE
#   (ci/build-pico.sh). The release is the version in
#   pico/serial-adapter-version.
#
# Usage: ci/release.sh SITE IMAGES FIRMWARE [SIGNER [CACERT]]
#   SITE      the airfrog-site directory, for example ../airfrog-site
#   IMAGES    the images.airfrog.org directory, for example ../images.airfrog.org
#   FIRMWARE  the firmware, for example airfrog-mini
#   SIGNER    the signing server, for example https://HOST:8444. Airfrog
#             firmware requires it
#   CACERT    a CA certificate for the signing server's TLS
#
# Run ci/build.sh, ci/build-onerom.sh or ci/build-pico.sh first. A release's files aren't
# changed once published, so this fails when a file of the release exists
# with other contents, and when a file contains a name of a model not
# released. Airfrog firmware fails unless airfrog-site's
# commissioning/release-keys.js has the release key and the backup key and the
# firmware contains both and its AIRFROG_MANIFEST. It also fails when the factory
# app or the bootloader has changed since the model's last release in IMAGES
# without a higher version (ci/release-check.py).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
SITE="$(cd "$1" && pwd)"
IMAGES="$(cd "$2" && pwd)"
FIRMWARE="$3"
SIGNER="${4:-}"
CACERT="${5:-}"
python="$("${SITE}/ci/install-python.sh")/python3"

# publish(), at() and release_app().
. "${SCRIPT_DIR}/release-app.sh"

case "${FIRMWARE}" in
    onerom-airfrog-recovery)
        version="$(cat "${ROOT}/onerom/recovery-version")"
        publish "${ROOT}/build/onerom/onerom-airfrog-recovery.bin" "$(at ONEROM_RECOVERY_FIRMWARE)"
        exit 0
        ;;
    onerom-airfrog-serial-recovery)
        version="$(cat "${ROOT}/onerom/serial-recovery-version")"
        publish "${ROOT}/build/onerom/onerom-airfrog-serial-recovery.bin" \
            "$(at ONEROM_SERIAL_RECOVERY_FIRMWARE)"
        exit 0
        ;;
    pico-airfrog-serial-adapter)
        version="$(cat "${ROOT}/pico/serial-adapter-version")"
        publish "${ROOT}/build/pico/pico-airfrog-serial-adapter.uf2" "$(at PICO_SERIAL_ADAPTER_FIRMWARE)"
        exit 0
        ;;
esac

model="${FIRMWARE#airfrog-}"
if [ "${FIRMWARE}" = "${model}" ] \
    || [ "$("${python}" "${SITE}/ci/schema.py" model "${model}" released 2>/dev/null)" != true ]; then
    echo "${FIRMWARE} isn't a released model's Airfrog firmware or support firmware" >&2
    exit 1
fi

if [ -z "${SIGNER}" ]; then
    echo "Airfrog firmware is signed through the signing server. Provide SIGNER" >&2
    exit 1
fi
build="${ROOT}/build/airfrog/${model}"
# The firmware must contain both of release-keys.js's keys, the release key
# and the backup key, and its Airfrog manifest's address.
"${python}" - "${SITE}/commissioning/release-keys.js" "${build}/release/${FIRMWARE}.bin" <<'PY'
import re
import sys

text = open(sys.argv[1]).read()
keys = re.findall(r"'([0-9a-f]{64})'", re.search(r"RELEASE_KEYS = \[([^\]]*)\]", text).group(1))
image = open(sys.argv[2], "rb").read()
if len(keys) != 2:
    sys.exit(f"{sys.argv[1]} has {len(keys)} release keys, not the release key and the backup key")
for key in keys:
    if bytes.fromhex(key) not in image:
        sys.exit(f"{sys.argv[2]} doesn't contain release key {key}")
manifest = re.search(r"AIRFROG_MANIFEST = '([^']*)'", text).group(1)
if manifest.encode() not in image:
    sys.exit(f"{sys.argv[2]} doesn't contain the Airfrog manifest's address {manifest}")
PY

"${python}" "${SCRIPT_DIR}/release-check.py" "${model}" "${ROOT}/build/factory/${model}" \
    "$(version='*'; at FIRMWARE_FACTORY_FILES model="${model}")"

# The release files of the signed app, which release-files.py makes with
# ESP-IDF's environment.
release="${build}/release-signed"
rm -rf "${release}"
mkdir -p "${release}"
"${python}" "${SITE}/ci/signing.py" sign-firmware "${build}/release/${FIRMWARE}.bin" \
    --out "${release}/signed.bin" --signer "${SIGNER}" ${CACERT:+--cacert "${CACERT}"}
release_app "${model}" "${release}/signed.bin"
