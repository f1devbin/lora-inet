# Test plan

Status of each check is recorded in the release notes ([CHANGELOG.md](../CHANGELOG.md)); measurements go to [MEASUREMENTS.md](MEASUREMENTS.md).

**General rule: microSD is optional.** Every stage is checked without a card. A missing, removed or failing card may only change the status ("SD: none"), never break a function.

## Automated (host)

```bash
make -C tests/host        # requires gcc + make
```

| Test | Covers |
|------|--------|
| `test_config_migrate` | config blob decode: migration from **every** previous version (v1, v2) to the current one, round trip of the current version, newer/invalid/truncated blobs |
| `test_lora_params` | airtime, raw bitrate, LDRO, parameter validation against AN1200.13 reference values |
| `test_link` | protocol v2 header roundtrip, SACK, trailer sizes, magic/version/short errors, duty-cycle window |
| `test_transport` | selective repeat (SACK, retries, lost turns refunded, age limit from the first transmission), reassembly, lossy channel 0/10/40 % |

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
| H3 | Factory reset (web and 5 × RESET on USB power) | `Config: defaults`, new generated password, wizard shows the reason and **Restore previous settings**; restore brings back role, radio, passwords |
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
| S3 | Start without a card | log `journal on internal flash`, display `F<n>`, web "No SD card — buffer n/1280" |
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

## Stage 3: transport, polling, JOIN, profile change

Bench, ~10 cm, 2 dBm, FAST unless noted, no SD card. `lora drop <pct>` simulates loss of received frames (until reboot); `tools/bench_bulk.sh <sender> <receiver> [bytes] [packet]` runs `lora bulk` and prints `link show` of both sides.

| # | Check | Expected | Result (0.4.0, v2) |
|---|-------|----------|--------------------|
| T3-1 | Both boards start | CLIENT `joined` within 3 BEACON intervals, SERVER lists slot 1 | ✓ |
| T3-2 | Reboot the CLIENT | re-join with the same slot | ✓ |
| T3-3 | Reboot the SERVER | CLIENT sees a new `boot_id`, re-joins without user action | ✓ |
| T3-4 | JOIN under 20 % loss | `joins … (repeated n)`: a repeated JOIN_REQ is answered without a session reset | ✓ |
| T3-5 | `lora bulk 20000 1000`, both directions | given up 0, receiver `test rx 20000 B` | ✓ 12.7 / 13.3 kbit/s |
| T3-6 | Same with `lora drop 20` on both | 20/20 packets, given up 0, evicted 0, timeout 0 | ✓ 9.9 / 8.8 kbit/s |
| T3-7 | Server `radio profile balanced`, then `fast`, client joined | client follows at the agreed time, no re-join; bulk works on BALANCED | ✓ (3.9 kbit/s on BALANCED) |
| T3-8 | Client alone on another profile | lost → search (3 BEACON intervals) → rescue listen → rescue BEACON → joined | ✓ (v1) |
| T3-9 | Duty limit 1 % on **both**, `lora bulk 100000 1000` downlink | data stops at the reserve with whole packets only, client stays joined ≥ 5 min, idle POLL ≈ 13 s, no reassembly timeout | ✓ 69 KB, then idle |
| T3-10 | Duty limit 1 % on the **client** only, uplink 100 KB | server polls at the client's interval (≈ 15 s), whole packets only, client online | ✓ 72 KB, then idle |
| T3-11 | Duty limit back to off | normal polling within one interval | ✓ |
| T3-12 | Frame of another `net_id` (other network key, stage 4) | dropped, `rx_other_net` grows, no neighbour | stage 4 |
| T3-13 | v1 board next to a v2 board | `rx_version` grows, nothing joins | not run |
| T3-14 | Long run: 1 h idle joined | no re-join, offline 0 | not run |

## Power failures (settings must survive)

| # | Check | Expected |
|---|-------|----------|
| B1 | Battery run-down: board on a battery (no USB) until it switches off, 3 times in a row, survey on | settings unchanged after recharging; boot log shows `power-on with low battery … not counted` during the run-down |
| B2 | 5 × RESET with a battery below 3.7 V and no USB | no recovery mode, no factory reset |
| B3 | 5 × RESET on USB power | factory reset with backup; wizard offers restore; restore works |
| B4 | Unreadable NVS (test: write garbage over the NVS partition with esptool) | boot log `NVS partition unreadable … raw copy kept`; System page banner; flash journal off; `esptool read-flash 0x16000 0xA000` equals the garbage written; discard re-enables the journal |
| B5 | Power cut during a settings save (unplug right after Apply, 10 times) | settings either old or new, never defaults |

## Web access rules

Automated: `LORA_WEB_PASS=… tools/web_security_test.py <host> --other-ip <second local address> [--long]` (the password is read from the environment and never printed).

