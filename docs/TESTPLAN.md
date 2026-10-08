# Test plan

Status of each check is recorded in the release notes ([CHANGELOG.md](../CHANGELOG.md)); measurements go to [MEASUREMENTS.md](MEASUREMENTS.md).

## Automated (host)

```bash
make -C tests/host        # requires gcc + make
```

| Test | Covers |
|------|--------|
| `test_config_migrate` | config blob decode: migration from **every** previous version (v1, v2) to the current one, round trip of the current version, newer/invalid/truncated blobs |
| `test_lora_params` | airtime, raw bitrate, LDRO, parameter validation against AN1200.13 reference values |

## Config migration rules

Losing the configuration on a remote board means losing the board (network key, role, frequency). Therefore:

1. The config blob in NVS carries a header with magic, **version** and size (`src/app/config_migrate.h`).
2. Every layout change adds a frozen copy of the old layout to `src/app/config_layouts.h`, bumps `CFG_VERSION_CURRENT` and adds `migrate_vN_to_vN+1()`. Migrations run as a chain (v1 → v2 → v3 → …). A static assert breaks the build if `app_config_t` changes without a new version.
3. Before writing a migrated config the old blob is kept as `blob_prev`. If an older firmware (after an OTA rollback) finds a blob newer than it understands, it uses `blob_prev`.
4. Independently of the blob, critical fields are stored as individual NVS keys in namespace `core` (role, slot, radio parameters, duty limit, network key, web password hash/salt, AP SSID/password, uplink SSID/password). If the blob cannot be decoded or migrated, the device starts with defaults **plus** these keys, so it stays reachable.
5. Every new version adds a test vector for the previous version to `tests/host/test_config_migrate.c`.

## On hardware, per release

| # | Check | Expected |
|---|-------|----------|
| H1 | Flash over the previous release **without** erase | log `config migrated vN -> vM` once, then `Config: loaded`; role, radio, key, passwords unchanged (`id` command, web login) |
| H2 | Corrupt blob (test build writes garbage to `cfg/blob`) | log `salvaged role, radio, network key, passwords, Wi-Fi`; device reachable with the old passwords |
| H3 | Factory reset (web and 5 × RESET) | `Config: defaults`, new generated password, wizard shown |
| H4 | OTA update to a good image | after 30 s `new firmware confirmed`, stays on the new slot after reboot |
| H5 | OTA update to an image that fails the self-check (test build with a forced failure) | `self-check failed, rolling back`, previous slot boots, config still readable (via `blob_prev` / core keys) |
| H6 | OTA update to an image that crashes during start-up | bootloader returns to the previous slot (image never confirmed) |
| H7 | Radio / Wi-Fi / web start-up | self-check items all OK in the boot log |
| H9 | Migration v5 → v6 | survey off, interval 3 s |
| H8 | Migration v4 → v5 | `antenna_ok` = no (TX off) until confirmed; ping/beacon intervals 10 / 30 s |

## Access protection

| # | Check | Expected |
|---|-------|----------|
| A1 | Change role CLIENT → SERVER in the web UI, do **not** confirm (or stay disconnected) | banner/OLED countdown; after the timeout log `ROLLBACK to last known good settings`, reboot, role CLIENT again, web at 10.10.10.10 with the old password |
| A2 | Change role and confirm from the new session | `config show` → `changes confirmed`; banner gone |
| A3 | Change the AP password, connect with the new one, confirm | works; repeat without confirming → old password back after the timeout |
| A4 | Router: wrong password / wrong SSID via "Test and save" or the wizard | error `wrong password` / `network not found`, `config show` uplink unchanged |
| A5 | 3 quick resets (`tools/quick_reset.py <port> 3`) | log `RECOVERY MODE`, OLED `RECOVERY m:ss` + password, `ap show` → `RECOVERY password active`; web login with the recovery password; after 10 min normal boot, config unchanged |
| A6 | USB only (display disconnected): `role show`, `role set client`, `ap show`, `appass show`, `config show`, `config rollback`, `factory-reset` | each answers `OK …`/`ERROR …`; no password in `config show` or the boot log; `factory-reset` without `confirm` only asks |
| A7 | Captive portal on Android and Kubuntu: join the AP | sign-in page opens by itself → results in [CAPTIVE.md](CAPTIVE.md) |
| A8 | Wizard on a fresh device (after factory reset) | wizard shown instead of the pages; after apply + confirm `setup done` |

## Stage 2: LoRa link

Every measurement records its **conditions**: distance, power, obstacles / line of sight, antennas, profile, frame size, firmware version. Results go to [MEASUREMENTS.md](MEASUREMENTS.md) with the same columns.

