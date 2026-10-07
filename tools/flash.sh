#!/usr/bin/env bash
# Flash the PlatformIO build to a board with esptool (no PlatformIO needed at flash time).
#
# Usage: tools/flash.sh <serial-port> [--erase]
#   --erase   erase the whole flash first (first install: removes old NVS data, e.g. Meshtastic)
set -euo pipefail

if [[ $# -lt 1 ]]; then
    echo "usage: $0 <serial-port> [--erase]" >&2
    exit 2
fi
PORT=$1
ERASE=${2:-}
ESPTOOL=${ESPTOOL:-esptool}
BUILD=${BUILD:-.pio/build/tlora_v21_16}

for f in bootloader.bin partitions.bin ota_data_initial.bin firmware.bin; do
    [[ -f "$BUILD/$f" ]] || { echo "missing $BUILD/$f — run 'pio run' first" >&2; exit 1; }
done

if [[ "$ERASE" == "--erase" ]]; then
    "$ESPTOOL" --chip esp32 --port "$PORT" --baud 921600 erase-flash
fi
"$ESPTOOL" --chip esp32 --port "$PORT" --baud 921600 write-flash -z \
    --flash-mode keep --flash-freq keep --flash-size keep \
    0x1000  "$BUILD/bootloader.bin" \
    0x8000  "$BUILD/partitions.bin" \
    0xf000  "$BUILD/ota_data_initial.bin" \
    0x20000 "$BUILD/firmware.bin"
