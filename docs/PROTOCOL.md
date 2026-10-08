# Over-the-air protocol

Protocol version: **1 (draft)**. Implemented: header, `BEACON`, `PING`, `PONG` (stage 2, see [Stage 2 frames](#stage-2-frames)). Still to come: the rest of the link layer in stages 3–4, the data channel in stage 5, relaying in a later stage. The fields for all of them are defined now so the frame format does not change when they land. Any incompatible change bumps the version.

## PHY

- LoRa, **explicit header** (implicit header is never used), payload CRC on.
- SF 7–12 (SF6 is not used: it requires implicit header), BW 62.5–500 kHz, CR 4/5–4/8.
- Maximum PHY payload: 255 bytes. The frame length comes from the LoRa header, so the frame has no length field.
- Integrity: LoRa payload CRC (per hop) + AES-GCM tag (end to end).

## Frame layout

All multi-byte fields are big-endian.

| Offset | Size | Field | AAD | Notes |
|--------|------|-------|-----|-------|
| 0 | 1 | `magic_ver` | yes | high nibble `0xA` (magic), low nibble protocol version |
| 1 | 1 | `flags` | yes | see below |
| 2 | 1 | `dst` | yes | 0 = server, 1..250 = slot, 0xFF = broadcast |
| 3 | 1 | `src` | yes | same encoding |
| 4 | 1 | `type` | yes | see below |
| 5 | 2 | `seq` | yes | link sequence number (per peer and direction) |
| 7 | 1 | `frag` | yes | high nibble: fragment index, low nibble: fragment count − 1 (up to 16) |
| 8 | 4 | `ctr` | yes | nonce counter, unique per transmission by the originator; with `src` it is the packet id |
| 12 | 1 | `route` | **no** | high nibble: `hop_limit` (set by originator, 0..15), low nibble: `hops` (incremented by each relay) |
| 13 | 1 | `last_hop` | **no** | address of the device that transmitted this copy (originator or relay) |
| 14 | 0 / 4 | `sack` | yes | present if `flags.SACK`: `ack_base` (2) + 16-bit bitmap (2) |
| … | ≤ 229 | `payload` | — | encrypted |
| end | 12 | `tag` | — | AES-GCM tag (96 bit) |

Overhead: 14 B header + 12 B tag = 26 B; up to **229 B** of payload per frame (225 B with `sack`).

`route` and `last_hop` are the only fields a relay changes. They are excluded from the AAD (bytes 0–11 and `sack`), so the GCM tag stays valid after forwarding. Consequence: they are not authenticated. A forged value can only mislead path bookkeeping (it cannot change content or cause delivery of forged data); the server cross-checks `last_hop` against the registered path.

### Flags

| Bit | Name | Meaning |
|-----|------|---------|
| 0 | `ACKREQ` | sender wants an acknowledgement |
| 1 | `SACK` | `sack` field present |
| 2 | `FRAG` | payload is a fragment of a larger packet |
| 3 | `ENC` | payload encrypted (always set after JOIN) |
| 4–5 | `PRIO` | priority class: 3 = command, 2 = telemetry, 1 = interactive tunnel (DNS, ICMP, TCP SYN, bare ACK), 0 = bulk tunnel |
| 6 | `RELAY_OK` | relays may forward this frame |
| 7 | `EOT` | end of turn: sender yields the channel |

Queues are served strictly by `PRIO`, highest first: a command never waits behind tunnel traffic. A transmission in progress is not interrupted (a 255 B frame on FAST is ~100 ms).

### Types

| Value | Name | Notes |
|-------|------|-------|
| 0x01 | `DATA_IP` | IP packet (or fragment) of the tunnel |
| 0x02 | `POLL` | server grant: max frames / max time for the client's turn |
| 0x03 | `ACK` | standalone acknowledgement |
| 0x10 | `JOIN_REQ` | client → server: MAC, nonce, services |
| 0x11 | `JOIN_RESP` | server → client: slot, nonce, path, poll schedule |
| 0x20 | `PING` | link test |
| 0x21 | `PONG` | |
| 0x30 | `PROFILE_PROP` | radio profile change proposal |
| 0x31 | `PROFILE_ACK` | |
| 0x40 | `BEACON` | presence of every device (neighbour list); from stage 3 the server also sends it on the RANGE-safe profile |
| 0x50 | `DIAG` | counters / health |
| 0x60 | `PUB` | data channel: one or more topic publications |
| 0x61 | `PUB_ACK` | data channel: delivery result of a command |
| 0x62 | `TOPIC_REG` | data channel: register topic name ↔ topic id |
| 0x63 | `TOPIC_REGACK` | |

## Stage 2 frames

Until JOIN exists (stage 4) devices have no slot and frames are **not encrypted** (`ENC` = 0, no tag). The header is the full v1 header: `dst` = 0xFF, `src` = 0x00 for a SERVER and 0xFE (unregistered) for a CLIENT, `seq` and `ctr` count every frame of the sender (`seq` starts at a random value), `frag` = 0, `hop_limit` = `hops` = 0, `last_hop` = `src`, `PRIO` = 2. Device IDs travel in the payload. Once a network key is set (stage 4), unencrypted frames other than `BEACON` will be rejected.

| Frame | Payload (big-endian) |
|-------|----------------------|
| `BEACON` | `mac[6]` · `role` (1) · `flags` (1, bit 0 = relay enabled) · `name` (0–16 ASCII) |
| `PING` | `from[6]` · `to[6]` (zeros = anyone) · `rtt_ms` (2, last RTT the sender measured to `to`, 0xFFFF = none) · `rssi` (2, signed: how the sender hears `to`, 0x7FFF = none) · `snr_q4` (1, signed, 0.25 dB, 0x7F = none) · `loss_pct` (1, 0xFF = none) · padding up to the requested frame size |
| `PONG` | `from[6]` · `to[6]` · `echo_seq` (2, `seq` of the PING) · `rssi` (2, how the PING was received) · `snr_q4` (1) · padding to the size of the PING |

Rules:

- A device answers a `PING` addressed to it (or to zeros) with a `PONG` of the **same frame size** after 3 ms (TX→RX turnaround of the pinger), so a link test loads both directions equally.
- RTT is measured from queuing the `PING` to receiving the `PONG`; it includes both airtimes.
- A `PING` without `PONG` within 2 × airtime + 300 ms counts as lost (window of the last 32 per neighbour).
- Receiving a `PING` keeps the device quiet (no own `BEACON` or keepalive) for 2 s + 3 × airtime, so a running exchange is not hit by its own frames.
- `BEACON` every 30 s ±20 % (configurable, 0 = off); a SERVER sends a keepalive `PING` to each online CLIENT every 10 s (configurable). Both stop while the device runs a link test. Airtime caps raise the intervals on slow profiles: `BEACON` ≤ 1 %, keepalive PING+PONG ≤ 2 % (FAST: 2 s / 2 s minimum, BALANCED ≈ 7 s / 7 s, RANGE 46 s / 46 s).
- A neighbour is online if heard within max(15 s, 3 × ping interval, 3 × beacon interval); entries expire after 10 min. Sequence gaps (≤ 200) count as lost frames of that neighbour.
- Frames with another magic (other LoRa users with the same sync word) or another version are counted and dropped; frames sent without a payload CRC are dropped by the radio layer.

Medium access in stage 2 is listen-before-talk only (wait while a preamble/header is being received, max 1 s). Collisions between one device's `BEACON`/keepalive and the other's test exchange are still possible and show as occasional single losses; the server-polled access of stage 3 removes them.

### Coverage survey

Uses the stage-2 `PING`/`PONG` unchanged: a 32-byte `PING` from the CLIENT (`to` = server, or zeros if the server was not heard recently), the server's `PONG` carries how it received the `PING` (`rssi`, `snr_q4`), so both directions are measured. No new fields; protocol version stays 1.

## Addressing and registration

- Device identity: base eFuse MAC (6 bytes, not a secret).
- The client sends `JOIN_REQ` with its full MAC, a random nonce `Nc` and its services (Tunnel / Data). The MAC and nonce are carried in the clear but authenticated (key derived from the PSK), so relays can read them.
- The server checks the allowlist and assigns a 1-byte slot. The slot ↔ MAC table lives **only on the server** (NVS), so a slot is stable across reboots. Relays never assign or rewrite addresses.
- If the `JOIN_REQ` arrived through a relay (`hops > 0`), the server stores the path "client N via relay R" (`last_hop`) and returns it in `JOIN_RESP`. Registration through a relay works the same way as direct registration.

## Keys and nonces

- Network key (PSK, 32 bytes) is configured on every device.
- Session keys: `K_c2s`, `K_s2c` = HKDF-SHA256(PSK, `Nc ‖ Ns ‖ MAC`). Every JOIN produces fresh keys, so counters restart at 0 without persisting anything.
- Nonce (12 bytes): `dir (1) ‖ slot (1) ‖ 0x0000 ‖ ctr (4) ‖ 0x00000000`.
- Encryption is **end to end** between client and server. A relay has no session key and never decrypts the payload.
- Replay protection: 64-entry sliding window over `ctr`; re-JOIN when `ctr` ≥ 2³¹. The same window drops duplicates delivered via several paths.

## Reliability

- Selective repeat, window 8 frames, SACK piggybacked on data frames.
- Up to 3 retransmissions (4 for `PRIO` ≥ 2); frames older than 2 × SRTT are dropped (TCP recovers).
- Reassembly: 2 slots per peer, 4 KB limit, timeout max(3 × RTT, 2 s); duplicates dropped by `seq`.

## Medium access

The server is the master: it sends to client *k* (data or `POLL`) with a grant (max frames / max time); the client answers with up to that many frames, the last one with `EOT`. Idle clients are polled every 0.2–2 s (adaptive). For a client registered via a relay the server reserves the relay's forwarding time in the same turn (the slot is about twice as long per hop).

## Profile change

`PROFILE_PROP` (profile, parameters, switch time) → `PROFILE_ACK`; both sides switch at the agreed time. If no valid frame arrives within 5 s, both fall back to the last working profile, then to the RANGE-safe profile. The server sends periodic `BEACON`s on the RANGE-safe profile so a lost client can find it.

## Relaying *(later stage)*

No automatic mesh routing. A device with **Relay** enabled (any role, or the RELAY-ONLY role) forwards a frame only if **all** hold:

1. `flags.RELAY_OK` is set;
2. `hops < hop_limit` (default `hop_limit` = 2, configurable 1..15);
3. `src` or `dst` belongs to the relay's **Favorites** (device IDs; the relay learns slot ↔ MAC from `JOIN_REQ`/`JOIN_RESP` it overhears or from a server push);
4. `(src, ctr)` is not in the duplicate cache (32 entries, 10 s);
5. `src` is not the relay itself.

When forwarding it increments `hops`, writes its own address into `last_hop` and retransmits after a random 0–20 ms backoff. Everything else (including the payload) is forwarded byte for byte.

The server sets `RELAY_OK` on downlink frames only for clients registered via a relay, and accounts for the extra airtime when scheduling. Relay statistics: forwarded, dropped (not in favorites / hop limit / duplicate), airtime used.

### Throughput cost

On one frequency every hop retransmits the same frame, so airtime per delivered frame is multiplied by (hops + 1). Upper bound of useful throughput relative to a direct link: **1 relay ≈ 1/2, 2 relays ≈ 1/3**; RTT grows by the same factor. In practice it is lower still: relays add turnaround time, devices that cannot hear each other (hidden nodes) collide, and a relay with a duty-cycle limit carries everyone's traffic.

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

Value formats: 0 = UTF-8 / raw bytes, 1 = bool, 2 = int32, 3 = float32, 4 = int16 fixed-point ×100, 5 = uint8 (e.g. battery %). A temperature like `21.37` costs 2 bytes instead of 5 as text plus the topic string.

- **Telemetry**: QoS 0, `PRIO` = 2, sent on change with a numeric deadband, min/max interval (heartbeat) and duplicate suppression.
- **Commands**: `PRIO` = 3, `ACKREQ`; the receiver returns `PUB_ACK` (topic id, result). The server publishes the result to a separate MQTT state topic so Home Assistant sees whether the command arrived.
- **Offline queue**: last value per topic only, bounded size; flushed on reconnect with the `last-value` flag.
