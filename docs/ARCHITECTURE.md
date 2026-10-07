# Architecture

Status: stage 1. Sections marked *(planned)* describe the target design and change as stages land.

## Overview

Two independent services share one LoRa link:

- **Data channel** (MQTT ↔ LoRa): selected topics between the CLIENT's local MQTT broker and an external broker at the SERVER side (e.g. Mosquitto + Home Assistant). Works on any radio profile, including RANGE.
- **IP tunnel**: real Internet access for Wi-Fi users of the CLIENT. Practical on FAST/BALANCED only.

Per device the services are chosen in the UI: Tunnel, Data, or Tunnel + Data. Priority on air: commands > telemetry > interactive tunnel > bulk tunnel.

```
 CLIENT (no Internet)                                         SERVER (home Wi-Fi)
 ┌───────────────────────────────┐                            ┌──────────────────────────────┐
 │ Wi-Fi AP 10.218.N.1/24        │                            │ Wi-Fi STA ── router ── LAN   │
 │  ├ DHCP, DNS cache            │                            │  ├ NAPT (outside = STA)      │
 │  ├ local MQTT broker ◄─ ESPHome/Tasmota/sensors            │  ├ MQTT client ──► broker ──► Home Assistant
 │  └ web UI                     │                            │  └ web UI (AP 10.218.254.1)  │
 │ data bridge: whitelist, topic ids, deadband, last-value queue                              │
 │ LoRa netif 10.218.0.(N+1) ────┼── tunnel ──────────────────┼── LoRa netif 10.218.0.1/16   │
 └──────────────┬────────────────┘                            └──────────────┬───────────────┘
                └──── link: priority queues, seq/SACK, polling, AES-128-GCM ──┘
                       PHY: SX1278 LoRa ≤ 255 B per frame   (optional relays in between)
```

Design decisions:

- **Full IP tunnel + NAPT on the server only** (hybrid: tunnel + local DNS cache + MSS clamping; header compression optional). A proxy-only design would not carry ping, UDP or most apps without per-device configuration.
- **One NAT.** The server's LoRa netif has a /16 mask, so lwIP (which has no routing table) sends replies for any `10.218.N.x` into the LoRa netif; the driver picks the client by the third octet.
- **Link-layer fragmentation** hides the small LoRa frame from IP: tunnel MTU stays 1500. MSS clamping is for interactivity, not correctness.
- **IPv6 is not carried** over the air.
- **Server polls clients** (half-duplex medium, one master): 1 server + N clients; MVP is 1 + 1.
- **Data channel borrows MQTT-SN ideas** (predefined/registered topic ids, compact publish) but is not an MQTT-SN gateway: no sessions or sleeping-client logic are needed, the link layer already handles delivery.
- **Relays** forward frames without decrypting (end-to-end GCM), only for favorites, with hop limit and duplicate cache. No automatic mesh routing: the server knows each client's path. See [PROTOCOL.md](PROTOCOL.md#relaying-later-stage).

## Address plan

| Network | Use |
|---------|-----|
| 10.218.0.0/24 | LoRa tunnel point-to-point: server .1, client slot N → .N+1 |
| 10.218.N.0/24 | Wi-Fi AP of client slot N (1..250), client at .1 |
| 10.218.253.0/24 | AP of a client without a slot (not registered yet) |
| 10.218.254.0/24 | AP of the server (management) |

Chosen to avoid typical home LANs (192.168.x.0/24), Docker, libvirt, k3s and CGNAT/VPN overlays.

## Source layout

| Path | Responsibility |
|------|----------------|
| `src/main.c` | boot sequence, status task (OLED, LED, WebSocket push), startup log |
| `src/app/config.*` | persistent configuration (NVS blob + core keys), device ID, web password (PBKDF2-HMAC-SHA256) |
| `src/app/config_migrate.*`, `config_layouts.h` | versioned blob encoding, frozen old layouts, migration chain (host-tested) |
| `src/app/health.*` | post-OTA self-check, confirm or roll back the image |
| `src/app/boot_guard.*` | factory reset by 5 quick power-on/EN resets (NVS counter) |
| `src/app/status.*` | status snapshot and JSON |
| `src/app/console.*` | serial console on UART0: `help`, `pass show`, `pass set`, `appass set`, `id`, `reboot` |
| `src/hw/` | board pins, LED, battery ADC, SSD1306 driver, 6×8 font |
| `src/radio/` | SX127x register driver, LoRa parameters/presets/airtime, radio control |
| `src/net/` | address plan, Wi-Fi AP/STA manager |
| `src/web/` | HTTP server, REST API, WebSocket, single-page UI (`index.html`, en/ru) |

Planned: `src/link/` (framing, priority queues, ARQ, polling, relay), `src/crypto/`, `src/tunnel/` (lwIP netif, NAPT, DNS), `src/data/` (MQTT bridge, topic table, filters, local sensors).

## MQTT components *(planned)*

| Side | Component | Notes |
|------|-----------|-------|
| SERVER | `espressif/mqtt` 1.1.0 (esp-mqtt; moved out of ESP-IDF in 6.x) | client to the external broker; TLS optional |
| CLIENT | `espressif/mosquitto` 2.0.20~9 (ESP-IDF port of Mosquitto) | broker on the CLIENT AP. `mosq_broker_config.handle_message_cb` delivers every published message to our code, so no loopback client is needed; `handle_connect_cb` allows username/password checks. Dual-licensed EPL-2.0 / EDL-1.0 (BSD-style). Needs `-Wno-error` for this component only (upstream redefines `_GNU_SOURCE`). |

