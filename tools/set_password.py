#!/usr/bin/env python3
"""Set the web UI (and optionally the Wi-Fi AP) password of a board over USB serial.

Usage:
  set_password.py <port> [--ap] [--generate] [--no-reboot]

  <port>       serial port, preferably /dev/serial/by-id/usb-...
  --ap         also set the Wi-Fi AP password (applied after reboot)
  --generate   generate a random password and print it once instead of asking
  --no-reboot  do not reboot after setting the AP password

The password is read interactively (not visible, not stored in shell history).
USB access is physical access to the board: the same trust level as the display.
"""
import argparse
import getpass
import secrets
import string
import sys
import time

import serial  # pyserial (installed together with esptool)

ALPHABET = "abcdefghjkmnpqrstuvwxyzABCDEFGHJKLMNPQRSTUVWXYZ23456789"


def send(port: serial.Serial, command: str, timeout: float = 5.0) -> str:
    """Send one console command, return the first reply line starting with OK/ERROR."""
    port.reset_input_buffer()
    port.write((command + "\r\n").encode("ascii"))
    end = time.time() + timeout
    while time.time() < end:
        raw = port.readline()
        if not raw:
            continue
        line = raw.decode("utf-8", errors="replace").strip()
        if line.startswith("OK ") or line.startswith("ERROR "):
            return line
    return "ERROR no reply from the board (wrong port, or old firmware without the serial console?)"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("port")
    ap.add_argument("--ap", action="store_true", help="also set the Wi-Fi AP password")
    ap.add_argument("--generate", action="store_true", help="generate a random password")
    ap.add_argument("--no-reboot", action="store_true", help="do not reboot after changing the AP password")
    ap.add_argument("--stdin", action="store_true",
                    help="read the password from stdin (non-interactive; keeps it out of argv)")
    args = ap.parse_args()

    if args.generate:
        password = "".join(secrets.choice(ALPHABET) for _ in range(14))
    elif args.stdin:
        password = sys.stdin.readline().rstrip("\r\n")
    else:
        password = getpass.getpass("New password (8..63 chars): ")
        if password != getpass.getpass("Repeat: "):
            print("passwords do not match", file=sys.stderr)
            return 1
    if not (8 <= len(password) <= 63) or not password.isascii() or not password.isprintable():
        print("password must be 8..63 printable ASCII characters", file=sys.stderr)
        return 1

    # Opening the port does not reset the board: keep DTR/RTS released.
    with serial.Serial() as port:
        port.port = args.port
        port.baudrate = 115200
        port.timeout = 0.2
        port.dtr = False
        port.rts = False
        port.open()
        time.sleep(0.3)

        reply = send(port, "id")
        print(reply)
        if not reply.startswith("OK "):
            return 1

        reply = send(port, f"pass set {password}")
        print(reply)
        ok = reply.startswith("OK ")

        if ok and args.ap:
            reply = send(port, f"appass set {password}")
            print(reply)
            ok = reply.startswith("OK ")
            if ok and not args.no_reboot:
                print(send(port, "reboot"))

    if ok and args.generate:
        print(f"\nNew password: {password}\n(store it in your password manager; it is not saved anywhere else)")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
