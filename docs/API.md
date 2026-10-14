# LoRa Internet Gateway — HTTP API reference

API version **1** (firmware 0.4.0). The Android app (stage 13) and other tools build on this document: keep it in sync with the code in every change of the web server.

Source of truth: `src/web/web.c` (routes and handlers), `src/app/status.c` (`status_to_json`), `src/main.c` (WebSocket push).

## 1. General

- **Base URL:** `http://10.10.10.10` (management AP). Plain HTTP, port 80.
- **Format:** JSON request bodies (`Content-Type: application/json`), JSON responses. Request body must be a JSON object, 1..2048 bytes; otherwise `400 {"error":"body missing or too large"}` / `400 {"error":"invalid JSON"}`.
- **Common response headers:** `Cache-Control: no-store`, `X-Content-Type-Options: nosniff`, `X-Frame-Options: DENY`, `X-API-Version: 1`.
- **Unknown `/api/...` path:** `404 {"error":"unknown API endpoint"}`. Any other unknown path (or a request whose `Host` is not `10.10.10.10`) is redirected `302` to `http://10.10.10.10/`.

### 1.1 Authentication

- `POST /api/login` with `{"password":"..."}`. On success the server sets
  `Set-Cookie: sid=<32 hex chars>; Path=/; HttpOnly; SameSite=Strict; Max-Age=43200` and returns the `send_ok` body.
- Session lifetime 12 h (server side and cookie). At most 4 sessions; a new login reuses a free/expired slot, otherwise evicts the oldest session.
- In recovery mode (3 quick RESET presses) the board's own recovery password is accepted in addition to the web password.
- **Lockout per client address:** 5 wrong passwords from one address → that address is locked for 30 s, every further lockout of the same address doubles the pause (up to 16 min); 1 h without failures resets it, a correct password clears it. Answer while locked: `429 {"error":"too many wrong passwords from this device, wait <n> s"}` with header `Retry-After: <n>`. Other addresses are not affected. If more than 30 wrong passwords per minute arrive device-wide, addresses that already failed are slowed to 60 s; addresses without failures never are. The same counter covers `/api/security/password` and `/api/security/netkey/show`.
- Wrong password: `403 {"error":"wrong password"}`.
- All sessions are invalidated by: password change, completed `/api/setup`. Invalidating a session also closes its WebSocket.
- Endpoints that need **no** session: `GET /`, `POST /api/login`, `POST /api/logout`, `GET /captive-portal/api`, the OS probe URLs. All other endpoints return `401 {"error":"login required"}` without a valid `sid` cookie.

### 1.2 Response formats

- **Error:** HTTP status ≠ 2xx and `{"error":"<human-readable message>"}`.
- **Plain success (`send_ok`):** `{"ok":true,"reboot_required":<bool>}`. `reboot_required:true` means the device will reboot / needs a reboot for the change to take effect (where the handler schedules a reboot itself, it happens ~1 s after the response).

### 1.3 Versioning

- Every JSON object response carries `"api": 1`, and every response carries the header `X-API-Version: 1`.
- Within a version fields are only **added**. Removing or renaming a field, or changing its type or meaning, bumps the version.
- Clients must ignore unknown fields.
- Exception: `GET /captive-portal/api` follows RFC 8908 (see §6). The CSV downloads are not JSON.

### 1.4 Notation

`int`, `num` (may be fractional), `bool`, `str`. Ranges are those enforced by the code. Units follow the field suffix: `_ms` milliseconds, `_s` seconds, `_hz` hertz, `_dbm` dBm, `_mv` millivolts, `_mb` MiB, `_bps` bit/s. RSSI values are dBm, SNR values are dB (floating point).

---

## 2. Session

### POST /api/login — no auth
Body: `password` (str). Response: `send_ok` (`reboot_required:false`) + cookie. Errors: 403, 429, 400.

### POST /api/logout — no auth
Removes the session of the `sid` cookie (if any), clears the cookie (`Max-Age=0`). Response: `send_ok`.

---

## 3. Status and configuration

### GET /api/status — auth
Full device status; same object as the WebSocket push. Field tree in §5.

