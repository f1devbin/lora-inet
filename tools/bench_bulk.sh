#!/bin/sh
# Bench helper: bulk transfer from one board, then link counters on both.
# usage: tools/bench_bulk.sh <sender-serial-port> <receiver-serial-port> [bytes] [packet] [secs]
set -u
cd "$(dirname "$0")/.."
PY=./venv/bin/python
TX=$1; RX=$2; BYTES=${3:-20000}; PKT=${4:-1000}; SECS=${5:-45}
$PY tools/serial_log.py "$TX" "$SECS" --send "lora bulk $BYTES $PKT" 2>/dev/null | grep -a -E "^(OK|ERROR) bulk" | tail -1
for p in "$TX" "$RX"; do
    $PY tools/serial_log.py "$p" 4 --send "link show" 2>/dev/null | grep -a -E "^ +slot|duty waits" | sed 's/^ *//'
done
