#!/usr/bin/env bash
#
# Build a release and write the artifacts to dist/. Nothing here touches the
# repository: the sources, the version in main/version.h and the git history are
# read, and everything produced lands in dist/ (gitignored, like build/).
#
#   make release              # builds, then runs this
#   tools/release.sh          # same, against the existing build/
#
# What is produced (VERSION is APP_VERSION from main/version.h):
#
#   dist/airring-VERSION.bin          the application image. This is the file
#                                     the web panel's update form uploads: it
#                                     goes into the inactive OTA slot at
#                                     runtime, not to a fixed offset.
#   dist/airring-VERSION-full.bin     the merged image (bootloader + partition
#                                     table + otadata + application) that the
#                                     web installer publishes at offset 0. The
#                                     app-only image does not boot if flashed
#                                     there: this one does.
#   dist/airring-VERSION.json         the release manifest: identity, size and
#                                     SHA-256 of both artifacts, plus the
#                                     partition facts an installer needs.
#   dist/SHA256SUMS                   the two lines above, in `sha256sum -c`
#                                     format.
#
# On integrity and authenticity, because the manifest talks about hashes: these
# are SHA-256 checksums of the artifacts, which detect a corrupted download.
# They are NOT a signature and they do NOT identify the publisher: this project
# has Secure Boot and signed manifests disabled, deliberately, because enabling
# them is a one-way eFuse decision. See "Firmware lifecycle" in README.md.
#
# No key material is read, written or needed.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${ROOT}"

BUILD_DIR="${BUILD_DIR:-build}"
OUT_DIR="${OUT_DIR:-dist}"

APP_BIN="${BUILD_DIR}/monitor_sen66.bin"

die() {
	echo "release: $*" >&2
	exit 1
}

# ---------------------------------------------------------------- identity

VERSION="$(sed -n 's/^#define[[:space:]]\+APP_VERSION[[:space:]]\+"\(.*\)".*/\1/p' \
	main/version.h)"

[ -n "${VERSION}" ] || die "APP_VERSION not found in main/version.h"

# The same fallback the firmware uses when git is unavailable. It is recorded,
# not required: a release built from a tarball is still a release.
REVISION="$(git -C "${ROOT}" rev-parse --short HEAD 2>/dev/null || true)"
if [ -n "${REVISION}" ]; then
	if ! git -C "${ROOT}" diff --quiet 2>/dev/null; then
		REVISION="${REVISION}-dirty"
	fi
else
	REVISION="unknown"
fi

# The build type the firmware reports, derived the same way main/CMakeLists.txt
# derives it, so the manifest and /api/firmware agree.
BUILD_TYPE="release"
if grep -q '^CONFIG_COMPILER_OPTIMIZATION_DEBUG=y' sdkconfig 2>/dev/null; then
	BUILD_TYPE="debug"
fi

# ---------------------------------------------------------------- artifacts

[ -f "${APP_BIN}" ] || die "${APP_BIN} missing: run 'idf.py build' first"
[ -f "${BUILD_DIR}/bootloader/bootloader.bin" ] ||
	die "${BUILD_DIR}/bootloader/bootloader.bin missing"
[ -f "${BUILD_DIR}/partition_table/partition-table.bin" ] ||
	die "${BUILD_DIR}/partition_table/partition-table.bin missing"
[ -f "${BUILD_DIR}/ota_data_initial.bin" ] ||
	die "${BUILD_DIR}/ota_data_initial.bin missing"

mkdir -p "${OUT_DIR}"

APP_OUT="${OUT_DIR}/airring-${VERSION}.bin"
FULL_OUT="${OUT_DIR}/airring-${VERSION}-full.bin"

cp "${APP_BIN}" "${APP_OUT}"

# The installer image. Offsets are the ones in partitions.csv and they are the
# ones the boot ROM and the bootloader expect at 0x0: a merged image is only
# correct if its layout matches the partition table it carries.
#
#   bootloader      0x0
#   partition table 0x8000
#   otadata         0xf000   (both slots blank: the bootloader picks ota_0)
#   application     0x20000  (ota_0)
#
# Otadata is included ON PURPOSE: without it a device that had once booted from
# ota_1 would keep booting from ota_1 after an install.
if command -v python3 >/dev/null 2>&1; then
	python3 - "${BUILD_DIR}" "${FULL_OUT}" <<'PY'
import os
import sys

build, out = sys.argv[1], sys.argv[2]

