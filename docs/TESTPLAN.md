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

## Self-check after OTA (rollback)

`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE` is on. A new image boots as *pending verify* and is confirmed only if, after 30 s of uptime, all items pass: config loaded, crypto self-test, radio present and configured, management AP started, web server started, free heap ≥ 40 KB. Otherwise the image is marked invalid and the previous one boots. Images flashed over USB are not pending (no previous image), so the check only logs there.

Later stages extend the self-check (e.g. a CLIENT must reach its server over LoRa within a time limit before confirming).