### GET /api/config — auth
Stored configuration. Secrets are never returned.

| Field | Type | Notes |
|---|---|---|
| `role` | str | `SERVER` / `CLIENT` |
| `name` | str | device name, ≤16 chars |
| `setup_done` | bool | first-run wizard completed |
| `mgmt_url` | str | `http://10.10.10.10/` |
| `wifi.sta_ssid` | str | router SSID (SERVER uplink), `""` if none |
| `wifi.sta_pass_set` | bool | router password stored (value never returned) |
| `wifi.ap_ssid` | str | AP SSID |
| `wifi.ap_pass_default` | bool | AP password still equals the first-boot password |
| `wifi.ap_channel` | int | 1..13 |
| `wifi.ap_max_conn` | int | 1..8 |
| `wifi.ap_mgmt_off` | bool | management AP disabled |
| `lora.profile` | str | `FAST` / `BALANCED` / `RANGE` / `CUSTOM` |
| `lora.freq_hz` | int | |
| `lora.sf` | int | 7..12 |
| `lora.bw_hz` | int | 62500 / 125000 / 250000 / 500000 |
| `lora.cr` | int | 5..8 (= 4/5..4/8) |
| `lora.sync_word` | int | 0..255 |
| `lora.preamble` | int | symbols |
| `lora.power_dbm` | int | |
| `lora.high_power` | bool | +20 dBm mode |
| `lora.duty_limit` | int | 0 = off, 1 = 10 %, 2 = 1 % (note: `/api/status` reports it as a string) |
| `lora.antenna_ok` | bool | antenna confirmed, TX allowed |
| `lora.ping_s` | int | keepalive PING interval, 0 = off |
| `lora.beacon_s` | int | BEACON interval, 0 = off |
| `survey.on` | bool | survey mode |
| `survey.interval_s` | int | 1..255 |
| `security.web_pass_default` | bool | web password is still the default |
| `security.net_key_set` | bool | network key configured |
| `security.net_key_fp` | str | 8 hex chars, first 4 bytes of SHA-256(key); present only if `net_key_set` |

---

## 4. Settings changes

### 4.1 Apply-with-rollback (preview / apply / confirm / rollback)

Changes that can cut off access — role, AP SSID/password/channel/max clients, management AP on/off, LoRa radio parameters (profile, frequency, SF, BW, CR, preamble, sync word, power, duty limit) — are "dangerous". They go through apply-with-rollback:

1. `POST /api/apply/preview` — validate and show the diff, nothing saved.
2. `POST /api/apply` — dangerous change: the current config is stored as last-known-good, the new one is saved and marked *pending*. If the change needs a reboot the device reboots ~1 s after the response; radio-only changes are applied live.
3. `POST /api/apply/confirm` within `timeout_s` — the change becomes permanent.
4. If not confirmed in time, the device restores last-known-good and reboots. The pending state survives reboots (timer restarts each boot; too many boots while pending also trigger the rollback). `POST /api/apply/rollback` does it immediately.

Non-dangerous changes (name, antenna confirmation, PING/BEACON intervals) are saved directly by `/api/apply`, with `confirm:false`; antenna confirmation is applied live.

Pending state and remaining time are visible in `/api/status` → `apply`.

### POST /api/apply/preview — auth
### POST /api/apply — auth
Body (all optional; only present keys change; unknown keys ignored):

| Field | Type | Constraint |
|---|---|---|
| `role` | str | `SERVER` or `CLIENT` |
| `name` | str | 1..16 printable ASCII |
| `ap_ssid` | str | 1..32 printable ASCII |
| `ap_pass` | str | 8..63 printable ASCII; empty string = keep |
| `ap_channel` | int | 1..13 |
| `ap_max_conn` | int | 1..8 |
| `ap_mgmt_off` | bool | allowed only if resulting role is SERVER and a router SSID is stored |
| `antenna_ok` | bool | |
| `lora` | object | see below |
| `timeout_s` | int | confirm timeout 60..1800, default 300 when absent; out of range → 400 |

`lora` object:

