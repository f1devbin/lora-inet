# Over-the-air protocol

Protocol version: **2**. Implemented: frame format, `BEACON`, `PING`, `PONG` (stage 2), server polling, `JOIN`, selective-repeat transport with fragmentation, over-the-air profile change and the rescue channel (stage 3). Still to come: authentication and encryption (stage 4: the trailer fields exist and are zero), the data channel (stage 5), relaying (stage 12). Any incompatible change bumps the version; devices drop frames of another version.

Version 2 replaced version 1 in stage 3 (`net_id` in the header, the hop tag trailer, AES-128-CCM instead of AES-GCM). v1 and v2 devices do not understand each other.

## PHY

- LoRa, **explicit header** (implicit header is never used), payload CRC on. Default sync word `0x37` (Meshtastic uses `0x2B`, LoRaWAN `0x34`), so most foreign traffic is already filtered by the radio.
- SF 7–12 (SF6 is not used: it requires implicit header), BW 62.5–500 kHz, CR 4/5–4/8.
- Maximum PHY payload: 255 bytes. The frame length comes from the LoRa header, so the frame has no length field.

## Frame layout

All multi-byte fields are big-endian.

```
header (16) [+ SACK (4)] + payload [+ AEAD tag (8) if ENC] + hop tag (4)
```

| Offset | Size | Field | Notes |
|--------|------|-------|-------|
| 0 | 1 | `magic_ver` | high nibble `0xA` (magic), low nibble protocol version (2) |
| 1 | 1 | `flags` | see below |
| 2 | 2 | `net_id` | public 16-bit id of the network key: first 2 bytes of HMAC-SHA256(network key, `"lora-inet net-id v2"`); 0 while no key is set |
| 4 | 1 | `dst` | 0 = server, 1..250 = slot, 0xFE = unregistered client, 0xFF = broadcast |
| 5 | 1 | `src` | same encoding |
| 6 | 1 | `type` | see below |
| 7 | 2 | `seq` | link sequence number (per session and direction); for stage-2 frames a per-device counter |
| 9 | 1 | `frag` | high nibble: fragment index, low nibble: fragment count − 1 (up to 16) |
| 10 | 4 | `ctr` | per-device frame counter, never repeats within a session key (CCM nonce, duplicate cache key with `src`) |
| 14 | 1 | `route` | high nibble `hop_limit` (0..15), low nibble `hops`; the only byte a relay changes |
| 15 | 1 | `last_hop` | address of the device that transmitted this copy |
| 16 | 0 / 4 | `sack` | present if `flags.SACK`: `ack_base` (2) + 16-bit bitmap (2) |
| … | ≤ 223 | `payload` | |
| end − 12 | 0 / 8 | AEAD tag | AES-128-CCM tag, present if `flags.ENC` (stage 4) |
| end − 4 | 4 | hop tag | truncated AES-CMAC with a key derived from the network key (stage 4; zeros until then) |

Budget of the largest data frame: 16 + 4 (SACK) + **223** (payload) + 8 + 4 = 255 B. The transport splits packets into 223-byte fragments (up to 16, i.e. 3568 B per packet).

Filters on receive, cheapest first: radio CRC and explicit header → magic and version (`rx_foreign`, `rx_version`) → length incl. trailer (`rx_short`) → `net_id` equal to our own (`rx_other_net`) → (stage 4) hop tag → AEAD tag and replay window.

### Flags

| Bit | Name | Meaning |
|-----|------|---------|
| 0 | `ACKREQ` | data frame of the reliable transport (acknowledged via SACK) |
| 1 | `SACK` | `sack` field present |
| 2 | `FRAG` | reserved (fragmentation is signalled by `frag` ≠ 0) |
| 3 | `ENC` | payload encrypted, AEAD tag present (stage 4) |
| 4–5 | `PRIO` | priority class: 3 = command / control, 2 = telemetry, 1 = interactive tunnel (DNS, ICMP, TCP SYN, bare ACK), 0 = bulk tunnel |
| 6 | `RELAY_OK` | relays may forward this frame |
| 7 | `EOT` | end of turn: the sender yields the channel |