Feasibility test on ESP-IDF 6.1.0 (2026-10-07, see [MEASUREMENTS.md](MEASUREMENTS.md#2026-10-07--mosquitto-broker-on-esp-idf-610)): builds and runs, message callback works, broker ≈ 9 KB heap (incl. 6 KB task stack) plus ≈ 5 KB per connected local client.

PicoMQTT was evaluated and rejected: it is an Arduino library (needs the Arduino core, this project is plain ESP-IDF) and supports QoS 0 only.

## Configuration storage

One NVS blob (`cfg/blob`) with a versioned header, migrated in a chain on load (v1 → v2 → v3 …), plus a pre-migration copy (`cfg/blob_prev`) for OTA rollbacks and version-independent critical keys (`core/*`) for salvage. Details and rules: [TESTPLAN.md](TESTPLAN.md#config-migration-rules).

## OTA safety

Rollback is enabled in the bootloader. A new image is confirmed only after 30 s of stable operation with all self-check items passing (`src/app/health.c`); otherwise the previous image boots. See [TESTPLAN.md](TESTPLAN.md#self-check-after-ota-rollback).

## Boot sequence

1. NVS init, device ID from the base eFuse MAC.
2. Boot guard: count quick power-on/EN resets; 5 → erase config.
3. Load config: migrate older versions, fall back to `blob_prev` (rollback) or core keys (salvage); first boot generates the AP/web password and stores defaults.
4. LED/ADC, OLED (optional).
5. Radio init + configure + register read-back. Failure is reported but does **not** stop boot.
6. Wi-Fi: AP is always started (failsafe); SERVER also starts STA with backoff 1–30 s.
7. Web server, serial console, startup log, OTA self-check (`health`), status task.

## FreeRTOS tasks

| Task | Prio | Stack | Notes |
|------|------|-------|-------|
| `main` (app_main) | 1 | 6144 | exits after start-up |
| `status` | 3 | 4096 | 1 Hz: status collect, OLED, LED, WebSocket broadcast |
| `httpd` | 5 | 8192 | ESP-IDF HTTP server; PBKDF2 runs here |
| `console` | 2 | 3584 | serial console (UART0 RX) |
| `health` | 2 | 3072 | only on a pending OTA image: self-check after 30 s, then exits |
| ESP-IDF Wi-Fi / lwIP / esp_timer | system | — | |
| `radio` *(planned)* | 10 | 4096 | owns SPI + DIO0 IRQ, TX/RX state machine |
| `link` *(planned)* | 8 | 4096 | priority queues, ARQ, fragmentation, polling, relay |
| `mqtt` / `mosquitto` *(planned)* | 4 | 6144 / 5120 | data channel |

SPI is only used by the radio; the driver serialises access with a mutex.

## RAM budget

ESP32-PICO-D4 has no PSRAM. Free heap is shown in the web UI (Diagnostics) and in the startup log; measured numbers go to [MEASUREMENTS.md](MEASUREMENTS.md).

Planned additions (estimates):

| Item | RAM |
|------|-----|
| Link: reassembly 2 × 1.5 KB per peer, TX window 8 × 255 B, priority queues 2 × 8 KB | ≈ 22 KB |
| NAPT table ≈ 256 entries | ≈ 4 KB |
| Data channel: topic table, last-value queue (bounded) | ≈ 4–8 KB |
| Mosquitto broker: ≈ 9 KB running + ≈ 5 KB × local MQTT clients (e.g. 4) — measured | ≈ 29 KB |
| Wi-Fi clients on the CLIENT AP (≈ 5 KB each, default max 4) | ≈ 20 KB |

## Security model

- Web UI: password (PBKDF2-HMAC-SHA256, 2048 iterations, random salt), session cookie (`HttpOnly`, `SameSite=Strict`), 5 failed logins → 30 s lockout. Plain HTTP on the local AP.
- First boot: random 10-character password for the AP and the web UI, shown on the OLED until changed (physical access only). It is never printed in the boot log; the serial console prints it only on the explicit `pass show` command, and `pass set` / `appass set` (or `tools/set_password.py`) set new passwords over USB (USB access = physical access, needed for boards without a working display). The generated password is created once and survives reboots; an own fixed first-boot password can be set for private builds in git-ignored `src/config_local.h` / `platformio_override.ini`.
- Network key (32 bytes): generated or entered in the UI; revealing it requires the password again; otherwise only a 4-byte SHA-256 fingerprint is shown.
- LoRa: end-to-end AES-128-GCM between client and server (relays do not hold keys). See [PROTOCOL.md](PROTOCOL.md).
- Secrets are stored in NVS without flash encryption.

## Third-party material

| Item | Source | License |
|------|--------|---------|
| `src/hw/oled_font.c` | converted from `koi6x9` (X.Org font-misc-cyrillic) | public domain ("Public domain font. Share and enjoy.") |
| ESP-IDF, lwIP, mbedTLS, cJSON, esp-mqtt | linked via PlatformIO `espressif32` | Apache-2.0 / BSD / Apache-2.0 / MIT / Apache-2.0 |
| `espressif/mosquitto` *(planned)* | ESP-IDF component registry | EPL-2.0 / EDL-1.0 |

No code from RNode_Firmware (GPL-3.0) or other projects is included. Register values follow the Semtech SX1276/77/78 datasheet and errata.
