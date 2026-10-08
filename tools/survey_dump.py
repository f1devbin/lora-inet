#!/usr/bin/env python3
"""Decode the coverage-survey flash ring from a raw flash dump into CSV.

The board exports its journal over the web UI; this tool is for raw images:
a full 4 MB dump (`esptool read-flash 0 ALL`) or the `survey` partition alone.

    tools/survey_dump.py dump.bin --layout a  > survey.csv   # partition table A (<= 0.4.0)
    tools/survey_dump.py dump.bin --layout b  > survey.csv   # partition table B
    tools/survey_dump.py survey_part.bin      > survey.csv   # partition image

Record format: src/app/survey_log.c (32-byte records, little endian, CRC16 over 0..29).
"""
import argparse
import datetime
import struct
import sys

REC = 32
LAYOUTS = {
    "a": (0x3E0000, 0x20000),   # partition table A: survey at the end of the flash, 128 KB
    "b": (0x16000, 0xA000),     # partition table B: survey before the app slots, 40 KB
}
KINDS = {1: "ping", 2: "lost", 3: "skip", 4: "mark", 5: "time", 6: "rx", 7: "note", 8: "start"}
PROFILES = ["FAST", "BALANCED", "RANGE", "CUSTOM"]
NOTE = 7
FREC = struct.Struct("<IHBBIIhbhbHbBB2sBH")   # matches frec_t
FNOTE = struct.Struct("<IHBB22sH")             # matches fnote_t
assert FREC.size == REC and FNOTE.size == REC


def crc16_le(data: bytes) -> int:
    """esp_rom_crc16_le(0, ...): CRC-16/CCITT reflected (poly 0x8408), inverted in and out."""
    crc = 0xFFFF
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ 0x8408 if crc & 1 else crc >> 1
    return crc ^ 0xFFFF


def records(part: bytes):
    for off in range(0, len(part) - REC + 1, REC):
        raw = part[off:off + REC]
        if raw == b"\xff" * REC:
            continue
        if crc16_le(raw[:30]) != struct.unpack_from("<H", raw, 30)[0]:
            continue
        yield raw


def clean(text: str) -> str:
    return "".join(" " if (ord(c) < 0x20 or c in ',";\\\x7f') else c for c in text)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("image")
    ap.add_argument("--layout", choices=sorted(LAYOUTS), help="image is a full flash dump with this partition table")
    ap.add_argument("--offset", type=lambda s: int(s, 0), help="partition offset in a full dump")
    ap.add_argument("--size", type=lambda s: int(s, 0), help="partition size")
    a = ap.parse_args()

    data = open(a.image, "rb").read()
    off, size = 0, len(data)
    if a.layout:
        off, size = LAYOUTS[a.layout]
    if a.offset is not None:
        off = a.offset
    if a.size is not None:
        size = a.size
    part = data[off:off + size]
    if len(part) < size:
        print(f"image too small for offset 0x{off:X} size 0x{size:X}", file=sys.stderr)
        return 1

    recs, notes = [], {}
    for raw in records(part):
        if raw[6] == NOTE:
            seq, _sess, _kind, ln, text, _crc = FNOTE.unpack(raw)
            notes.setdefault(seq, []).append(text[:min(ln, 22)])
            continue
        recs.append(FREC.unpack(raw))
    recs.sort(key=lambda r: r[0])

    # clock offset per session from "time" records (unix_s <-> uptime_ms)
    offsets = {}
    for r in recs:
        if r[2] == 5 and r[5]:
            offsets.setdefault(r[1], r[5] - r[4] // 1000)

    out = sys.stdout
    out.write("time_utc,unix_s,session,uptime_s,kind,peer,rssi_down,snr_down,rssi_up,snr_up,"
              "rtt_ms,level,profile,power_dbm,battery_pct,note\n")
    for (seq, sess, kind, prof, up_ms, unix_s, rd, sd, ru, su, rtt, pw, bat, lvl, peer, _res, _crc) in recs:
        if not unix_s and sess in offsets:
            unix_s = offsets[sess] + up_ms // 1000
        t = datetime.datetime.fromtimestamp(unix_s, datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ") if unix_s else ""
        measured = kind in (1, 6)
        down = f"{rd},{sd / 4:.2f}" if measured else ","
        upv = f"{ru},{su / 4:.2f}" if measured and ru != 0x7FFF else ","
        rtt_s = str(rtt) if kind == 1 else ""
        bat_s = str(bat) if bat != 0xFF else ""
        note = clean(b"".join(notes.get(seq, [])).decode("utf-8", "replace")) if kind == 4 else ""
        out.write(f"{t},{unix_s or ''},{sess},{up_ms / 1000:.3f},{KINDS.get(kind, '?')},{peer.hex().upper()},"
                  f"{down},{upv},{rtt_s},{lvl},{PROFILES[prof] if prof < 4 else '?'},{pw},{bat_s},{note}\n")
    print(f"{len(recs)} records, {sum(len(v) for v in notes.values())} note chunks", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
