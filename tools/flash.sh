#!/usr/bin/env bash
# Flash the PlatformIO build to a board with esptool (no PlatformIO needed at flash time).
#
# Usage: tools/flash.sh <serial-port> [--erase]
#   --erase   erase the whole flash first (first install: removes old NVS data, e.g. Meshtastic)
#
# The otadata address is taken from partitions.csv, so the script follows the partition table.
# Changing the partition table on a board that already runs this firmware: tools/migrate_partitions.sh
set -euo pipefail

if [[ $# -lt 1 ]]; then
    echo "usage: $0 <serial-port> [--erase]" >&2
    exit 2
fi
PORT=$1
ERASE=${2:-}
ESPTOOL=${ESPTOOL:-esptool}
BUILD=${BUILD:-.pio/build/tlora_v21_16}
TABLE=${TABLE:-partitions.csv}

for f in bootloader.bin partitions.bin ota_data_initial.bin firmware.bin; do
    [[ -f "$BUILD/$f" ]] || { echo "missing $BUILD/$f — run 'pio run' first" >&2; exit 1; }
done
OTADATA=$(awk -F, '$1 ~ /^[ \t]*otadata[ \t]*$/ { gsub(/[ \t]/, "", $4); print $4 }' "$TABLE")
APP0=$(awk -F, '$1 ~ /^[ \t]*ota_0[ \t]*$/ { gsub(/[ \t]/, "", $4); print $4 }' "$TABLE")
[[ -n "$OTADATA" && -n "$APP0" ]] || { echo "otadata / ota_0 not found in $TABLE" >&2; exit 1; }

if [[ "$ERASE" == "--erase" ]]; then
    "$ESPTOOL" --chip esp32 --port "$PORT" --baud 921600 erase-flash
fi
"$ESPTOOL" --chip esp32 --port "$PORT" --baud 921600 write-flash -z \
    --flash-mode keep --flash-freq keep --flash-size keep \
    0x1000     "$BUILD/bootloader.bin" \
    0x8000     "$BUILD/partitions.bin" \
    "$OTADATA" "$BUILD/ota_data_initial.bin" \
    "$APP0"    "$BUILD/firmware.bin"

# Keep the exact build that went onto the board: a crash dump can only be decoded with the ELF
# of that build (firmware-archive/ is git-ignored; keep it, e.g. with the backups).
ARCHIVE=${ARCHIVE:-firmware-archive}
VER=$(sed -n 's/^#define FW_VERSION *"\(.*\)"/\1/p' src/app/version.h)
SHA=$(sha256sum "$BUILD/firmware.bin" | cut -c1-12)
mkdir -p "$ARCHIVE"
cp -p "$BUILD/firmware.elf" "$ARCHIVE/${VER}-${SHA}.elf"
cp -p "$BUILD/firmware.bin" "$ARCHIVE/${VER}-${SHA}.bin"
echo "flashed ${VER}-${SHA}; ELF kept in $ARCHIVE/"
