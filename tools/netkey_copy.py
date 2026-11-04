#!/usr/bin/env python3
"""Copy the LoRa network key from one board to another over USB without showing it.

    tools/netkey_copy.py <from-port> <to-port>

Only the key fingerprints are printed. USB access to a board means physical access, which
already allows reading its settings; the key never appears on screen or in a file.
"""
import re
import subprocess
import sys

HERE = sys.path[0]


def console(port, cmd, secs=4):
    r = subprocess.run([sys.executable, f"{HERE}/serial_log.py", port, str(secs), "--send", cmd],
                       capture_output=True, text=True, errors="replace")
    return [l for l in r.stdout.splitlines() if l.startswith(("OK", "ERROR"))]


def main():
    if len(sys.argv) != 3:
        print(__doc__, file=sys.stderr)
        return 2
    src, dst = sys.argv[1], sys.argv[2]
    lines = console(src, "netkey export confirm")
    key = None
    for l in lines:
        m = re.match(r"OK netkey ([0-9A-F]{64})$", l.strip())
        if m:
            key = m.group(1)
    if not key:
        print("source: " + ("; ".join(lines) or "no answer"))
        return 1
    print("source: " + "; ".join(console(src, "netkey show")))
    res = console(dst, "netkey set " + key)
    key = None
    print("target: " + ("; ".join(res) or "no answer"))
    return 0 if any(l.startswith("OK network key set") for l in res) else 1


if __name__ == "__main__":
    sys.exit(main())