| # | Check | Distance | Power | Obstacles | Expected |
|---|-------|----------|-------|-----------|----------|
| L1 | Antenna gate: fresh config / migration, no confirmation | any | any | — | log `TX DISABLED`, OLED `TX OFF: antenna?`, red banner; `radio show` tx 0 frames; RX still works (`neigh` lists the peer if it transmits) |
| L2 | Confirm antenna (wizard / LoRa page / `antenna yes`) | bench ~10 cm | 2 dBm | none | BEACONs start; both boards list each other in `neigh` within 30 s; SERVER keepalive PINGs every 10 s, loss 0 % |
| L3 | `lora test 50 32` and `lora test 20 255`, each profile, from both sides | bench ~10 cm | 2 dBm | none | loss ≤ 1 frame per test (stage-2 contention), RTT ≈ 2 × airtime + 6–15 ms, RSSI ≈ −30…−40 dBm, no CRC errors |
| L4 | Duty limit 1 %: long RANGE test until the budget is used | bench | 2 dBm | none | `dropped: duty` grows, test reports "not sent (duty limit)", nothing transmitted beyond 36 s/h |
| L5 | Different sync word on one board | bench | 2 dBm | none | no neighbour; `rx_foreign` stays 0 (the radio filters by sync word) |
| L6 | Range, line of sight | 100 m, 500 m, 1 km … until loss > 20 % | 10 dBm (EU limit) | line of sight, both antennas vertical, ~1.5 m above ground | per profile: RSSI, SNR, loss, RTT |
| L7 | Range, real site (home ↔ remote site) | site distance | 10 dBm, then 17 dBm if needed and legal | buildings / trees as on site | per profile: loss < 5 % for the chosen profile |
| L8 | Web UI: Dashboard link card, Neighbours (favorite on/off), Diagnostics link test | bench | 2 dBm | none | values match `neigh` / `radio show` |

Bench numbers (L3) check the implementation, not the radio range: at 10 cm the link budget is enormous and losses come only from collisions or bugs.

## Coverage survey

| # | Check | Expected |
|---|-------|----------|
| S1 | Display readability: indoor, in direct sunlight, at arm's length (CLIENT survey screen, SERVER client list) | big values readable; note what is not |
| S2 | Battery operation: CLIENT on a charged 18650 / LiPo, survey on for 1 h | no reboot; battery % falls plausibly; note the runtime estimate |
| S3 | Start without a card | log `journal on internal flash`, display `F<n>`, web "No SD card — buffer n/4096" |
| S4 | Start with a FAT32 card | file `survey/survey_*.csv` created, display `SD`, web shows the file name |
| S5 | Remove the card while the survey runs | no crash; switch to the flash buffer with a warning; the CSV on the card is readable on a PC up to the last sync (≤ 5 s missing) |
| S6 | Insert the card again | within 30 s a new session file on the card |
| S7 | Full card (fill it with a dummy file, < 1 MB free) | flash buffer + "SD card error or full" warning, survey continues |
| S8 | Flash over USB **with a card inserted**, and cold start (power off/on) with the card, on both boards | record whether flashing and booting work; if not, README/HARDWARE say "remove the card for flashing" |
| S9 | Power cut during the survey (unplug) | SD: last ≤ 5 s missing, file readable; flash: ≤ 16 records / 30 s missing, export works |
| S10 | Export: web CSV/JSON of the flash buffer, SD file download, delete | JSON parses, CSV opens in a spreadsheet, notes with special characters are cleaned |
| S11 | Clock: open the web UI on the phone | `time` record in the journal; earlier rows of the session get absolute times in the export and the map |
| S12 | Map: walk with a GPX logger, `tools/coverage_map.py` with the SD file and the track | points on the walked path, colours plausible, NO LINK points where the display said so; `python3 tests/tools/test_coverage_map.py` passes |
| S13 | Board with a broken display (CE18 as CLIENT) | LED patterns 1/2/3 flashes follow the level |
| S14 | Duty limit 1 % on a slow profile | display `DUTY LIMIT: skip`, `skip` rows in the journal |

## Self-check after OTA (rollback)

`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE` is on. A new image boots as *pending verify* and is confirmed only if, after 30 s of uptime, all items pass: config loaded, crypto self-test, radio present and configured, management AP started, web server started, free heap ≥ 40 KB. Otherwise the image is marked invalid and the previous one boots. Images flashed over USB are not pending (no previous image), so the check only logs there.

Later stages extend the self-check (e.g. a CLIENT must reach its server over LoRa within a time limit before confirming).
