# Architecture

Status: stage 3 done. Sections marked *(planned)* describe the target design and change as stages land.

## Overview

Two independent services share one LoRa link:

- **Data channel** (MQTT ↔ LoRa): selected topics between the CLIENT's local MQTT broker and an external broker at the SERVER side (e.g. Mosquitto + Home Assistant). Works on any radio profile, including RANGE.
- **IP tunnel**: real Internet access for Wi-Fi users of the CLIENT. Practical on FAST/BALANCED only.

Per device the services are chosen in the UI: Tunnel, Data, or Tunnel + Data. Priority on air: commands > telemetry > interactive tunnel > bulk tunnel.

```
 CLIENT (no Internet)                                         SERVER (home Wi-Fi)
 ┌───────────────────────────────┐                            ┌──────────────────────────────┐
 │ Wi-Fi AP 10.10.10.10/24       │                            │ Wi-Fi STA ── router ── LAN   │
 │  ├ DHCP, DNS cache, NAPT      │                            │  ├ NAPT (outside = STA)      │
 │  ├ local MQTT broker ◄─ ESPHome/Tasmota/sensors            │  ├ MQTT client ──► broker ──► Home Assistant
 │  └ web UI                     │                            │  └ web UI (AP 10.10.10.10)   │
 │ data bridge: whitelist, topic ids, deadband, last-value queue                              │
 │ LoRa netif 10.218.0.(N+1) ────┼── tunnel ──────────────────┼── LoRa netif 10.218.0.1/24   │
 └──────────────┬────────────────┘                            └──────────────┬───────────────┘
                └──── link: priority queues, seq/SACK, polling, AES-128-CCM ──┘
                       PHY: SX1278 LoRa ≤ 255 B per frame   (optional relays in between)
```

Design decisions:

