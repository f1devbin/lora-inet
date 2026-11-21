# Over-the-air protocol

Protocol version: **3**. Implemented: frame format, `BEACON`, `PING`, `PONG` (stage 2), server polling, `JOIN`, selective-repeat transport with fragmentation, over-the-air profile change, the rescue channel (stage 3), and authenticated JOIN plus encrypted sessions (stage 4). Still to come: the data channel (stage 5), relaying (stage 12). Any incompatible change bumps the version; devices drop frames of another version.

Version 3 replaced version 2 in stage 4: `JOIN` is authenticated with the network key and session payloads are encrypted with AES-128-CCM under keys derived from an X25519 exchange. The frame layout is unchanged, but the hop tag and AEAD trailer are now filled in and checked. v2 and v3 devices still see each other's neighbour frames (the `net_id` derivation is unchanged) and report the version mismatch, but a v3 server refuses a v2 `JOIN` and a v3 client refuses a session without encryption.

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
| 0 | 1 | `magic_ver` | high nibble `0xA` (magic), low nibble protocol version (3) |
| 1 | 1 | `flags` | see below |
| 2 | 2 | `net_id` | public 16-bit id of the network key: first 2 bytes of HMAC-SHA256(network key, `"lora-inet net-id v2"`); 0 while no key is set |
| 4 | 1 | `dst` | 0 = server, 1..250 = slot, 0xFE = unregistered client, 0xFF = broadcast |
| 5 | 1 | `src` | same encoding |
| 6 | 1 | `type` | see below |
| 7 | 2 | `seq` | link sequence number (per session and direction); for stage-2 frames a per-device counter |
| 9 | 1 | `frag` | high nibble: fragment index, low nibble: fragment count − 1 (up to 16) |
| 10 | 4 | `ctr` | per-device frame counter, never repeats within a session key (CCM nonce, duplicate cache key with `src`) |
| 14 | 1 | `route` | high nibble `hop_limit` (0..15), low nibble `hops`; a relay changes this byte |
| 15 | 1 | `last_hop` | address of the device that transmitted this copy |
| 16 | 0 / 4 | `sack` | present if `flags.SACK`: `ack_base` (2) + 16-bit bitmap (2) |
| … | ≤ 223 | `payload` | |
| end − 12 | 0 / 8 | AEAD tag | AES-128-CCM tag (8 B), present if `flags.ENC`; AAD = header with `route` and `last_hop` zeroed + SACK |
| end − 4 | 4 | hop tag | first 4 B of AES-CMAC(`K_hop`, header with `route` and `last_hop` zeroed ‖ everything up to the tag) |

Budget of the largest data frame: 16 + 4 (SACK) + **223** (payload) + 8 + 4 = 255 B. The transport splits packets into 223-byte fragments (up to 16, i.e. 3568 B per packet).

Filters on receive, cheapest first: radio CRC and explicit header → magic and version (`rx_foreign`, `rx_version`) → length incl. trailer (`rx_short`) → `net_id` equal to our own (`rx_other_net`) → hop tag (`rx_bad_tag`, all frames) → AEAD tag and replay window (`rx_bad_auth`, session frames).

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

## Registration (stage 4)

`JOIN` authenticates the client with the network key and establishes the session keys. It needs protocol v3 on both sides: a v3 server answers a v2 `JOIN_REQ` with a legacy v2 refusal (result 1 and its version range), so an old client shows "update the server" instead of failing silently, and a v3 client refuses a `JOIN_RESP` that did not agree on v3 (an unencrypted session is never used).

