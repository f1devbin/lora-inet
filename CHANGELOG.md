# Changelog

All notable changes are documented here. The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), versions follow [Semantic Versioning](https://semver.org/).

## [Unreleased]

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
