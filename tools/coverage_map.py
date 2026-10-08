#!/usr/bin/env python3
"""Coverage map from a lora-inet survey journal and a GPS track.

Usage:
  tools/coverage_map.py survey.csv track.gpx [more.csv ...] [more.gpx ...] -o map.html
                        [--geojson map.geojson] [--color level|rssi|snr] [--tolerance 30]
                        [--tz-offset 0]

Inputs:
  *.csv  journal from the board: SD card file (survey/survey_*.csv) or the web export of the
         internal buffer (survey_flash.csv). Rows without absolute time are fixed from the
         "time" rows of the same session (clock set from the browser later in that session).
  *.gpx  track from any phone logger (OsmAnd, GPSLogger, ...). Times in GPX are UTC.

Matching: each measurement gets the position interpolated between the two nearest track points;
measurements farther than --tolerance seconds from any track point are skipped and counted.
If the phone and the board clocks differ (journal clock never synced, wrong phone time zone in a
non-UTC export), --tz-offset SECONDS is added to the journal times.

Output: one HTML file with a Leaflet/OpenStreetMap map (needs Internet to load tiles), points
coloured by signal level (or RSSI/SNR), "no link" points in purple, marked points with their
notes, popups with all values. Optional GeoJSON for other map tools.
Only the Python standard library is used.
"""
import argparse
import bisect
import csv
import datetime as dt
import html
import json
import math
import sys
import xml.etree.ElementTree as ET

LEVEL_COLORS = {5: "#1a9850", 4: "#66bd63", 3: "#d9ef8b", 2: "#fdae61", 1: "#f46d43", 0: "#a50026"}
NO_LINK_COLOR = "#7b00ff"
SKIP_COLOR = "#000000"


def parse_iso(s):
    s = s.strip()
    if not s:
        return None
    if s.endswith("Z"):
        s = s[:-1] + "+00:00"
    try:
        return dt.datetime.fromisoformat(s).timestamp()
    except ValueError:
        return None


def read_journal(path):
    """Returns measurement dicts with an absolute 't' where it can be determined."""
    rows = []
    with open(path, newline="", encoding="utf-8", errors="replace") as f:
        for r in csv.DictReader(f):
            if not r.get("kind"):
                continue
            rows.append(r)
    # clock offset per session from rows that have both unix time and uptime
    offsets = {}
    for r in rows:
        if r["kind"] == "time" and r.get("unix_s"):
            try:
                offsets[r["session"]] = float(r["unix_s"]) - float(r["uptime_s"])
            except ValueError:
                pass
    out = []
    for r in rows:
        t = None
        if r.get("unix_s"):
            try:
                t = float(r["unix_s"])
            except ValueError:
                t = None
        if t is None and r["session"] in offsets:
            try:
                t = offsets[r["session"]] + float(r["uptime_s"])
            except ValueError:
                t = None
        r["t"] = t
        r["source"] = path
        out.append(r)
    return out


def read_gpx(path):
    tree = ET.parse(path)
    pts = []
    for el in tree.iter():
        tag = el.tag.split("}")[-1]
        if tag not in ("trkpt", "rtept", "wpt"):
            continue
        t = None
        for ch in el:
            if ch.tag.split("}")[-1] == "time" and ch.text:
                t = parse_iso(ch.text)
        if t is None:
            continue
        pts.append((t, float(el.get("lat")), float(el.get("lon"))))
    pts.sort()
    return pts


def locate(track, times, t, tol):
    """Linear interpolation between track points around t; None if too far from the track."""
    if not track:
        return None
    i = bisect.bisect_left(times, t)
    if i < len(track) and abs(track[i][0] - t) < 1e-6:
        return track[i][1], track[i][2]
    if i == 0:
        return (track[0][1], track[0][2]) if track[0][0] - t <= tol else None
    if i == len(track):
        return (track[-1][1], track[-1][2]) if t - track[-1][0] <= tol else None
    a, b = track[i - 1], track[i]
    if t - a[0] > tol and b[0] - t > tol:
        return None   # gap in the track
    k = (t - a[0]) / (b[0] - a[0]) if b[0] > a[0] else 0.0
    return a[1] + (b[1] - a[1]) * k, a[2] + (b[2] - a[2]) * k


