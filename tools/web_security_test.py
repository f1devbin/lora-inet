#!/usr/bin/env python3
"""Checks of the web server's access rules against a running board (TESTPLAN W1-W8).

    LORA_WEB_PASS=... tools/web_security_test.py <host> [--other-ip <local-ip>] [--long]

The web password is read from LORA_WEB_PASS and never printed. --other-ip is a second local
address of this computer (to show that a lockout of one client does not lock out another).
--long also checks that the second lockout of the same client lasts longer (about 1.5 min).
Locks this computer's address out of the board for ~30 s (or ~90 s with --long) on purpose.
"""
import argparse
import base64
import http.client
import json
import os
import socket
import struct
import sys
import time

OK, FAIL = 0, 0


def check(name, cond, detail=""):
    global OK, FAIL
    if cond:
        OK += 1
        print(f"  ok   {name}")
    else:
        FAIL += 1
        print(f"  FAIL {name} {detail}")


class Api:
    def __init__(self, host, source_ip=None):
        self.host, self.source_ip, self.cookie = host, source_ip, None

    def req(self, method, path, body=None):
        c = http.client.HTTPConnection(self.host, 80, timeout=20,
                                       source_address=(self.source_ip, 0) if self.source_ip else None)
        h = {"Content-Type": "application/json"}
        if self.cookie:
            h["Cookie"] = self.cookie
        c.request(method, path, body=json.dumps(body) if body is not None else None, headers=h)
        r = c.getresponse()
        data = r.read()
        sc = r.getheader("Set-Cookie")
        if sc and sc.startswith("sid=") and "Max-Age=0" not in sc:
            self.cookie = sc.split(";")[0]
        try:
            j = json.loads(data)
        except ValueError:
            j = {}
        return r.status, j, r

    def login(self, pw):
        return self.req("POST", "/api/login", {"password": pw})