| Field | Type | Constraint |
|---|---|---|
| `profile` | str | `FAST`, `BALANCED`, `RANGE`, `CUSTOM` (case-insensitive) |
| `freq_hz` | int | 410 000 000..525 000 000 |
| `sf` | int | 7..12 — **CUSTOM only** |
| `bw_hz` | int | 62500, 125000, 250000, 500000 — **CUSTOM only** |
| `cr` | int | 5..8 — **CUSTOM only** |
| `preamble` | int | ≥ 6 — **CUSTOM only** |
| `sync_word` | int | 0..255 |
| `power_dbm` | int | 2..17 (2..20 accepted together with `high_power: true`, which sets 20 anyway); out of range → 400 |
| `high_power` | bool | true forces `power_dbm` = 20 |
| `duty_limit` | int | 0 = off, 1 = 10 %, 2 = 1 % |
| `ping_s` | int | 0 (off) or 2..255 |
| `beacon_s` | int | 0 (off) or 5..255 |

Fixed profiles define SF/BW/CR/preamble: FAST SF7/500 kHz/4-5, BALANCED SF8/250 kHz/4-5, RANGE SF10/125 kHz/4-5, preamble 8. With a fixed profile these keys may be sent only with exactly those values; other values → `400 {"error":"sf, bw_hz, cr and preamble can only be changed with profile CUSTOM"}`.

**Number validation:** every numeric field must be a JSON number with an integer value inside its range; it is checked before any conversion. Otherwise `400 {"error":"<field> must be an integer <min>..<max>"}` (strings, fractions and values like `sf: 263` are rejected, nothing is truncated or clamped).

Response of **preview**:
```
{ "changes":[{"key":str,"from":str,"to":str}, ...],
  "reboot":bool, "confirm":bool, "timeout_s":int,
  "after":{"ssid":str,"url":str,"ap_pass_changed":bool,"ap_on":bool,"role":str} }
```
`changes[].key` ∈ `role, name, ap_ssid, ap_pass, ap_channel, ap_max_conn, ap_mgmt, lora, antenna, ping_interval, beacon_interval`. For `ap_pass` the values are masked (`********`). `lora` is a one-line description (profile, MHz, SF, BW, CR, power, duty). `confirm:true` = the change will go through apply-with-rollback. `after` describes how to reach the device afterwards.

Response of **apply**: same object plus `"ok":true`. For a non-dangerous change `reboot:false, confirm:false` and no `timeout_s`.

Errors: `400` with the validation message; `400 {"error":"nothing to change"}`; `500 {"error":"saving failed"}`.

### POST /api/apply/confirm — auth
No body. `send_ok`. Error: `409 {"error":"nothing to confirm"}`.

### POST /api/apply/rollback — auth
No body. Restores last-known-good and reboots (~0.5 s after the response). Response `send_ok` with `reboot_required:true`. Error: `404 {"error":"no previous settings stored"}`.

### POST /api/setup — auth
First-run wizard; one-shot save of everything. **Only on a device that is not set up yet** (first start or after a factory reset): on a configured device `403 {"error":"device is already set up: use the settings pages, or a factory reset to run the setup again"}`.

- `{"skip":true}` — only marks setup as done. Response `send_ok`.
- Otherwise: every field of `/api/apply` (same validation), plus:

| Field | Type | Constraint |
|---|---|---|
| `web_pass` | str | **required**, 8..64 chars |
| `net_key` | object | `{"generate":true}` or `{"hex":"<64 hex chars>"}` (optional) |
| `uplink` | object | `{"ssid":str,"pass":str}` (optional); the router connection is tested (up to 15 s) **before** anything is saved |
| `timeout_s` | int | as in `/api/apply` |

The resulting AP password must be 8..63 chars (the first-boot one is used if not changed). On success the whole config is saved through apply-with-rollback, **all sessions are logged out**, the device reboots ~1 s later. Response: `{"ok":true,"timeout_s":int,"after":{...}}`. Errors: `400` (validation, wrong key format, router test failed: `"router: <result> (reason <n>) — nothing was saved"`), `500`.

### POST /api/wifi/uplink — auth
Sets or clears the router (STA) credentials. Not part of apply-with-rollback: credentials are **tested first** and saved only if the connection succeeds.