def num(r, key):
    v = r.get(key, "")
    try:
        return float(v) if v != "" else None
    except ValueError:
        return None


def point_style(r, mode):
    kind = r["kind"]
    if kind == "lost":
        return NO_LINK_COLOR, "no link"
    if kind == "skip":
        return SKIP_COLOR, "skipped (duty limit)"
    if mode == "rssi":
        v = num(r, "rssi_down")
        lvl = 5 if v >= -90 else 4 if v >= -100 else 3 if v >= -110 else 2 if v >= -115 else 1 if v >= -120 else 0
    elif mode == "snr":
        v = num(r, "snr_down")
        lvl = 5 if v >= 5 else 4 if v >= 0 else 3 if v >= -5 else 2 if v >= -10 else 1 if v >= -15 else 0
    else:
        lvl = int(num(r, "level") or 0)
    return LEVEL_COLORS.get(lvl, LEVEL_COLORS[0]), "level %d" % lvl


def popup(r):
    def f(key, unit=""):
        v = r.get(key, "")
        return (v + unit) if v != "" else "—"
    t = dt.datetime.fromtimestamp(r["t"], dt.timezone.utc).strftime("%Y-%m-%d %H:%M:%S UTC")
    lines = ["<b>%s</b> %s" % (html.escape(r["kind"]), t)]
    if r["kind"] in ("ping", "rx"):
        lines.append("server &rarr; me: %s dBm, SNR %s dB" % (f("rssi_down"), f("snr_down")))
        lines.append("me &rarr; server: %s dBm, SNR %s dB" % (f("rssi_up"), f("snr_up")))
        if r.get("rtt_ms"):
            lines.append("RTT %s ms, level %s" % (f("rtt_ms"), f("level")))
    lines.append("%s, %s dBm, battery %s" % (html.escape(r.get("profile", "")), f("power_dbm"), f("battery_pct", " %")))
    if r.get("note"):
        lines.append("<i>%s</i>" % html.escape(r["note"]))
    return "<br>".join(lines)


