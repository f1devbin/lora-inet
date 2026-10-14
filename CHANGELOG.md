# Changelog

All notable changes are documented here. The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), versions follow [Semantic Versioning](https://semver.org/).

## [Unreleased]

### Added — stage 3 (reliable transport, polling, JOIN, profile change) — 0.4.0-stage3
- **Protocol v2** (breaking): `net_id` in the header, trailer with AEAD tag (stage 4) and a 4-byte hop tag on every frame; 223 B payload per frame. Frames of another network id are dropped (`rx_other_net`).
- Server polling MAC (`src/link/mac.c`): round robin, adaptive idle interval, probes after silent turns, early end of silent turns, offline detection, session drop after 120 s.
- Unauthenticated JOIN (slot table in NVS, repeated requests answered without a session reset); client search / rescue listen states.
- Over-the-air profile change with an agreed switch time; rescue channel (RANGE, 434.300 MHz) with rescue BEACONs.
- Selective repeat transport with SACK (window 8), packet queues with priorities, fragmentation up to 16 × 223 B, reassembly with 6 slots per peer.
- Duty-cycle aware access: idle polling within 1/4 of the budget, data stops at a 10 % reserve, whole packets only, client reports its limit in ACK.
- HTTP API version 1: `"api": 1` in every JSON object response and the WebSocket status, `X-API-Version` header; reference in `docs/API.md`.
- Console: `link show`, `lora bulk`, `lora drop` (test), `radio duty off|10|1`; MAC state in the status JSON. `tools/bench_bulk.sh`.
- `tools/survey_dump.py`: survey ring from a raw flash dump to CSV; `tools/migrate_partitions.sh`.

### Changed
- **Partition table B**: OTA slots 2 × 1856 KB, NVS 40 KB, survey ring 40 KB (1280 records) before the app slots, coredump 64 KB, `stats` LittleFS 192 KB. Boards with table A: `tools/migrate_partitions.sh` (settings preserved). Core dumps to flash enabled.
- `tools/flash.sh` takes the otadata / app offsets from `partitions.csv`.
- Radio changes from web and console go through the link layer: with joined clients a shared parameter change is negotiated over the air.
- Keepalive PINGs replaced by polling; joined clients do not send BEACONs.
- Crypto plan: AES-128-CCM (8-byte tag) + hop tag + X25519 JOIN instead of AES-128-GCM.
- Link test frame size is the on-air size, 38–255 B.

### Fixed — settings lost when the battery ran flat (0.4.1)
- A dying battery switches the board on and off repeatedly; the quick-reset guard counted those power-ons as RESET presses and performed a factory reset after five. Power-ons with a battery below 3.7 V are no longer counted.
- Every factory reset keeps the previous settings as a backup; the setup wizard offers to restore them (`POST /api/setup/restore`, console `config restore-backup confirm`).
- An unreadable settings storage is no longer formatted silently: a raw copy is kept in the survey partition and the reason is shown.
- Purchase link for the boards in the README.

### Security
- `/api/setup` only on a device that is not set up (403 otherwise); the System page no longer re-runs the wizard.
- Wrong-password lockout per client address with a growing pause (30 s, doubling to 16 min) instead of a global lockout; also for password change and key reveal.
- WebSocket: refused without a session before the handshake (401); logout, password change and expiry close the socket.
- Numeric request fields validated before conversion: out of range / not an integer → 400 (no truncation, no clamping); preset radio parameters with a fixed profile must match it.

### Added — compatibility and diagnostics
- Protocol version negotiation in JOIN (current + previous version rule), refusal with both version ranges, mismatch shown in the web UI, on the OLED and in `link show`. Test builds `test_proto_v3`, `test_proto_v3only`.
- Core dumps: `GET /api/system/coredump`, `POST /api/system/coredump/erase`, status field, System page, console `coredump [erase]`, `debug crash confirm` (test). `tools/flash.sh` archives the flashed ELF/bin.
- `tools/web_security_test.py` (TESTPLAN W1–W8).

### Fixed
- WebSocket status push never reached the browser on ESP-IDF 6 (handler not called for the handshake); the UI had been polling.
- Repeated JOIN_REQ reset a session in use (packets lost silently).
- Late answers to a previous turn were counted for the current one (tries burnt, turn cut short).
- ARQ age counted from the push, so frames waiting for airtime expired unsent.
- Reassembly eviction considered only two of six slots; timeout now by inactivity.
- A searching client gave up before hearing a second BEACON (search window now ≥ 3 BEACON intervals).
- `POST /api/link/test` answered invalid arguments with 409 instead of 400.


### Added — coverage survey
- Survey mode (web, `survey on|off`): CLIENT PINGs the server (3 s, ≤ 10 % airtime, duty limit respected and shown), both directions measured, loss of the last 20, level 0–5, LED flash patterns; SERVER logs received PINGs and lists clients on its display.
- Big-font OLED survey screens (scale 3, ↑↓ glyphs), NO LINK indication.
- Journal: microSD (FAT32, CSV per session, fsync every 5 s, hot removal/insertion, fallback to flash on errors / full card) or a 4096-record ring in the internal flash (new `survey` partition, batched writes). Web export CSV/JSON, SD file list/download/delete, point marking with notes, clock set from the browser.
- `tools/coverage_map.py`: CSV + GPX → Leaflet/OSM HTML map (and GeoJSON); test `tests/tools/test_coverage_map.py`.
- Config v6: `survey_on`, `survey_interval_s`.

### Fixed
- SPI DMA channels assigned explicitly (LoRa CH1, SD CH2): with `AUTO` the second bus failed and ESP-IDF crashed in its error path.
- `status` task stack 4096 → 6144 (overflow with the survey screen).


### Added — stage 2 (LoRa link)
- SX127x TX/RX: continuous receive with DIO0 interrupt, packet RSSI/SNR (LF port formula), CRC check, listen before talk.
- Radio task: TX queue, antenna gate, duty-cycle limiter (1-hour sliding window), counters.
- Link layer: protocol v1 header, BEACON, PING/PONG (same-size answers), keepalive PINGs from the SERVER, neighbour table (RSSI/SNR, RTT, loss, sequence gaps), link test (1–500 PINGs, 32–255 B).
- Config v5: `antenna_ok` (transmit only after confirmation; migrated configs start with TX off), BEACON and keepalive intervals.
- Web UI: antenna confirmation (wizard, LoRa page, red banner), link card on the dashboard, LoRa counters and link test on Diagnostics, Neighbours page with favorites. Name, antenna and link intervals are saved without the confirm/rollback step.
- Console: `antenna`, `radio show|power|profile`, `neigh`, `lora ping`, `lora test`.
- Host tests: frame header, duty-cycle window.

### Changed
- Duty-cycle window kept in RTC memory: survives software restarts, panics, watchdog resets, OTA reboots (not power-on / RESET button).
- BEACON and keepalive intervals capped by airtime (≤ 1 % / ≤ 2 %), raised automatically on slow profiles.

### Fixed
- Web UI: enabling +20 dBm no longer overwrites the stored duty-cycle limit (the firmware forces 1 % on its own).

### Added — access protection
- Access protection: management AP in every role (switching it off is a separate SERVER-only setting); apply-with-rollback for role, AP, radio and wizard changes (confirm within 1–30 min, default 5; `last_known_good` in NVS); summary page before applying.
- Router credentials are tested before saving (wrong password / network not found are reported, nothing saved).
- Recovery mode: 3 quick resets → 10 min with a per-board recovery password (OLED, `appass show`, accepted by the web login). 5 resets → factory reset as before.
- Serial console: `role show|set`, `ap show`, `appass show`, `config show|confirm|rollback`, `factory-reset confirm`. `tools/quick_reset.py`; `tools/set_password.py --stdin`.
- Captive portal on the management AP: DNS catch-all (TTL 15 s), OS probe redirects, DHCP option 114 + RFC 8908 API.
- First-setup wizard (role, name, AP and web passwords, network key, router).
- Web UI: "Show" button on every password field, repeat fields for AP and web passwords, confirm/rollback banner, recovery banner, uplink subnet conflict warning.
- Config v4 (`ap_mgmt_off`), migrated from v3.

### Changed
- One management address in every role: **10.10.10.10** (AP subnet 10.10.10.0/24). The old per-role 10.218.x.1 addresses are gone; the CLIENT will NAT users into the tunnel.
- Web API: `/api/config/wifi` and `/api/config/lora` replaced by `/api/apply/preview`, `/api/apply`, `/api/apply/confirm`, `/api/apply/rollback`, `/api/wifi/uplink`, `/api/setup`.

## [0.1.0-stage1] — in progress

### Added
- ESP-IDF project for LILYGO T3 V1.6.1 (PlatformIO, `espressif32` 7.1.3 pinned), 4 MB partition table with two OTA slots.
- Persistent configuration in NVS; device ID from the base eFuse MAC. Fields reserved for services (Tunnel / Data), relay (enable, hop limit, favorites).
- First boot: random AP/web password shown on the OLED only.
- Factory reset by 5 quick RESET presses, or from the web UI.
- SX127x driver: reset, version check, LoRa configuration with register read-back, datasheet errata 2.1/2.3 settings; presets FAST / BALANCED / RANGE / CUSTOM; airtime and raw bitrate calculation.
- Wi-Fi: always-on management AP (failsafe), uplink STA for SERVER with backoff.
- Web UI (en/ru, high-contrast dark theme): login, live status via WebSocket, Wi-Fi/role, LoRa, security (password, network key), diagnostics, reboot/factory reset.
- SSD1306 status display, LED heartbeat, battery voltage.
- Serial console (`help`, `pass show`, `pass set`, `appass set`, `id`, `reboot`) and `tools/set_password.py`: show or set passwords over USB for boards with a broken display.
- Optional own first-boot password for private builds (`LGW_DEFAULT_PASS` in git-ignored `src/config_local.h` or `platformio_override.ini`; template `src/config_local.example.h`).

- MIT license.

- Config versioning with a migration chain (v1 → v2 → v3), `blob_prev` for OTA rollback and version-independent core keys for salvage; host unit tests (`make -C tests/host`).
- OTA self-check: a pending image is confirmed only after 30 s with config, crypto, radio, AP, web and heap checks passing; otherwise rollback.
- Config v3: `setup_done` (first-run wizard), device `name`.
- docs/TESTPLAN.md.

### Verified
- Config migration v2 → v3 on both boards, passwords and settings kept.
- `espressif/mosquitto` 2.0.20~9 builds and runs on ESP-IDF 6.1.0 with Wi-Fi AP+STA (heap figures in docs/MEASUREMENTS.md).

### Changed
- ESP-IDF 6.1.0 pinned explicitly (`framework-espidf 4.60100.0`).
- Config blob version 2 (stored first-boot password up to 32 characters). Note: this step still reset the config once (before the migration rule existed); from v3 on, versions are migrated.
- Tools: `tools/backup_flash.sh` (verified full-flash backup), `tools/flash.sh` (flash the build output with esptool), `tools/serial_log.py` (timed serial capture with reset).
- Documentation: README (en/ru), architecture, protocol v1 draft (incl. relaying and the MQTT data channel), hardware, measurements.