### Types

| Value | Name | Notes |
|-------|------|-------|
| 0x01 | `DATA_IP` | IP packet (or fragment) of the tunnel (stage 8) |
| 0x02 | `POLL` | server → client: grant for the client's turn |
| 0x03 | `ACK` | client → server: answer without data |
| 0x10 | `JOIN_REQ` | client → server |
| 0x11 | `JOIN_RESP` | server → client |
| 0x20 | `PING` | link test, coverage survey |
| 0x21 | `PONG` | |
| 0x30 | `PROFILE_PROP` | server → clients: radio profile change at an agreed time |
| 0x40 | `BEACON` | presence of every device; rescue BEACON with profile parameters |
| 0x50 | `DIAG` | counters / health (later) |
| 0x60–0x63 | `PUB`, `PUB_ACK`, `TOPIC_REG`, `TOPIC_REGACK` | data channel (stage 5) |
| 0x70 | `TEST` | bulk transfer test payload |

## Stage 2 frames (neighbours, link test, survey)

`BEACON`, `PING` and `PONG` use the full header with `dst` = 0xFF, `src` = 0x00 (SERVER) or 0xFE (CLIENT), `frag` = 0, `hop_limit` = `hops` = 0, `last_hop` = `src`, `PRIO` = 2. Device IDs travel in the payload.

| Frame | Payload (big-endian) |
|-------|----------------------|
| `BEACON` | `mac[6]` · `role` (1) · `flags` (1: bit 0 relay enabled, bit 1 boot id follows, bit 2 profile follows) · [`boot_id` (2)] · [`profile` (1) `freq_hz` (4) `sf` (1) `bw` (1) `cr` (1) `preamble` (2) `sync` (1)] · `name` (0–16 ASCII) |
| `PING` | `from[6]` · `to[6]` (zeros = anyone) · `rtt_ms` (2, 0xFFFF = none) · `rssi` (2, signed, how the sender hears `to`, 0x7FFF = none) · `snr_q4` (1, signed, 0.25 dB, 0x7F = none) · `loss_pct` (1, 0xFF = none) · padding up to the requested frame size |
| `PONG` | `from[6]` · `to[6]` · `echo_seq` (2) · `rssi` (2, how the PING was received) · `snr_q4` (1) · padding to the size of the PING |

Rules:

- A `PING` addressed to the device (or to zeros) is answered with a `PONG` of the **same on-air size** 3 ms later. A requested link-test frame size is the on-air size (38–255 B, hop tag included).
- A `PING` without `PONG` within 2 × airtime + 300 ms counts as lost (window of the last 32 per neighbour). Receiving a `PING` keeps the device quiet (no own `BEACON`) for 2 s + 3 × airtime.
- `BEACON` every 30 s ±20 % (configurable, 0 = off), at most 1 % airtime. A joined CLIENT does not send `BEACON`s (the server knows it from polling).
- Coverage survey: a minimum-size `PING` (38 B on air) from the CLIENT every ≥ 3 s (≤ 10 % airtime); the `PONG` carries how the server heard the `PING`, so both directions are measured. Suppressed on the rescue channel.

## Medium access (stage 3)

The server is the master. Turn for client *k*:

1. Server sends up to 8 data frames (`ACKREQ`, its SACK piggybacked), then a `POLL` with the grant.
2. After 3 ms the client answers with up to `max_frames` data frames within `max_ms` (the last one carries `EOT`), or with one `ACK` (`EOT`).
3. The server ends the turn on `EOT`, at the deadline (POLL end + grant + ACK airtime + 150 ms), or **early**: if no preamble is detected within 3 ms + (preamble + 12) symbols + 60 ms after the POLL actually left the radio.