- **Full IP tunnel + NAPT on the server only** (hybrid: tunnel + local DNS cache + MSS clamping; header compression optional). A proxy-only design would not carry ping, UDP or most apps without per-device configuration.
- **Same management address everywhere, double NAT.** Every device's AP is 10.10.10.10/24, so the web UI address never depends on role or slot. A CLIENT therefore NATs its Wi-Fi users to its tunnel address (10.218.0.N+1) and the SERVER NATs the tunnel to the router. Two NAT stages cost a few hundred bytes of state per connection; they avoid a per-client routing table in lwIP.
- **Link-layer fragmentation** hides the small LoRa frame from IP: tunnel MTU stays 1500. MSS clamping is for interactivity, not correctness.
- **IPv6 is not carried** over the air.
- **Server polls clients** (half-duplex medium, one master): 1 server + N clients; MVP is 1 + 1.
- **Data channel borrows MQTT-SN ideas** (predefined/registered topic ids, compact publish) but is not an MQTT-SN gateway: no sessions or sleeping-client logic are needed, the link layer already handles delivery.
- **Relays** forward frames without decrypting: they check the network hop tag, the payload stays end-to-end encrypted (AES-128-CCM with session keys from an X25519 JOIN). Modes, budgets and the duplicate cache: [PROTOCOL.md](PROTOCOL.md#relaying-stage-12-planned). No automatic mesh routing.

## Address plan

| Network | Use |
|---------|-----|
| 10.10.10.0/24 | Management / user AP on **every** device and role; device at 10.10.10.10, DHCP .100–.199 |
| 10.218.0.0/24 | LoRa tunnel point-to-point: server .1, client slot N → .N+1 |

The AP subnet is announced with a captive-portal DNS (all A queries → 10.10.10.10, TTL 15 s), DHCP option 114 and the RFC 8908 API; see [CAPTIVE.md](CAPTIVE.md).

A router LAN that is itself 10.10.10.0/24 cannot be used as SERVER uplink (same subnet on both interfaces); this is detected, shown in the web UI and on the OLED (`SUBNET CONFLICT`). 10.218.0.0/24 was chosen to avoid typical home LANs, Docker, libvirt, k3s and CGNAT/VPN overlays.

## Coverage survey

- `app/survey.c`: CLIENT sends a 32-byte PING to the server every survey interval (≥ 3 s, PING+PONG ≤ 10 % airtime); a PING that does not fit the duty-cycle budget is skipped and logged. PONGs already carry the server's RSSI/SNR of the PING (stage 2), so both directions are measured without a protocol change. Loss window 20, level 0–5 from the SNR margin over the SF limit (SF7 −7.5 dB … SF12 −20 dB, weaker direction), LED flash patterns. SERVER logs every PING it receives.
- `app/survey_log.c`: journal task (queue of 12, priority 2). Backends: SD card CSV per session (buffered, fsync every 5 s) or the flash ring (`survey` partition at 0x16000, 40 KB = 1280 × 32-byte records with CRC16, batches of 16, a sector erased once per 128 records); `tools/survey_dump.py` decodes the ring from a raw flash dump. Switches to flash on SD errors / full card, retries the card every 30 s. Export of the flash ring to CSV/JSON fixes relative times from the session's `time` record.
- Display: dedicated survey screens (big font, scale 3, tight spacing; ↑↓ glyphs), the normal screen otherwise. The `status` task stack is 6144 bytes (4096 overflowed with the survey screen).
- Clock: set from the browser (`POST /api/time`) when the web UI is open; ESP-IDF keeps it across software restarts, not across power-on.

## Access protection

- **Management AP in every role**; switching it off is a separate setting, allowed only on a SERVER with a working uplink.
- **Apply with rollback** (`src/app/safe_apply.c`): the current config is stored as `last_known_good` (NVS namespace `apply`), the new one is saved as *pending* with a timeout (60–1800 s, default 300). Confirm → pending cleared. Timeout, or more than 3 boots while pending → `last_known_good` restored, reboot.
- **Router credentials** are tested (`wifi_mgr_test_sta`) before saving.
- **Recovery mode** (`src/app/recovery.c`): 3 quick resets → 10 min with the management AP forced on and a per-board recovery password (NVS namespace `recovery`, generated at first start / factory reset). The config is not touched; a pending change waits for the next normal boot.
- **Serial console** for boards without a display (`src/app/console.c`).

## Source layout

| Path | Responsibility |
|------|----------------|
| `src/main.c` | boot sequence, status task (OLED, LED, WebSocket push), startup log |
| `src/app/config.*` | persistent configuration (NVS blob + core keys), device ID, web password (PBKDF2-HMAC-SHA256) |
| `src/app/config_migrate.*`, `config_layouts.h` | versioned blob encoding, frozen old layouts, migration chain (host-tested) |
| `src/app/health.*` | post-OTA self-check, confirm or roll back the image |
| `src/app/boot_guard.*` | factory reset by 5 quick power-on/EN resets (NVS counter); power-ons with a battery below 3.7 V are not counted |
| `src/app/status.*` | status snapshot and JSON |
| `src/app/console.*` | serial console on UART0: `help`, `pass show`, `pass set`, `appass set`, `id`, `reboot` |
| `src/hw/` | board pins, LED, battery ADC, SSD1306 driver, 6×8 font |
| `src/radio/` | SX127x register driver, LoRa parameters/presets/airtime, radio control |
| `src/net/` | address plan, Wi-Fi AP/STA manager |
| `src/web/` | HTTP server, REST API, WebSocket, single-page UI (`index.html`, en/ru) |

| `src/link/frame.*` | protocol v2 header encode/decode, trailer sizes (host-tested) |
| `src/link/link.*` | link task: neighbour table, BEACON, PING/PONG, link test, survey hooks; routes MAC frames, executes MAC actions outside its lock |
| `src/link/mac.*` | stage 3 MAC: server polling, JOIN, sessions, packet queues, fragmentation, profile proposal, rescue channel, duty-cycle budget, bulk test |
| `src/link/arq.*`, `reasm.*` | selective repeat window / SACK and reassembly (pure C, host-tested) |
| `src/crypto/` | SHA-256, HMAC, PBKDF2 over the PSA Crypto API |

Planned: `src/stats/` (traffic accounting, stage 3b), `src/tunnel/` (lwIP netif, NAPT, DNS), `src/data/` (MQTT bridge, topic table, filters, local sensors), `src/bot/` (Telegram).

The HTTP API is documented in [API.md](API.md) and versioned (`"api"` in every JSON object, `X-API-Version` header).

## MQTT components *(planned)*

| Side | Component | Notes |
|------|-----------|-------|
| SERVER | `espressif/mqtt` 1.1.0 (esp-mqtt; moved out of ESP-IDF in 6.x) | client to the external broker; TLS optional |
| CLIENT | `espressif/mosquitto` 2.0.20~9 (ESP-IDF port of Mosquitto) | broker on the CLIENT AP. `mosq_broker_config.handle_message_cb` delivers every published message to our code, so no loopback client is needed; `handle_connect_cb` allows username/password checks. Dual-licensed EPL-2.0 / EDL-1.0 (BSD-style). Needs `-Wno-error` for this component only (upstream redefines `_GNU_SOURCE`). |

Feasibility test on ESP-IDF 6.1.0 (2026-10-07, see [MEASUREMENTS.md](MEASUREMENTS.md#2026-10-07--mosquitto-broker-on-esp-idf-610)): builds and runs, message callback works, broker ≈ 9 KB heap (incl. 6 KB task stack) plus ≈ 5 KB per connected local client.

PicoMQTT was evaluated and rejected: it is an Arduino library (needs the Arduino core, this project is plain ESP-IDF) and supports QoS 0 only.

## Configuration storage

Power-failure rules (incident 2026-10-14: a CLIENT running a survey on battery lost its settings when the battery ran flat — the dying battery produced a series of power-ons that the boot guard took for five RESET presses):

- quick-reset counting ignores power-ons with a battery below 3.7 V (measured before Wi-Fi starts);
- every factory reset first copies the config blob and the reason into `frbak`; the setup wizard offers to restore it, a completed new setup discards it;
- `nvs_flash_init()` failing with NO_FREE_PAGES / NEW_VERSION no longer formats silently: the raw NVS partition is copied into the `survey` partition (same size in table B) first, the reason is recorded, the flash survey journal stays off until the copy is discarded.


One NVS blob (`cfg/blob`) with a versioned header, migrated in a chain on load (v1 → v2 → v3 …), plus a pre-migration copy (`cfg/blob_prev`) for OTA rollbacks and version-independent critical keys (`core/*`) for salvage. Details and rules: [TESTPLAN.md](TESTPLAN.md#config-migration-rules).

## OTA safety

Rollback is enabled in the bootloader. A new image is confirmed only after 30 s of stable operation with all self-check items passing (`src/app/health.c`); otherwise the previous image boots. See [TESTPLAN.md](TESTPLAN.md#self-check-after-ota-rollback).

## Boot sequence

1. NVS init, device ID from the base eFuse MAC.
2. Battery voltage, then the boot guard: count quick power-on/EN resets unless the battery is below 3.7 V; 5 → factory reset, which first keeps the settings as a restorable backup (NVS namespace `frbak`).
3. Load config: migrate older versions, fall back to `blob_prev` (rollback) or core keys (salvage); first boot generates the AP/web password and stores defaults.
4. LED/ADC, OLED (optional).
5. Radio init + configure + register read-back. Failure is reported but does **not** stop boot.
6. Wi-Fi: AP is always started (failsafe); SERVER also starts STA with backoff 1–30 s.
7. Web server, serial console, startup log, OTA self-check (`health`), status task.

## FreeRTOS tasks

| Task | Prio | Stack | Notes |
|------|------|-------|-------|
| `main` (app_main) | 1 | 6144 | exits after start-up |
| `status` | 3 | 6144 | 1 Hz: status collect, OLED, LED, WebSocket broadcast |
| `httpd` | 5 | 8192 | ESP-IDF HTTP server; PBKDF2 runs here |
| `console` | 2 | 3584 | serial console (UART0 RX) |
| `health` | 2 | 3072 | only on a pending OTA image: self-check after 30 s, then exits |
| ESP-IDF Wi-Fi / lwIP / esp_timer | system | — | |
| `radio` | 10 (core 1) | 4096 | owns SPI + DIO0 IRQ; continuous RX, TX queue (12), listen before talk, duty-cycle window, antenna gate, temporary tune (rescue channel) |
| `survey` | 4 | 3584 | survey PING timing, state for display/web |
| `survey_log` | 2 | 4096 | journal: SD card CSV or flash ring |
| `link` | 5 (core 1) | 4096 | 20 ms tick: BEACON, link test, neighbour table, MAC tick (polling, ARQ, fragmentation, JOIN, profile change); MAC actions (switch/tune radio, save slot table) run after the lock is released |
| `mqtt` / `mosquitto` *(planned)* | 4 | 6144 / 5120 | data channel |

SPI is only used by the radio task (reconfiguration from the web/console is handed to it and waited for); the driver also serialises access with a mutex. Received frames are passed to the link layer in the radio task context; the link layer only queues replies. Lock order is always link → radio.

Duty-cycle accounting is a sliding one-hour window of 60 one-minute buckets kept in `RTC_NOINIT` memory with a magic and CRC32. It survives software restarts (web/console reboot, OTA, config rollback), panics and watchdog resets; time continues from the last stored minute, so the reboot itself counts as zero time (usage is never under-counted). A power-on reset or brownout starts a fresh window — on ESP32 classic this includes the RESET (EN) button, which resets the whole chip (reset reason `POWERON`, RTC memory not retained).

Periodic housekeeping is capped by airtime: BEACON ≤ 1 %, idle POLL+ACK ≤ 5 % (and ≤ 1/4 of a duty-cycle budget). The effective values are shown in the log, `link show` and the status JSON. With a duty-cycle limit the MAC keeps 1/10 of the budget for POLL/ACK/BEACON, admits a packet only if all its fragments fit and lets a started packet finish; see [PROTOCOL.md](PROTOCOL.md#duty-cycle-limit).

MAC timing relies on radio facts exported by `radio_ctl`: `radio_ctl_tx_idle()` (nothing queued, waiting for LBT or on air) and `radio_ctl_last_tx_end_us()`. A turn's answer window starts when the POLL has really left the radio, and an answer that arrives while the turn's own frames are still queued belongs to the previous turn (`stale`). `radio_ctl_rx_signal()` (preamble/header detected) ends a silent turn early.

## RAM budget

ESP32-PICO-D4 has no PSRAM. Free heap is shown in the web UI (Diagnostics) and in the startup log; measured numbers go to [MEASUREMENTS.md](MEASUREMENTS.md).

Planned additions (estimates):

| Item | RAM |
|------|-----|
| Link (current layout): TX window 8 × 223 B per session, packet queue ≤ 8 KB per session, reassembly 6 slots per peer allocated on demand under a global limit | ≈ 12–25 KB per session under load |
| NAPT table ≈ 256 entries | ≈ 4 KB |
| Data channel: topic table, last-value queue (bounded) | ≈ 4–8 KB |
| Mosquitto broker: ≈ 9 KB running + ≈ 5 KB × local MQTT clients (e.g. 4) — measured | ≈ 29 KB |
| Wi-Fi clients on the CLIENT AP (≈ 5 KB each, default max 4) | ≈ 20 KB |

## Security model

- Web UI: password (PBKDF2-HMAC-SHA256, 2048 iterations, random salt), session cookie (`HttpOnly`, `SameSite=Strict`), lockout per client address after 5 wrong passwords (30 s, doubling up to 16 min), so nobody can lock the owner out from another device. WebSocket only with a live session. `/api/setup` only on an unconfigured device. Plain HTTP on the local AP.
- First boot: random 10-character password for the AP and the web UI, shown on the OLED until changed (physical access only). It is never printed in the boot log; the serial console prints it only on the explicit `pass show` command, and `pass set` / `appass set` (or `tools/set_password.py`) set new passwords over USB (USB access = physical access, needed for boards without a working display). The generated password is created once and survives reboots; an own fixed first-boot password can be set for private builds in git-ignored `src/config_local.h` / `platformio_override.ini`.
- Network key (32 bytes): generated or entered in the UI; revealing it requires the password again; otherwise only a 4-byte SHA-256 fingerprint is shown.
- LoRa (stage 4): payload AES-128-CCM end to end between client and server with session keys from an X25519 JOIN (Noise-NK-like: the server has a static key, the client checks its fingerprint); every frame carries a 4-byte hop tag from the network key so relays can filter without decrypting. Until stage 4 frames are not encrypted. See [PROTOCOL.md](PROTOCOL.md#keys-and-encryption-stage-4-decided).
- Secrets are stored in NVS without flash encryption.

## Third-party material

| Item | Source | License |
|------|--------|---------|
| `src/hw/oled_font.c` | converted from `koi6x9` (X.Org font-misc-cyrillic) | public domain ("Public domain font. Share and enjoy.") |
| ESP-IDF, lwIP, mbedTLS, cJSON, esp-mqtt | linked via PlatformIO `espressif32` | Apache-2.0 / BSD / Apache-2.0 / MIT / Apache-2.0 |
| `espressif/mosquitto` *(planned)* | ESP-IDF component registry | EPL-2.0 / EDL-1.0 |

No code from RNode_Firmware (GPL-3.0) or other projects is included. Register values follow the Semtech SX1276/77/78 datasheet and errata.