| # | Check | Expected | Result |
|---|-------|----------|--------|
| W1 | `/api/status` without login; any JSON answer | 401; `"api":1` and `X-API-Version: 1` | ✓ |
| W2 | `/api/setup` on a configured device (logged in / not) | 403 / 401; the System page has no "run setup again" | ✓ |
| W3 | Numbers: `sf` 263 and 7.5, `power_dbm` 20 and 1, `sf` with profile FAST, `freq_hz` 10¹², `duty_limit` 3, `ap_channel` 14 and "6", `ap_max_conn` −1, `timeout_s` 5, link test size 32, survey interval 0 | 400 naming the field and its range; preset values equal to the profile accepted | ✓ |
| W4 | WebSocket: upgrade with a session; status push; logout | 101; a status frame within 5 s; the server closes the socket, nothing more is sent | ✓ |
| W5 | WebSocket upgrade without a session | 401 before the handshake (no 101) | ✓ |
| W6 | 5 wrong passwords from one address, then the right one from the same address | 403 × 5, then 429 with `Retry-After` ≈ 30 s | ✓ |
| W7 | During that lockout: login from another address | works | ✓ |
| W8 | Second lockout of the same address (`--long`) | ≈ 60 s; after the pause the right password works and clears the counter | ✓ |

Found while testing W4: in ESP-IDF 6 the URI handler is not called for the WebSocket handshake, so the status push had never reached the browser since stage 1 (the UI fell back to polling every 3 s). Fixed with the post-handshake callback.

## Protocol versions

| # | Check | Expected |
|---|-------|----------|
| V1 | SERVER `test_proto_v3` (v2..v3), CLIENT normal (v2) — "server updated first" | JOIN works, session `proto v2` on both; bulk test as before |
| V2 | SERVER normal (v2), CLIENT `test_proto_v3` | JOIN works with v2 |
| V3 | SERVER normal (v2), CLIENT `test_proto_v3only` | no JOIN; both show the mismatch within one BEACON interval: web banner, OLED `PROTO heard v3!=v2` / `v2!=v3`, `link show`; nothing silent |
| V4 | Back to normal firmware on both | JOIN within 3 BEACON intervals, banner gone after 10 min (or at once after JOIN on the client) |

## Core dump

| # | Check | Expected |
|---|-------|----------|
| D1 | `debug crash confirm` (USB console) | panic, `Core dump has been saved to flash`, reboot; boot log `core dump of an earlier crash stored` | 
| D2 | `coredump`, web System page, `/api/status` → `coredump` | present, size; System page shows download / erase |
| D3 | Download `GET /api/system/coredump`, decode with the archived ELF of that build | backtrace ends in `console.c` (the test crash) |
| D4 | Erase | `present:false`; next boot without the message |

## Stage 4: encryption (planned checks)

| # | Check | Expected |
|---|-------|----------|
| C1 | CCM nonce: reboot the CLIENT during traffic | the server accepts only a new JOIN (new keys); old-session frames are rejected; `ctr` never repeats under one key (log check) |
| C2 | Reboot the SERVER during traffic | client re-joins, new keys |
| C3 | Replay a recorded frame | rejected by the replay window |
| C4 | Client with the server fingerprint set, server with another static key (e.g. after factory reset) | JOIN refused, clear error on the client |
| C5 | No fingerprint set on the client | JOIN works, web UI shows "server not verified" |
| C6 | Wrong network key on one board | no JOIN, `rx_other_net` grows |
| C7 | Network key and passwords never in logs / config export | grep of the boot log and export |

## Stage 12: relay (planned checks)

Frame with a wrong hop tag is not forwarded; Meshtastic packets on air are ignored; duplicates are not multiplied; the forwarding budget is respected; "favourites only" passes nothing else; public mode only with its own limit and lowest priority.

## Partition table B (before stage 6)

| # | Check | Expected |
|---|-------|----------|
| P1 | Before: full flash backup (mode 600), survey export, `config show` saved | files present ✓ (CE18 316, CC20 328 records) |
| P2 | `tools/migrate_partitions.sh` | `config show` identical, role/passwords/radio unchanged, client re-joins ✓ both boards |
| P3 | Survey without a card after the change | buffer shows n/1280 ✓ (boot log `flash ring: 0/1280`) |
| P4 | coredump partition | `esp_core_dump` finds the partition at boot without errors ✓; a forced crash leaves a readable dump (not run yet) |

## Self-check after OTA (rollback)

`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE` is on. A new image boots as *pending verify* and is confirmed only if, after 30 s of uptime, all items pass: config loaded, crypto self-test, radio present and configured, management AP started, web server started, free heap ≥ 40 KB. Otherwise the image is marked invalid and the previous one boots. Images flashed over USB are not pending (no previous image), so the check only logs there.

Later stages extend the self-check (e.g. a CLIENT must reach its server over LoRa within a time limit before confirming).
