#!/usr/bin/env bash
# Change a board from partition table A (<= 0.4.0) to table B without losing its settings.
#
# Usage: tools/migrate_partitions.sh <serial-port> <full-flash-backup.bin>
#
# Before: make a full backup (esptool read-flash 0 ALL <file>, keep it private: NVS holds
# Wi-Fi passwords and keys) and export the survey journal (tools/survey_dump.py <file> --layout a).
# The backup file is required as a reminder and is checked for size only.
#
# What it does:
#   - NVS stays at 0x9000; its old 24 KB (0x9000-0xEFFF) are not touched.
#   - 0xF000-0x12FFF (old otadata + phy_init) becomes the tail of the 40 KB NVS: erased, because
#     an NVS page with foreign data makes nvs_flash_init() fail and the firmware would then
#     erase the whole NVS.
#   - 0x13000-0x1FFFF (new otadata, phy_init, survey ring) and 0x3C0000-0x3FFFFF (coredump,
#     stats) are erased.
#   - bootloader, table B, otadata and the app are written by tools/flash.sh.
set -euo pipefail

if [[ $# -ne 2 ]]; then
    echo "usage: $0 <serial-port> <full-flash-backup.bin>" >&2
    exit 2
fi
PORT=$1
BACKUP=$2
ESPTOOL=${ESPTOOL:-esptool}
PY=${PY:-python3}

[[ -f "$BACKUP" && $(stat -c %s "$BACKUP") -eq 4194304 ]] || { echo "no 4 MB backup at $BACKUP" >&2; exit 1; }
grep -q "^otadata, *data, *ota, *0x13000" partitions.csv || { echo "partitions.csv is not table B" >&2; exit 1; }

# Current table on the board must be A (otadata at 0xF000, NVS 0x9000 / 0x6000).
TMP=$(mktemp)
trap 'rm -f "$TMP"' EXIT
"$ESPTOOL" --chip esp32 --port "$PORT" --baud 921600 read-flash 0x8000 0xC00 "$TMP" >/dev/null
"$PY" - "$TMP" <<'EOF'
import struct, sys
t = open(sys.argv[1], "rb").read()
parts = {}
for i in range(0, len(t), 32):
    e = t[i:i + 32]
    if e[:2] != b"\xaa\x50":
        break
    _m, _ty, _st, off, size, label, _fl = struct.unpack("<HBBII16sI", e)
    parts[label.rstrip(b"\0").decode()] = (off, size)
if parts.get("nvs") != (0x9000, 0x6000) or parts.get("otadata", (0,))[0] != 0xF000:
    print(f"board does not have table A: {parts}", file=sys.stderr)
    sys.exit(1)
print("board has table A")
EOF

"$ESPTOOL" --chip esp32 --port "$PORT" --baud 921600 erase-region 0xF000 0x4000
"$ESPTOOL" --chip esp32 --port "$PORT" --baud 921600 erase-region 0x13000 0xD000
"$ESPTOOL" --chip esp32 --port "$PORT" --baud 921600 erase-region 0x3C0000 0x40000
"$(dirname "$0")/flash.sh" "$PORT"
echo "done: check 'config show' against the state before the migration"
