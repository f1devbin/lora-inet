#!/usr/bin/env bash
# Full flash backup of an ESP32 board (e.g. before replacing Meshtastic), with read-back verification.
#
# Usage: tools/backup_flash.sh <serial-port> <name> [output-dir]
#   serial-port  prefer a stable path: /dev/serial/by-id/usb-...
#   name         label used in the file name, e.g. "board-a"
#   output-dir   default: ./backup (ignored by git: dumps contain Wi-Fi passwords and keys from NVS)
#
# Restore later with:
#   esptool --port <serial-port> --baud 921600 write-flash 0 <file>.bin
set -euo pipefail

if [[ $# -lt 2 ]]; then
    echo "usage: $0 <serial-port> <name> [output-dir]" >&2
    exit 2
fi

PORT=$1
NAME=$2
DIR=${3:-backup}
ESPTOOL=${ESPTOOL:-esptool}
BAUD=${BAUD:-921600}

if ! command -v "$ESPTOOL" >/dev/null 2>&1; then
    echo "esptool not found (pip install esptool, or set ESPTOOL=...)" >&2
    exit 1
fi
if command -v fuser >/dev/null 2>&1 && fuser "$PORT" >/dev/null 2>&1; then
    echo "port is busy: $PORT (stop the service using it first)" >&2
    exit 1
fi

umask 077
mkdir -p "$DIR"
OUT="$DIR/${NAME}-full-$(date +%F-%H%M%S).bin"

"$ESPTOOL" --port "$PORT" --baud "$BAUD" flash-id
"$ESPTOOL" --port "$PORT" --baud "$BAUD" read-flash 0 ALL "$OUT"
"$ESPTOOL" --port "$PORT" --baud "$BAUD" verify-flash 0 "$OUT"

chmod 600 "$OUT"
( cd "$DIR" && sha256sum "$(basename "$OUT")" >> SHA256SUMS && chmod 600 SHA256SUMS )
echo "saved: $OUT"