| Frame | Payload |
|-------|---------|
| `JOIN_REQ` (59 + name) | `mac[6]` · `nonce_c[8]` · `e_c_pub[32]` · `services` (1: bit 0 tunnel, bit 1 data) · `first_seq` (2, the client's first data seq) · `proto_cur` (1) · `proto_min` (1) · `name` (0–16) · `tag[8]` |
| `JOIN_RESP` (109) | `client_mac[6]` · `server_mac[6]` · `nonce_c[8]` (echo) · `nonce_s[8]` · `slot` (1) · `boot_id` (2) · `first_seq` (2, the server's first data seq) · `proto` (1, agreed version) · `server_cur` (1) · `server_min` (1) · `result` (1) · `e_s_pub[32]` · `S_pub[32]` · `tag[8]` |

- `tag` = first 8 B of AES-CMAC(`K_join`, label ‖ every byte before the tag), labels `"lora-inet join-req v3"` and `"lora-inet join-resp v3"`. A request with a bad tag is dropped without an answer (`join_bad_auth`); a response with a bad tag is dropped by the client. This proves knowledge of the network key, not identity: every device with the key can forge a JOIN. A client MAC allowlist is a later stage.
- `result`: 0 = joined, 1 = no common protocol version (encryption needs v3), 2 = the server has no network key configured, 3 = the client's tag does not verify (sent without a valid tag, for diagnosis only).
- `nonce_c` is fresh random per attempt and is **repeated with retries**, so the server answers a repeated request without resetting a session it may already use; a new attempt (after losing the server or a reboot) uses a new nonce and resets the session. `nonce_s` is fresh for every successful answer.
- `e_c`, `e_s`: ephemeral X25519 key pairs, one per attempt / answer. `S_pub`: the server's static X25519 public key (private key in NVS, generated at first boot, never in the config export). The client stores `S_pub` in its config; without it the client still joins but the web UI shows "server not verified" (trust on first use, no silent pinning).
- Session keys (both sides must derive the same):
  - server: `ss = X25519(s_priv, e_c_pub) ‖ X25519(e_s_priv, e_c_pub)`
  - client: `ss = X25519(e_c_priv, S_pub) ‖ X25519(e_c_priv, e_s_pub)`
  - `salt = nonce_c ‖ nonce_s`, `info = "lora-inet session v3" ‖ client_mac ‖ server_mac ‖ slot`
  - `K_c2s ‖ K_s2c = HKDF-SHA256(ss, salt, info, 32)` (first and second 16 bytes).
  - All-zero X25519 outputs are rejected; `ss`, ephemeral private keys and non-secret intermediates are wiped from RAM after use.
- The server assigns a 1-byte slot; the slot ↔ MAC table (16 entries) is kept in NVS, so a client gets the same slot after reboots.
- Searching: a client sends `JOIN_REQ` after hearing the server (any frame) with a 30–300 ms random delay, retrying every 2–5 s, and listens on its profile for max(45 s, 3 × BEACON interval + 5 s), then on the **rescue channel** for 70 s, then again on its profile.
- The server fingerprint is the first 8 bytes of SHA-256(`S_pub`), shown in hex; the client compares `S_pub` from `JOIN_RESP` with its stored copy and refuses on a mismatch.

### Session payload protection

- Frames that belong to a session (`POLL`, `ACK`, `DATA_*`, `PROFILE_PROP`, `PROFILE_ACK`, test payloads) carry `flags.ENC` and an AES-128-CCM tag (8 B). AAD = the 16-byte header with `route` and `last_hop` zeroed, plus the SACK field when present; only the payload is encrypted.
- Nonce (13 B): `dir` (1: 0 = client → server, 1 = server → client) ‖ `slot` (1) ‖ sender `boot_id` (2) ‖ zeros (5) ‖ `ctr` (4). `ctr` starts at 0 after `JOIN`, increases by one per frame, never repeats under one key; a reboot forces a new `JOIN` with new keys.
- Replay window: 64 frames over `ctr` per direction, reset by `JOIN`. A frame outside the window, a duplicate `ctr`, a bad CCM tag or a wrong `dir` is dropped (`rx_bad_auth`).
- `JOIN_REQ`, `JOIN_RESP`, `BEACON`, `PING` and `PONG` are not encrypted (they carry no user data and must be readable before a session exists); they are still covered by the hop tag, and JOIN additionally by `K_join`.

## Versions and compatibility

Each firmware declares `PROTO_MIN..PROTO_VERSION`, now **2..3**: v3 devices still decode v2 neighbour frames and report the version, but v3 sessions need v3 on both sides. Stage 4 is the exception to the "current and previous" rule because an unauthenticated JOIN cannot be upgraded in place.

- The header carries the version of each frame. Neighbour frames (`BEACON`, `PING`, `PONG`) are sent in the sender's `PROTO_MIN`, so older devices in range can read them; `JOIN_REQ` is sent in `PROTO_VERSION` (a v3 client cannot authenticate itself in the v2 format).
- `JOIN_REQ` carries the client's `proto_cur`/`proto_min`; the server agrees on min(client cur, server cur) if that is ≥ both minimums and writes it into `JOIN_RESP`. All frames of the session use the agreed version. A session is only accepted at v3 (encryption is mandatory).
- No common version or a v2 client: the server answers with a `JOIN_RESP` in the requester's format, `result` = 1 and its own range; the client stops retrying for 60 s. Both show the mismatch (web banner, OLED `PROTO S vX C vY`, `link show`) for 10 min instead of failing silently.
- A frame with our magic and a version outside our range cannot be decoded; its version is still read from the first byte and reported ("heard frames of protocol vN").
- Decoding accepts every version in range; a version that changes the layout adds a decode branch for the previous one (the JOIN payload is the first such case).

**Update: all boards must reach v3; there is no mixed encrypted/unencrypted network.** Update the server first (its v3 firmware still refuses v2 JOINs, so the clients stop joining until they are updated too — plan a short window), then the clients one by one. OTA from the server needs a working session, so update over USB if the server was updated first. A v3 client next to a v2 server does not join and reports "update the server".

Test builds `test_proto_v3` (understands v2..v3) and `test_proto_v3only` (v3 only) in `platformio.ini` check this on the bench (TESTPLAN V1–V3); after stage 4 the first one is the normal build.

## Profile change (stage 3)

- `PROFILE_PROP` (13): `profile` (1) · `freq_hz` (4) · `sf` (1) · `bw` (1) · `cr` (1) · `preamble` (2) · `sync` (1) · `switch_in_ms` (2).
- The server queues it with `PRIO` 3 to every session, rewrites `switch_in_ms` on each retransmission and switches at the agreed time (≥ 1.5 s and long enough for one exchange per client) whether or not every client acknowledged. Power and +20 dBm stay local to each device.
- **Rescue channel**: RANGE preset (SF10/125 kHz) on 434.300 MHz, sync `0x37`. The server sends a rescue `BEACON` with its current profile there every 300 s, every 60 s while a client is offline or within 10 min after a profile change (within 1/10 of the airtime budget). A client that lost the server listens there and switches to the announced profile.

## Keys and storage (stage 4)

- **Network key** (32 bytes, set in the web UI with a "generate" button; never logged, not in the config export, `netkey show` prints only fingerprints). Derivations are domain-separated:
  - `net_id` = first 2 bytes of HMAC-SHA256(network key, `"lora-inet net-id v2"`) — unchanged from v2, so a version mismatch is still visible instead of looking like a foreign network;
  - `K_hop` = HKDF-SHA256(network key, info `"lora-inet hop v3"`, 16 B); first 4 B of AES-CMAC(`K_hop`, …) = hop tag. A relay verifies it without any session key; forgery chance 2⁻³² per attempt — enough for a forwarding decision, confidentiality does not depend on it;
  - `K_join` = HKDF-SHA256(network key, info `"lora-inet join v3"`, 16 B); JOIN frame tags.
- Without a network key (`net_id` = 0) a device sends and accepts frames with an all-zero hop tag and cannot join; the web UI asks for the key.
- **Server static key**: X25519 key pair generated at first boot (PSA, `esp_fill_random`), private key in NVS, never in the config, logs or export. `S_pub` and its fingerprint (first 8 B of SHA-256, hex) are shown on the SERVER's Security page and in the console for copying to clients; a factory reset creates a new pair, so clients with the old fingerprint refuse to join until it is updated.
- **Client trust**: the config stores `S_pub` (32 B) and whether it was set. A client without it still joins (TOFU) but shows "server not verified" until the key is pasted.
- **Ephemeral keys** (`e_c`, `e_s`) exist only in RAM for one JOIN attempt; `ss` and the intermediates are wiped after the session keys are derived.
- Changing the network key or the server static key closes all sessions and forces a re-JOIN.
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