parts = [
    (0x0, os.path.join(build, "bootloader", "bootloader.bin")),
    (0x8000, os.path.join(build, "partition_table", "partition-table.bin")),
    (0xF000, os.path.join(build, "ota_data_initial.bin")),
    (0x20000, os.path.join(build, "monitor_sen66.bin")),
]

for _, path in parts:
    if not os.path.isfile(path):
        sys.exit("release: missing %s" % path)

with open(out, "wb") as f:
    for offset, path in parts:
        data = open(path, "rb").read()
        f.seek(offset)
        f.write(data)
    f.truncate()
PY
else
	die "python3 is required to merge the installer image"
fi

# ---------------------------------------------------------------- manifest

sha256_of() {
	if command -v sha256sum >/dev/null 2>&1; then
		sha256sum "$1" | cut -d' ' -f1
	else
		shasum -a 256 "$1" | cut -d' ' -f1
	fi
}

APP_SHA="$(sha256_of "${APP_OUT}")"
FULL_SHA="$(sha256_of "${FULL_OUT}")"
APP_SIZE="$(wc -c <"${APP_OUT}" | tr -d ' ')"
FULL_SIZE="$(wc -c <"${FULL_OUT}" | tr -d ' ')"
GENERATED="$(date -u +%Y-%m-%dT%H:%M:%SZ)"

# The application slot size is the limit the OTA path enforces. It is read from
# the partition table source so a repartition cannot leave the manifest lying.
SLOT_SIZE_HEX="$(awk -F, '/^[[:space:]]*ota_0[[:space:]]*,/ {print $5}' partitions.csv |
	tr -d '[:space:]')"
[ -n "${SLOT_SIZE_HEX}" ] || SLOT_SIZE_HEX="unknown"

# Minimum configuration schema a device must already run to accept this image.
# Read from the same header the firmware compiles, so it cannot drift.
SCHEMA="$(sed -n 's/^#define[[:space:]]\+FW_CONFIG_SCHEMA[[:space:]]\+\([0-9]\+\)U.*/\1/p' \
	main/fw_meta.h)"
[ -n "${SCHEMA}" ] || SCHEMA="unknown"

MANIFEST="${OUT_DIR}/airring-${VERSION}.json"

cat >"${MANIFEST}" <<EOF
{
  "product": "AirRing",
  "device": "Monitor SEN66",
  "project": "monitor_sen66",
  "version": "${VERSION}",
  "revision": "${REVISION}",
  "build": "${BUILD_TYPE}",
  "chip": "esp32s3",
  "generated": "${GENERATED}",
  "config_schema": ${SCHEMA},
  "app_slot_size": "${SLOT_SIZE_HEX}",
  "artifacts": {
    "application": {
      "file": "$(basename "${APP_OUT}")",
      "size": ${APP_SIZE},
      "sha256": "${APP_SHA}",
      "offset": null,
      "use": "upload from the panel's Firmware card (written to the inactive OTA slot)"
    },
    "installer": {
      "file": "$(basename "${FULL_OUT}")",
      "size": ${FULL_SIZE},
      "sha256": "${FULL_SHA}",
      "offset": "0x0",
      "use": "web installer or esptool: merged bootloader + partition table + otadata + application"
    }
  },
  "integrity": {
    "algorithm": "sha256",
    "meaning": "detects a corrupted download; it is not a signature and does not identify the publisher",
    "secure_boot": false,
    "signed_manifest": false
  }
}
EOF

(
	cd "${OUT_DIR}"
	{
		printf '%s  %s\n' "${APP_SHA}" "$(basename "${APP_OUT}")"
		printf '%s  %s\n' "${FULL_SHA}" "$(basename "${FULL_OUT}")"
	} >SHA256SUMS
)

cat <<EOF

release: ${VERSION} (${REVISION}, ${BUILD_TYPE})
  ${OUT_DIR}/$(basename "${APP_OUT}")       ${APP_SIZE} bytes  (application, for OTA)
  ${OUT_DIR}/$(basename "${FULL_OUT}")  ${FULL_SIZE} bytes  (installer, for offset 0x0)
  ${OUT_DIR}/$(basename "${MANIFEST}")

  sha256  ${APP_SHA}
  sha256  ${FULL_SHA}

Next, for the web installer (gh-pages branch, no CI publishes it):

  1. Bump APP_VERSION in main/version.h before building if it was not bumped.
  2. Copy airring-${VERSION}-full.bin to firmware/ and update
     firmware/manifest.json with "version": "${VERSION}" and its new "path".
  3. Review the UI captures in img/ if the UI changed.
  4. Verify SHA256SUMS on the published files.

The application image does NOT boot at offset 0x0: only the -full image does.
EOF