| Field | Type | Constraint |
|---|---|---|
| `clear` | bool | true = delete SSID+password and turn the management AP back on |
| `ssid` | str | 1..32 chars (required unless `clear`) |
| `pass` | str | empty = open network, else 8..64 chars; **absent** = keep the stored password if `ssid` is unchanged |

Response: `send_ok`; `reboot_required:true` and an automatic reboot on a SERVER (on `clear`, `reboot_required:true` but no automatic reboot). Errors: `400` validation; `422 {"error":"not saved: <result> (reason <n>)"}` when the test connection fails (test runs up to 15 s); `500`.

### GET /api/wifi/scan — auth
Response: `{"networks":[{"ssid":str,"rssi":int (dBm),"channel":int,"secure":bool}, ...]}`, at most 20 entries. Error: `500` with the ESP-IDF error name.

---

## 5. GET /api/status (and WebSocket payload)

Objects marked *(cond.)* are present only under the stated condition.

```
api                 int      1
reset_backup        object   settings kept before the last factory reset
  present           bool
  reason            str      why the reset happened (e.g. "5 quick power-on / RESET presses (battery 4.05 V)")
  storage_rescued   bool     the settings storage was unreadable; its raw copy is in the survey partition
coredump            object   crash dump of an earlier crash
  present           bool
  size              int      bytes
  reason            str      panic reason if the dump contains it, else ""
id                  str      device ID (derived from the base MAC)
mac                 str      base MAC, "XX:XX:XX:XX:XX:XX"
role                str      SERVER | CLIENT
fw                  str      firmware version
uptime_s            int
heap_free           int      bytes
heap_min            int      bytes, minimum free heap since boot
heap_largest        int      bytes, largest free 8-bit block
bat_mv              int      battery voltage, mV (refreshed every 10 s)
reset_reason        str      "power-on / EN" | "external" | "software" | "panic" | "interrupt watchdog" |
                             "task watchdog" | "watchdog" | "deep sleep" | "brownout" | "other"
pass_default        bool     web password still default
setup_done          bool
name                str
mgmt_url            str      "http://10.10.10.10/"
health              str      firmware self-check state, free text (e.g. "not checked", "pending verify", "valid", ...)
time_synced         bool     device clock is set (≥ 2023-11-14)
unix_s              int      (cond.: time_synced) current Unix time
apply
  pending           bool     apply-with-rollback awaiting confirmation
  remaining_s       int      seconds left to confirm
  lkg               bool     last-known-good config stored (rollback possible)
recovery
  active            bool     recovery mode
  remaining_s       int
wifi
  ap_on             bool
  uplink_conflict   bool     router LAN overlaps the management subnet
  dns_queries       int      captive DNS queries answered
  ap_ssid           str
  ap_ip             str      dotted IPv4, "" if none
  ap_channel        int
  ap_clients        int
  sta_state         str      off | connecting | connected | failed
  sta_ssid          str
  sta_ip            str      "" if none
  sta_gw            str      "" if none
  sta_dns           str      "" if none
  sta_rssi          int      dBm
  sta_reason        int      last Wi-Fi disconnect reason code (ESP-IDF)
lora
  present           bool     SX127x detected
  version           int      chip version register
  configured        bool
  error             str      last radio error name, "" if none
  profile           str      FAST | BALANCED | RANGE | CUSTOM
  freq_hz           int      requested frequency
  freq_hz_set       int      frequency actually programmed (after synthesizer rounding)
  sf, bw_hz, cr, sync_word, preamble, power_dbm   int
  high_power        bool
  duty_limit        str      "off" | "10%" | "1%"   (string here, int in /api/config)
  raw_bps           int      (cond.: configured) raw LoRa bitrate, bit/s
  airtime_255_ms    num      (cond.: configured) airtime of a 255-byte frame
  tx_enabled        bool
  stats
    tx_frames, tx_bytes, tx_airtime_ms, rx_frames, rx_bytes        int
    rx_crc_err, rx_no_crc                                           int
    tx_drop_antenna, tx_drop_duty, tx_drop_queue, tx_timeout        int
    lbt_defer                                                       int   listen-before-talk deferrals
    duty_used_ms                                                    int   airtime used in the duty window
    duty_budget_ms                                                  int   (cond.: a duty limit is active)
link
  state             str      "up" | "down" | "no peer" | "TX off: antenna not confirmed" |
                             "rx only (TX off: antenna not confirmed)"
  peer              object   (cond.: a current peer exists) neighbour object, see below.
                             SERVER: most recent online CLIENT; CLIENT: most recent online SERVER
  test              object   (cond.: a link test is running or finished)
    running         bool
    error           str
    count           int      PINGs requested
    size            int      frame size, bytes
    sent, received  int
    rtt_min_ms, rtt_avg_ms, rtt_max_ms   int   (cond.: received > 0)
    rssi, snr                             (cond.: received > 0) how this side heard the PONGs; dBm / dB
    remote_rssi, remote_snr               (cond.: received > 0) how the peer heard the PINGs; dBm / dB
    duration_ms, airtime_ms, tx_dropped   int
  mac                         polling MAC layer
    state           str      SERVER: "server"; CLIENT: "searching" | "joined" | "rescue listen"
    slot            int      CLIENT: own slot; 0 on SERVER
    idle_max_ms     int
    switch_in_ms    int      ms until a pending profile switch, -1 = none
    joins, rescue_beacons, duty_waits, join_dups, early_misses   int
    proto           object   protocol versions
      version       int      own current version
      min           int      oldest version understood
      problem       object|null   recent version problem (shown 10 min):
        kind        str      "server_refused" (CLIENT: no common version with the server) |
                             "client_refused" (SERVER: a client's JOIN refused) | "heard" (frames of a version we cannot decode)
        peer_version, peer_min  int
        peer_id     str      (refusals) peer ID
        age_s       int
    sessions        array    one entry per MAC session (SERVER: each client; CLIENT: its server session)
      id            str      peer ID, 12 hex chars
      slot          int
      online        bool
      turns         int      polling turns
      missed        int      turns without answer, total
      stale         int      stale frames received
      probes        int      bare POLLs after an unanswered turn
      proto         int      protocol version agreed in JOIN
      duty_held     int      packets held back for lack of airtime
      idle_ms       int
      queued        int      packets waiting
      tx_new, tx_retx, tx_given_up         int
      rx_delivered, rx_dup                 int
      reasm_done, reasm_timeouts           int   fragment reassembly
      test_rx_bytes int
    bulk            object   (cond.: a bulk throughput test is running or finished; started from the serial console, no HTTP endpoint)
      running bool, error str, bytes int, pkt_size int, queued_bytes int,
      duration_ms int, goodput_bps int, retx int, given_up int
  counters
    rx_foreign, rx_other_net, rx_version, rx_short, rx_own, rx_unhandled   int   rejected/ignored frames by reason
    beacons_tx, pings_tx, pongs_tx, pongs_rx, pings_lost                    int
  beacon_eff_s      int      effective BEACON interval
  ping_eff_s        int      effective PING interval
survey
  on                bool
  interval_s        int      effective interval
  have_reply        bool
  reply_age_s       int
  no_link           bool     no answer for > 3 intervals
  tx_off            bool     antenna not confirmed
  duty_skip         bool     last PING skipped by the duty limit
  rssi_down, snr_down   (cond.: have_reply) server→me, dBm / dB
  rssi_up, snr_up       (cond.: have_reply and uplink values known) me→server, dBm / dB
  rtt_ms            int      (cond.: have_reply)
  level             int      (cond.: have_reply) signal level 0..5
  loss_pct          int      over the last 20 PINGs, -1 = no data yet
  pings, replies, lost, skipped   int
  battery_pct       int
storage                      survey journal storage (there is no separate "sd" object)
  backend           str      "sd" | "flash" | "off"
  sd_mounted, sd_error   bool
  sd_file           str      file currently written on SD
  sd_total_mb, sd_free_mb   int
  flash_records, flash_capacity   int
  written, dropped  int      journal records
  session           int      journal session number
neighbours          array    up to 8 neighbour objects, newest first
```