def ws_open(host, cookie):
    s = socket.create_connection((host, 80), timeout=10)
    key = base64.b64encode(os.urandom(16)).decode()
    s.sendall((f"GET /ws HTTP/1.1\r\nHost: {host}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
               f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\nCookie: {cookie}\r\n\r\n").encode())
    resp = b""
    while b"\r\n\r\n" not in resp:
        chunk = s.recv(1024)
        if not chunk:
            break
        resp += chunk
    head, _, rest = resp.partition(b"\r\n\r\n")
    return Ws(s, rest), head.split(b"\r\n", 1)[0]


class Ws:
    """Socket with the bytes that arrived together with the handshake answer."""
    def __init__(self, sock, buf):
        self.sock, self.buf = sock, buf

    def recv(self, n):
        out, self.buf = self.buf[:n], self.buf[n:]
        while len(out) < n:
            part = self.sock.recv(n - len(out))
            if not part:
                break
            out += part
        return out

    def settimeout(self, t):
        self.sock.settimeout(t)

    def close(self):
        self.sock.close()


def ws_read_frame(s, timeout):
    """Returns ('text', payload), ('close', b''), or (None, b'') on timeout."""
    s.settimeout(timeout)
    try:
        hdr = s.recv(2)
        if len(hdr) < 2:
            return "close", b""
        op, ln = hdr[0] & 0x0F, hdr[1] & 0x7F
        if ln == 126:
            ln = struct.unpack(">H", s.recv(2))[0]
        elif ln == 127:
            ln = struct.unpack(">Q", s.recv(8))[0]
        data = b""
        while len(data) < ln:
            part = s.recv(ln - len(data))
            if not part:
                break
            data += part
        return ("close" if op == 8 else "text"), data
    except socket.timeout:
        return None, b""
    except OSError:
        return "close", b""


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("host")
    ap.add_argument("--other-ip")
    ap.add_argument("--long", action="store_true")
    a = ap.parse_args()
    pw = os.environ.get("LORA_WEB_PASS")
    if not pw:
        print("set LORA_WEB_PASS", file=sys.stderr)
        return 2

    print("W1 API version and auth")
    anon = Api(a.host)
    st, j, r = anon.req("GET", "/api/status")
    check("status without login -> 401", st == 401)
    check("JSON carries api=1", j.get("api") == 1, str(j))
    check("header X-API-Version: 1", r.getheader("X-API-Version") == "1")

    me = Api(a.host)
    st, j, _ = me.login(pw)
    check("login", st == 200, str(st))

    print("W2 setup only on a fresh device")
    st, j, _ = me.req("POST", "/api/setup", {"skip": True})
    check("/api/setup on a configured device -> 403", st == 403, f"{st} {j}")
    st, j, _ = anon.req("POST", "/api/setup", {"skip": True})
    check("/api/setup without login -> 401", st == 401, str(st))

    print("W3 numbers validated before use")
    cases = [
        ({"lora": {"profile": "CUSTOM", "sf": 263}}, "sf"),
        ({"lora": {"profile": "CUSTOM", "sf": 7.5}}, "sf"),
        ({"lora": {"power_dbm": 20}}, "power_dbm"),
        ({"lora": {"power_dbm": 1}}, "power_dbm"),
        ({"lora": {"profile": "FAST", "sf": 9}}, "CUSTOM"),
        ({"lora": {"freq_hz": 1e12}}, "freq_hz"),
        ({"lora": {"duty_limit": 3}}, "duty_limit"),
        ({"ap_channel": 14}, "ap_channel"),
        ({"ap_channel": "6"}, "ap_channel"),
        ({"ap_max_conn": -1}, "ap_max_conn"),
        ({"name": "x", "timeout_s": 5}, "timeout_s"),
    ]
    for body, word in cases:
        st, j, _ = me.req("POST", "/api/apply/preview", body)
        check(f"preview {json.dumps(body)} -> 400 mentioning {word}", st == 400 and word in j.get("error", ""), f"{st} {j}")
    st, j, _ = me.req("POST", "/api/link/test", {"count": 1, "size": 32})
    check("link test size 32 -> 400", st == 400, f"{st} {j}")
    st, j, _ = me.req("POST", "/api/survey", {"interval_s": 0})
    check("survey interval 0 -> 400", st == 400, f"{st} {j}")
    st, j, _ = me.req("POST", "/api/apply/preview", {"lora": {"profile": "FAST", "sf": 7, "bw_hz": 500000, "cr": 5, "preamble": 8}})
    check("preset values equal to the profile are accepted", st in (200, 400) and "CUSTOM" not in j.get("error", ""), f"{st} {j}")

    print("W4 WebSocket ends with the session")
    ws_api = Api(a.host)
    ws_api.login(pw)
    s, line = ws_open(a.host, ws_api.cookie)
    check("WebSocket upgrade with a session", b"101" in line, line.decode(errors="replace"))
    kind, data = ws_read_frame(s, 5)
    check("status pushed over the WebSocket", kind == "text" and b'"api"' in data, kind or "timeout")
    st, _, _ = ws_api.req("POST", "/api/logout", {})
    got_text_after = False
    closed = False
    t_end = time.time() + 6
    while time.time() < t_end:
        kind, data = ws_read_frame(s, 1)
        if kind == "close":
            closed = True
            break
        if kind == "text":
            got_text_after = True
    check("logout closes the WebSocket", closed)
    check("no status after logout", not got_text_after)
    s.close()
    s2, line2 = ws_open(a.host, "sid=" + "0" * 32)
    check("WebSocket without a session is refused", b"101" not in line2, line2.decode(errors="replace"))
    s2.close()

    print("W5 lockout per client")
    bad = Api(a.host)
    codes = [bad.login("wrong-password-xyz")[0] for _ in range(5)]
    check("5 wrong passwords -> 403 each", codes == [403] * 5, str(codes))
    st, j, r = bad.login(pw)
    ra = int(r.getheader("Retry-After") or 0)
    check("6th attempt (even with the right password) -> 429", st == 429, str(st))
    check("Retry-After about 30 s", 25 <= ra <= 31, str(ra))
    if a.other_ip:
        other = Api(a.host, source_ip=a.other_ip)
        st, _, _ = other.login(pw)
        check("another device logs in during the lockout", st == 200, str(st))
    else:
        print("  skip another device (no --other-ip)")
    if a.long:
        time.sleep(ra + 1)
        codes = [bad.login("wrong-password-xyz")[0] for _ in range(5)]
        st, _, r = bad.login(pw)
        ra2 = int(r.getheader("Retry-After") or 0)
        check("second lockout of the same client is longer (about 60 s)", st == 429 and 55 <= ra2 <= 61, f"{st} {ra2}")
        time.sleep(ra2 + 1)
    else:
        time.sleep(ra + 1)
    st, _, _ = bad.login(pw)
    check("after the pause the right password works and clears the counter", st == 200, str(st))

    print(f"\n{OK} ok, {FAIL} failed")
    return 1 if FAIL else 0


if __name__ == "__main__":
    sys.exit(main())
