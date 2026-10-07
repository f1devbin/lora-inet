#!/usr/bin/env python3
"""Emulate N quick RESET presses over USB (EN pulsed via RTS) and print the boot log.

  tools/quick_reset.py PORT 3      # recovery mode
  tools/quick_reset.py PORT 5      # factory reset (erases the configuration!)

Each press happens ~2 s after the previous boot, inside the 10 s quick-reset window.
"""
import argparse
import sys
import time

import serial


def pulse(port: serial.Serial) -> None:
    port.dtr = False
    port.rts = True     # EN low
    time.sleep(0.15)
    port.rts = False    # EN high -> boot


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("port")
    ap.add_argument("count", type=int, choices=range(1, 8), metavar="count")
    ap.add_argument("--read", type=float, default=8.0, help="seconds to read after the last press")
    ap.add_argument("--send", help="console command to send after the last boot")
    args = ap.parse_args()

    with serial.Serial() as port:
        port.port = args.port
        port.baudrate = 115200
        port.timeout = 0.2
        port.dtr = False
        port.rts = False
        port.open()
        for i in range(args.count):
            pulse(port)
            if i < args.count - 1:
                time.sleep(2.0)
        end = time.time() + args.read
        sent = False
        while time.time() < end:
            line = port.readline()
            if line:
                sys.stdout.write(line.decode("utf-8", "replace"))
            if args.send and not sent and time.time() > end - args.read + 3:
                port.write((args.send + "\n").encode())
                sent = True
    return 0


if __name__ == "__main__":
    sys.exit(main())