**Neighbour object** (`link.peer`, `neighbours[]`):

```
id              str     12 hex chars (base MAC of the neighbour)
name            str
role            str     SERVER | CLIENT | RELAY
online          bool
fav             bool    in this device's favorites list
age_s           int     since last frame
rssi            int     dBm, last frame
snr             num     dB, last frame (not rounded)
rssi_avg        int     dBm
snr_avg         num     dB, 1 decimal (truncated)
rx_frames, rx_lost      int
pings, pongs            int
loss_pct        int
rtt_ms, rtt_min_ms, rtt_max_ms, rtt_avg_ms   int
remote_rssi     int     (cond.: peer reported it) how the neighbour hears us, dBm
remote_snr      num     (cond.: same) dB
peer_rtt_ms     int     as measured by the neighbour
peer_loss_pct   int     as measured by the neighbour
```

Note: top-level `role` is only ever `SERVER`/`CLIENT`; `RELAY` can only appear in neighbour objects.

---

## 6. WebSocket /ws

- `GET /ws` with WebSocket upgrade. Auth: the `sid` cookie on the handshake (browsers send it on same-origin upgrades). Without a valid session the upgrade is refused **before** the handshake with `401 {"error":"login required"}`.
- Max 4 concurrent WebSocket clients; further handshakes are refused.
- Push: the status task builds the same JSON as `GET /api/status` and sends it as one text frame to every connected client **once per second** (`vTaskDelay(1000 ms)` loop).
- Client→server frames are read and discarded; frames > 256 bytes close the connection.
- The session is checked again before every push: after logout, password change or session expiry the server closes the socket and sends nothing more.