An answer counts for the turn only when it arrives after the server's own frames have left the radio (a late answer to the previous turn is counted as `stale`, its SACK and data are still used).

| Frame | Payload |
|-------|---------|
| `POLL` (10) | `max_frames` (1) · `max_ms` (2) · `rssi` (2, how the server hears the client, 0x7FFF = none) · `snr_q4` (1) · `boot_id` (2) · `idle_max` (2, × 100 ms: the server's poll interval for this client) |
| `ACK` (6) | `rssi` (2, how the client hears the server) · `snr_q4` (1) · `idle_max` (2, × 100 ms: the client's own minimum poll interval) · `flags` (1, bit 0 = down to its airtime reserve) |

Scheduling:

- Round robin over sessions; a client with traffic is polled again right away, an idle one at an interval doubling from 200 ms up to `idle_max`.
- `idle_max` = max(1 s, (POLL + ACK airtime) / 5 %, and with a duty-cycle limit (POLL + ACK airtime) × 4 / budget share), the stricter of server and client. FAST without limit: 1 s; FAST with 1 %: 13.2 s.
- Unanswered turn: if frames were in flight, the next turn is a bare `POLL` (probe) to fetch the SACK; an idle `POLL` is repeated after 0.5 s. 8 unanswered turns in a row → client offline, polled every 2 s; session dropped after 120 s offline.
- The client considers the server lost after max(15 s, 4 × `idle_max`) without a `POLL`.
- `boot_id` (random per boot) in `POLL`/`BEACON`: a changed value makes the client re-join (server restarted).

### Duty-cycle limit

With a limit (10 % or 1 % per sliding hour) both sides keep 1/10 of the budget as a reserve for `POLL`/`ACK`/`BEACON`. Data frames stop at the reserve; a new packet is started only if all its fragments fit, a started packet may finish into the reserve. A client low on airtime sets the ACK flag and is polled at idle rate. A turn the server cannot afford is postponed (`duty waits`), not counted as missed. Rescue BEACONs use at most 1/10 of the budget. Result: the link slows down but does not break (TESTPLAN T3-9, T3-10).

## Reliable transport (stage 3)

- Selective repeat per session and direction, window 8 frames, 16-bit SACK bitmap (frames beyond the bitmap are not sent).
- Retries: 6 (8 for `PRIO` ≥ 2), counted only for turns that brought feedback; an unanswered turn does not consume a retry. Age limit 10 s (60 s for `PRIO` ≥ 2), counted from the first transmission.
- Packet queue per session: 8 packets / 8 KB, served strictly by `PRIO`.
- Fragmentation: up to 16 × 223 B; packet id = `seq` of fragment 0 = `seq` − index.
- Reassembly: 6 slots per peer (an 8-frame window can span parts of 5 packets), global memory limit, timeout max(15 s, 3 × poll interval) since the last fragment; when all slots are busy, the least recently active one is evicted.

## Registration (stage 3; authentication in stage 4)

| Frame | Payload |
|-------|---------|
| `JOIN_REQ` (19 + name) | `mac[6]` · `nonce[8]` · `services` (1: bit 0 tunnel, bit 1 data) · `first_seq` (2, the client's first data seq) · `proto_cur` (1) · `proto_min` (1) · `name` (0–16) |
| `JOIN_RESP` (29) | `client_mac[6]` · `server_mac[6]` · `nonce[8]` (echo) · `slot` (1) · `boot_id` (2) · `first_seq` (2, the server's first data seq) · `proto` (1, agreed version) · `server_cur` (1) · `server_min` (1) · `result` (1: 0 = joined, 1 = refused, no common protocol version) |

- A searching client sends `JOIN_REQ` after hearing the server (any frame), with 30–300 ms random delay; retries every 2–5 s **repeat the nonce and `first_seq`**, so the server answers a repeated request without resetting a session it may already use. A new attempt (after losing the server or a reboot) uses a new nonce and resets the session.
- The server assigns a 1-byte slot; slot ↔ MAC table (16 entries) is kept in NVS, so a client gets the same slot after reboots.
- Searching: the client listens on its profile for max(45 s, 3 × BEACON interval + 5 s), then on the **rescue channel** for 70 s, then again on its profile.

## Versions and compatibility

Rule: a firmware understands its **current and the previous** protocol version at least for JOIN, status, profile change and (from stage 6) OTA, so boards in the field can be updated one by one. Each firmware declares `PROTO_MIN..PROTO_VERSION` (now 2..2: there are no v1 boards in the field).

- The header carries the version of each frame. Neighbour frames (`BEACON`, `PING`, `PONG`) and `JOIN_REQ` are sent in the sender's `PROTO_MIN`, so older devices in range can read them.
- `JOIN_REQ` carries the client's `proto_cur`/`proto_min`; the server agrees on min(client cur, server cur) if that is ≥ both minimums and writes it into `JOIN_RESP`. All frames of the session use the agreed version.
- No common version: the server answers `JOIN_RESP` with `result` = 1 and its own range; the client stops retrying for 60 s. Both show the mismatch (web banner, OLED `PROTO S vX C vY`, `link show`) for 10 min instead of failing silently. (While all versions share one frame layout, a JOIN_REQ the server can decode always has a common version; the refusal is the guard for a future layout change.)
- A frame with our magic and a version outside our range cannot be decoded; its version is still read from the first byte and reported ("heard frames of protocol vN"). This is what a user sees when the versions do not overlap at all.
- While the frame layout of a newer version is identical, decoding accepts every version in range with the same code; a version that changes the layout adds a decode branch for the previous one.

**Update order: server first, then the clients.** The new server still speaks the previous version, so old clients keep working; the clients are then updated one by one (later over OTA through the server, which also needs the previous version). An updated client next to an old server works as well, but updating the server first keeps OTA available for everybody. Never skip a version (v2 → v4) while a board on v2 is still in the field.

Test builds `test_proto_v3` (understands v2..v3) and `test_proto_v3only` (v3 only) in `platformio.ini` check this on the bench (TESTPLAN V1–V3).

## Profile change (stage 3)

- `PROFILE_PROP` (13): `profile` (1) · `freq_hz` (4) · `sf` (1) · `bw` (1) · `cr` (1) · `preamble` (2) · `sync` (1) · `switch_in_ms` (2).
- The server queues it with `PRIO` 3 to every session, rewrites `switch_in_ms` on each retransmission and switches at the agreed time (≥ 1.5 s and long enough for one exchange per client) whether or not every client acknowledged. Power and +20 dBm stay local to each device.
- **Rescue channel**: RANGE preset (SF10/125 kHz) on 434.300 MHz, sync `0x37`. The server sends a rescue `BEACON` with its current profile there every 300 s, every 60 s while a client is offline or within 10 min after a profile change (within 1/10 of the airtime budget). A client that lost the server listens there and switches to the announced profile.

## Keys and encryption (stage 4, decided)

- **Network key** (32 bytes, set in the web UI, "generate" button; never logged, not in the config export). From it (HKDF-SHA256 with labels): `K_hop` (hop tag), `K_join` (JOIN authentication), and the public `net_id`.
- **Hop tag** (4 B): AES-CMAC(`K_hop`, header with `route` = 0 ‖ rest of the frame up to the tag) truncated to 32 bits. Every frame of the network carries it; a relay verifies it without any session key. Forgery chance 2⁻³² per attempt — enough for a forwarding decision; confidentiality does not depend on it.
- **Server static key**: X25519 key pair generated at first boot, stored in NVS. The web UI of the SERVER shows its public key fingerprint for copying; the CLIENT has a field for it.
- **JOIN** (Noise-NK-like): the client sends an ephemeral X25519 key; session keys = HKDF(DH(e_c, s_server) ‖ DH(e_c, e_server) ‖ nonces), the server answers with its ephemeral key. A device that only knows the network key (e.g. a relay) cannot impersonate the server. JOIN frames are authenticated with `K_join` (allowlist of client MACs on the server). Without a configured server fingerprint the client still joins but the web UI shows a prominent "server not verified" warning.
- **Payload**: AES-128-CCM, 8-byte tag, separate keys per direction. CCM is chosen because tag truncation is defined by the standard (GCM loses security faster than proportionally with short tags); the ESP32 AES accelerator is used. AAD = header (`route` zeroed) + SACK.
- **Nonce** (13 B): `direction` (1) ‖ `slot` (1) ‖ `boot_id` (2) ‖ 0 (5) ‖ `ctr` (4). `ctr` never repeats under one session key; after a reboot of either side only a new JOIN (new keys) is accepted. Replay window 64 frames over `ctr`; re-JOIN before `ctr` wraps.
- For comparison: LoRaWAN encrypts with AES-CTR and authenticates with a separate 4-byte AES-CMAC MIC — the same idea as our hop tag, but there the MIC is the only integrity check; here the hop tag is for relays and the CCM tag protects the content end to end.

## Relaying (stage 12, planned)

Modes (web, default **off**): off · favourites only (source or destination in the Favourites list) · whole network (same network key) · optional, separate switch: **public relay** for other networks running this firmware.

Before forwarding, in this order: CRC/explicit header/length → magic and version, valid `type`, `hops < hop_limit` → `net_id` and hop tag (modes 2–3; mode 4 checks the format only) → duplicate cache (`src`, `ctr`, 64 entries, ~30 s) → mode filter → airtime budget. Meshtastic, LoRaWAN and noise never pass the magic/version check.

A relay increments `hops`, writes `last_hop` and retransmits after a 0–20 ms random backoff; everything else is forwarded byte for byte (the hop tag excludes `route`). Airtime: a separate forwarding budget (default 30 % of the available airtime), priorities own traffic and favourites > own network > public, per-source rate limit, duty-cycle limit respected. Counters: forwarded per mode, dropped per reason (foreign protocol, bad hop tag, not a favourite, hop limit, duplicate, airtime budget, source limit); relay airtime is a separate line in the traffic statistics.

Cost: on one frequency every hop retransmits the frame, so airtime per delivered frame is multiplied by (hops + 1): **1 relay ≈ 1/2, 2 relays ≈ 1/3** of a direct link, RTT grows by the same factor, hidden nodes lower it further.

## Data channel (MQTT ↔ LoRa) *(stage 5+)*

Independent of the IP tunnel; works on any profile including RANGE.

- **Topic ids** (16 bit) replace topic strings on air, following the MQTT-SN idea of *predefined* and *registered* topic ids. Whitelisted topics get ids at registration (`TOPIC_REG`/`TOPIC_REGACK`, table synchronised after JOIN); topics matched by a wildcard are registered on first use.
- **`PUB` payload** is a list of records, so several values share one frame:

| Size | Field | Notes |
|------|-------|-------|
| 2 | `topic_id` | |
| 1 | `fmt_flags` | bits 0–3 value format; bit 4 `retain`; bit 5 `command` (delivery is acknowledged); bit 6 `last-value` (sent from the offline queue) |
| 1 | `len` | value length |
| n | `value` | |

Value formats: 0 = UTF-8 / raw bytes, 1 = bool, 2 = int32, 3 = float32, 4 = int16 fixed-point ×100, 5 = uint8 (e.g. battery %).

- **Telemetry**: QoS 0, `PRIO` = 2, sent on change with a numeric deadband, min/max interval (heartbeat) and duplicate suppression.
- **Commands**: `PRIO` = 3, acknowledged by `PUB_ACK` (topic id, result); the server publishes the result to a separate MQTT state topic.
- **Offline queue**: last value per topic only, bounded size; flushed on reconnect with the `last-value` flag.
