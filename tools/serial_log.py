#!/usr/bin/env python3
"""Capture the serial log of a board for a fixed time, optionally resetting it first (via RTS).

Usage: serial_log.py <port> [seconds] [--reset] [--send CMD] [--out FILE]
  --send CMD  type a console command (e.g. "pass") after 2 s
"""
import argparse
import sys
import time

import serial  # pyserial (installed together with esptool)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("port")
    ap.add_argument("seconds", nargs="?", type=float, default=15.0)
    ap.add_argument("--reset", action="store_true", help="pulse EN via RTS before reading")
    ap.add_argument("--send", help="console command to send after 2 s, e.g. pass")
    ap.add_argument("--out", help="also write the log to this file")
    args = ap.parse_args()

    out = open(args.out, "w", encoding="utf-8") if args.out else None
    with serial.Serial(args.port, 115200, timeout=0.2) as s:
        if args.reset:
            s.dtr = False          # keep GPIO0 high: normal boot
            s.rts = True           # EN low
            time.sleep(0.1)
            s.rts = False          # EN high
        start = time.time()
        end = start + args.seconds
        sent = args.send is None
        while time.time() < end:
            if not sent and time.time() - start >= 2.0:
                s.write((args.send + "\r\n").encode("ascii"))
                sent = True
            line = s.readline()
            if not line:
                continue
            text = line.decode("utf-8", errors="replace").rstrip()
            print(text, flush=True)
            if out:
                out.write(text + "\n")
    if out:
        out.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