---

## 7. Diagnostics and neighbours

### POST /api/link/test — auth
Starts a PING series to the current peer. Body: `count` (int, 1..500, default 1), `size` (int, frame bytes 38..255, default 38). Response `send_ok`; results appear in `/api/status` → `link.test`.
Errors: `400 {"error":"count must be an integer 1..500"}` / `"size must be an integer 38..255"`; `409` for `"TX disabled: antenna not confirmed"`, `"a link test is already running"`, `"no peer heard yet (wait for its BEACON)"`.

### POST /api/neighbours/favorite — auth
Body: `id` (str, 12 hex chars, required), `fav` (bool, default true). Adds/removes the device in the favorites list (max 16, saved directly). Response `send_ok`. Errors: `400 {"error":"id must be 12 hex characters"}`, `409 {"error":"favorites list is full (16)"}`, `500`.

### POST /api/time — auth
Sets the device clock from the browser (no RTC battery). Body: `unix_ms` (num, required, between 1.7e12 and 4.1e12). The clock is changed only if it is not yet set or differs by more than 5 s. Response `send_ok`. Error: `400 {"error":"unix_ms missing or implausible"}`.

---

## 8. Survey mode and journal

### POST /api/survey — auth
Body: `on` (bool), `interval_s` (int, 1..255); both optional. Saved directly. Response `send_ok`. Errors: `400 {"error":"interval must be 1..255 s"}`, `500`.

### POST /api/survey/mark — auth
Body: `note` (str, optional). Writes a marker into the journal. Response `send_ok`.

### GET /api/survey/flash?fmt=csv|json — auth
Downloads the journal stored in internal flash. Default `csv` (`text/csv`, `survey_flash.csv`); `fmt=json` gives `application/json` (`survey_flash.json`). Chunked, `Content-Disposition: attachment`. Record layout is defined in `survey_log.c` (not documented here). Export errors are only logged; the response then ends early.

### POST /api/survey/flash/clear — auth
Body: `{"confirm":"CLEAR"}` (exact). Response `send_ok`. Errors: `400`, `500 {"error":"erase failed"}`.

### GET /api/sd/files — auth
Mounts the SD card if needed. Response:
`{"mounted":bool,"total_mb":int,"free_mb":int,"files":[{"name":str,"size":int (bytes)}, ...]}` — at most 200 files.

