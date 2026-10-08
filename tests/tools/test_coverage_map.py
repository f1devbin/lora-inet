#!/usr/bin/env python3
"""Test for tools/coverage_map.py on a synthetic walk. Run: python3 tests/tools/test_coverage_map.py"""
import datetime as dt
import json
import os
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TOOL = os.path.join(ROOT, "tools", "coverage_map.py")

HDR = ("time_utc,unix_s,session,uptime_s,kind,peer,rssi_down,snr_down,rssi_up,snr_up,"
       "rtt_ms,level,profile,power_dbm,battery_pct,note\n")
T0 = 1791434700   # 2026-10-08T04:45:00Z


def iso(t):
    return dt.datetime.fromtimestamp(t, dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def gpx(points):
    body = "".join('<trkpt lat="%.6f" lon="%.6f"><time>%s</time></trkpt>\n' % (la, lo, t) for la, lo, t in points)
    return ('<?xml version="1.0"?><gpx version="1.1" xmlns="http://www.topografix.com/GPX/1/1">'
            "<trk><trkseg>\n%s</trkseg></trk></gpx>" % body)


class CoverageMapTest(unittest.TestCase):
    def test_walk(self):
        with tempfile.TemporaryDirectory() as d:
            # track: 10 points, 10 s apart, walking north
            pts = [(53.680000 + i * 0.0001, 23.830000, iso(T0 + i * 10)) for i in range(10)]
            with open(os.path.join(d, "t.gpx"), "w") as f:
                f.write(gpx(pts))
            rows = [HDR]
            # session 7: clock set at uptime 100 s -> earlier rows get absolute time from it
            rows.append(",,7,95.000,start,0000,,,,,,0,FAST,10,90,\n")
            rows.append("%s,%d,7,100.000,time,0000,,,,,,0,FAST,10,90,\n" % (iso(T0), T0))
            rows.append(",,7,105.000,ping,CE18,-80,7.50,-82,6.25,45,5,FAST,10,90,\n")   # T0+5, no unix
            rows.append("%s,%d,7,115.000,ping,CE18,-115,-9.00,-117,-11.00,48,1,FAST,10,89,\n" % (iso(T0 + 15), T0 + 15))
            rows.append("%s,%d,7,125.000,lost,0000,,,,,,0,FAST,10,89,\n" % (iso(T0 + 25), T0 + 25))
            rows.append("%s,%d,7,126.000,mark,0000,,,,,,0,FAST,10,89,gate north\n" % (iso(T0 + 26), T0 + 26))
            rows.append("%s,%d,7,500.000,ping,CE18,-90,1.00,-90,1.00,45,3,FAST,10,80,\n" % (iso(T0 + 400), T0 + 400))
            rows.append(",,9,10.000,ping,CE18,-90,1.00,-90,1.00,45,3,FAST,10,80,\n")   # session never synced
            with open(os.path.join(d, "s.csv"), "w") as f:
                f.write("".join(rows))
            out = os.path.join(d, "m.html")
            gj = os.path.join(d, "m.geojson")
            res = subprocess.run([sys.executable, TOOL, os.path.join(d, "s.csv"), os.path.join(d, "t.gpx"),
                                  "-o", out, "--geojson", gj], capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertIn("placed 4 point(s)", res.stdout)
            self.assertIn("without absolute time: 1", res.stdout)
            self.assertIn("outside the track (> 30 s): 1", res.stdout)
            with open(gj) as f:
                g = json.load(f)
            kinds = sorted(ft["properties"]["kind"] for ft in g["features"])
            self.assertEqual(kinds, ["lost", "mark", "ping", "ping"])
            first = [ft for ft in g["features"] if ft["properties"]["rssi_down"] == "-80"][0]
            lon, lat = first["geometry"]["coordinates"]
            self.assertAlmostEqual(lat, 53.68005, places=6)       # interpolated between points 0 and 1
            self.assertEqual(first["properties"]["color"], "#1a9850")
            with open(out) as f:
                h = f.read()
            self.assertIn("leaflet@1.9.4", h)
            self.assertIn("no link", h)
            self.assertIn("gate north", h)


if __name__ == "__main__":
    unittest.main()