HTML = """<!doctype html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>LoRa coverage map</title>
<link rel="stylesheet" href="https://unpkg.com/leaflet@1.9.4/dist/leaflet.css">
<script src="https://unpkg.com/leaflet@1.9.4/dist/leaflet.js"></script>
<style>
html,body,#map{height:100%%;margin:0}
body{font:18px/1.4 system-ui,sans-serif}
.legend{background:#000;color:#fff;padding:10px 12px;border:2px solid #fff;border-radius:8px;font-weight:700}
.legend i{display:inline-block;width:16px;height:16px;border-radius:50%%;margin-right:8px;vertical-align:middle;border:2px solid #fff}
.leaflet-popup-content{font-size:16px}
</style></head><body><div id="map"></div>
<script>
const data = %(data)s;
const track = %(track)s;
const map = L.map("map");
L.tileLayer("https://tile.openstreetmap.org/{z}/{x}/{y}.png",
  {maxZoom: 19, attribution: "&copy; OpenStreetMap contributors"}).addTo(map);
const all = [];
track.forEach(seg => { if (seg.length > 1) L.polyline(seg, {color: "#2b6cff", weight: 3, opacity: 0.6}).addTo(map); });
data.forEach(p => {
  all.push([p.lat, p.lon]);
  if (p.kind === "mark") {
    L.marker([p.lat, p.lon]).bindPopup(p.popup).addTo(map);
  } else {
    L.circleMarker([p.lat, p.lon], {radius: p.kind === "lost" ? 9 : 7, color: "#fff", weight: 2,
      fillColor: p.color, fillOpacity: p.kind === "skip" ? 0.2 : 0.95}).bindPopup(p.popup).addTo(map);
  }
});
if (all.length) map.fitBounds(all, {padding: [30, 30]}); else map.setView([53.9, 27.56], 12);
const legend = L.control({position: "bottomright"});
legend.onAdd = () => { const d = L.DomUtil.create("div", "legend"); d.innerHTML = %(legend)s; return d; };
legend.addTo(map);
</script></body></html>
"""


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("inputs", nargs="+", help="survey CSV file(s) and GPX track(s)")
    ap.add_argument("-o", "--output", default="coverage_map.html")
    ap.add_argument("--geojson", help="also write GeoJSON")
    ap.add_argument("--color", choices=["level", "rssi", "snr"], default="level")
    ap.add_argument("--tolerance", type=float, default=30.0, help="max seconds to the nearest track point")
    ap.add_argument("--tz-offset", type=float, default=0.0, help="seconds added to journal times")
    ap.add_argument("--include-rx", action="store_true", help="also plot SERVER 'rx' rows (fixed position!)")
    args = ap.parse_args()

    journal, track = [], []
    segments = []
    for p in args.inputs:
        if p.lower().endswith(".gpx"):
            pts = read_gpx(p)
            track.extend(pts)
            segments.append([[la, lo] for _, la, lo in pts])
        else:
            journal.extend(read_journal(p))
    track.sort()
    times = [t for t, _, _ in track]
    if not track:
        sys.exit("no GPX track points with time found")

    kinds = {"ping", "lost", "skip", "mark"} | ({"rx"} if args.include_rx else set())
    placed, no_time, off_track = [], 0, 0
    for r in journal:
        if r["kind"] not in kinds:
            continue
        if r["t"] is None:
            no_time += 1
            continue
        r["t"] += args.tz_offset
        pos = locate(track, times, r["t"], args.tolerance)
        if pos is None:
            off_track += 1
            continue
        color, label = point_style(r, args.color)
        placed.append({"lat": round(pos[0], 7), "lon": round(pos[1], 7), "kind": r["kind"], "color": color,
                       "label": label, "popup": popup(r), "row": r})

    legend = "".join('<div><i style="background:%s"></i>%s</div>' % (LEVEL_COLORS[l], "level %d" % l)
                     for l in range(5, -1, -1))
    legend += '<div><i style="background:%s"></i>no link</div>' % NO_LINK_COLOR
    legend += '<div><i style="background:#fff"></i>skipped (duty)</div>'
    with open(args.output, "w", encoding="utf-8") as f:
        f.write(HTML % {
            "data": json.dumps([{k: v for k, v in p.items() if k != "row"} for p in placed], ensure_ascii=False),
            "track": json.dumps(segments),
            "legend": json.dumps(legend),
        })

    if args.geojson:
        feats = []
        for p in placed:
            r = p["row"]
            props = {k: r.get(k, "") for k in ("time_utc", "kind", "peer", "rssi_down", "snr_down", "rssi_up",
                                                "snr_up", "rtt_ms", "level", "profile", "power_dbm",
                                                "battery_pct", "note")}
            props["time_utc"] = dt.datetime.fromtimestamp(r["t"], dt.timezone.utc).isoformat()
            props["color"] = p["color"]
            feats.append({"type": "Feature", "geometry": {"type": "Point", "coordinates": [p["lon"], p["lat"]]},
                          "properties": props})
        with open(args.geojson, "w", encoding="utf-8") as f:
            json.dump({"type": "FeatureCollection", "features": feats}, f, ensure_ascii=False)

    counts = {}
    for p in placed:
        counts[p["kind"]] = counts.get(p["kind"], 0) + 1
    print("placed %d point(s) %s; without absolute time: %d; outside the track (> %g s): %d"
          % (len(placed), counts, no_time, args.tolerance, off_track))
    print("wrote %s%s" % (args.output, (" and " + args.geojson) if args.geojson else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