File name rule (`sd_name_ok`): 5..40 chars, ends in `.csv`, no `..`, `/` or `\`.

### GET /api/sd/file?name=<file> — auth
Downloads one file as `text/csv` attachment (chunked). Errors: `400 {"error":"bad file name"}`, `404 {"error":"file not found"}`.

### POST /api/sd/delete — auth
Body: `name` (str). Errors: `400 {"error":"bad file name"}`, `409 {"error":"this file is being written: stop the survey first"}`, `404 {"error":"file not found"}`. Response `send_ok`.

---

## 9. Security

### POST /api/security/password — auth
Body: `current` (str), `new` (str, 8..64 printable ASCII). On success **all sessions are logged out** (including the caller). Errors: `403 {"error":"current password is wrong"}`, `400`, `500`.

### POST /api/security/netkey — auth
Sets the 256-bit LoRa network key. Body: `{"action":"generate"}` or `{"key_hex":"<64 hex chars>"}`. Saved directly (not via apply-with-rollback). Response: `{"ok":true,"net_key_fp":"<8 hex>"}`. Errors: `400 {"error":"key must be 64 hex characters"}`, `400` when neither form is given, `500`.

### POST /api/security/netkey/show — auth
Explicit reveal of the network key (to copy it to the other device). Body: `password` (str) — the web password is required again. Response: `{"key_hex":"<64 uppercase hex chars>"}`. Errors: `403 {"error":"wrong password"}`, `404 {"error":"network key is not set"}`.

### Secrets policy (from the code)
- Never returned by any endpoint: web password (stored as a hash), AP password, router password, recovery password. Only flags are exposed (`sta_pass_set`, `ap_pass_default`, `web_pass_default`, `pass_default`).
- The network key is returned **only** by `/api/security/netkey/show`; elsewhere only its fingerprint `net_key_fp`.
- Change lists mask the AP password (`********`).
- Request buffers and config copies containing secrets are zeroed after use.
- The login lockout applies only to `/api/login`; `/api/security/password` and `/api/security/netkey/show` check the password without a failure counter (a valid session is required).

---

## 10. System

### POST /api/system/reboot — auth
No body. Response `send_ok` (`reboot_required:false`), reboot ~1 s later.

### POST /api/system/factory-reset — auth
Body: `{"confirm":"RESET"}` (exact). Erases the configuration (the previous settings are kept as a restorable backup), response `send_ok` with `reboot_required:true`, reboot ~1 s later. Errors: `400`, `500 {"error":"erase failed"}`.

### POST /api/setup/restore — auth
Restores the settings kept before the last factory reset. Only while the device is not set up (403 otherwise); `404` if there is no backup, `500` if it cannot be decoded. On success all sessions are logged out and the device reboots (`send_ok` with `reboot_required:true`); log in with the previous password.

### POST /api/system/backup/discard — auth
Discards the backup and a rescued raw copy of the settings storage. `send_ok`; `reboot_required:true` (and a reboot) if a rescued copy was discarded, so the survey journal gets its partition back.

### GET /api/system/coredump — auth
Downloads the stored crash dump (ELF image as written by ESP-IDF, `application/octet-stream`, `coredump.elf`). `404 {"error":"no core dump stored"}` if there is none. Decode on a PC with the ELF of exactly the firmware that crashed (kept by `tools/flash.sh` in `firmware-archive/`):
`esp-coredump --chip esp32 info_corefile -t raw -c coredump.elf firmware-archive/<version>-<sha>.elf`.

### POST /api/system/coredump/erase — auth
Erases the stored dump. Response `send_ok`. Errors: `500 {"error":"erase failed"}`.

---

## 11. Captive portal

`GET /` serves the single-page web UI (a request with a foreign `Host` is redirected to `http://10.10.10.10/`). The OS connectivity probe URLs (Android `/generate_204`, `/gen_204`; Apple `/hotspot-detect.html`, `/library/test/success.html`; Windows `/connecttest.txt`, `/ncsi.txt`, `/redirect`; NetworkManager `/check_network_status.txt`; Firefox `/canonical.html`, `/success.txt`) all answer `302` to `http://10.10.10.10/`, so the OS shows "sign in to network". `GET /captive-portal/api` (RFC 8908, announced via DHCP option 114) returns `{"captive":true,"user-portal-url":"http://10.10.10.10/"}` with `Content-Type: application/captive+json`. No auth on any of these.
