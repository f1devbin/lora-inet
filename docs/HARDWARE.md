# Hardware

## Supported board

**LILYGO T3 V1.6.1**, also sold as **LoRa32 V2.1_1.6** (PlatformIO board `ttgo-lora32-v21`, Meshtastic target `tlora-v2-1-1_6`).

| Part | Details |
|------|---------|
| SoC | ESP32-PICO-D4 (ESP32 classic, dual core 240 MHz), 4 MB embedded flash, no PSRAM |
| Radio | SX1278 (433 MHz version; SX1276 on 868/915 MHz versions) |
| Display | SSD1306 128×64, I²C address 0x3C |
| USB-UART | CH9102 |
| Other | LiPo charger, microSD slot, LED, RESET button (no user button) |

## Pin map

Cross-checked against the Meshtastic variant `variants/esp32/tlora_v2_1_16/variant.h` and the LilyGO wiki (T3 LoRa32 V1.6.1).

| Function | GPIO |
|----------|------|
| LoRa SCK | 5 |
| LoRa MISO | 19 |
| LoRa MOSI | 27 |
| LoRa CS (NSS) | 18 |
| LoRa RESET | 23 |
| LoRa DIO0 | 26 |
| LoRa DIO1 | 33 (non-TCXO revision) |
| LoRa DIO2 | 32 |
| OLED SDA / SCL | 21 / 22 |
| LED | 25 |
| Battery ADC | 35 (ADC1_CH7, divider ×2) |
| SD CS / MOSI / MISO / SCK | 13 / 15 / 2 / 14 (not used; GPIO2 is a strapping pin — remove the card before flashing) |

Free GPIOs for on-board sensors (planned, stage 7) will be listed here after verification on hardware.

## Revisions: TCXO or not

A TCXO revision of V1.6.1 exists. On it GPIO33 enables the TCXO instead of being DIO1. **This firmware supports the non-TCXO revision only.**

How to tell:

- Silkscreen: `T3_V1.6.1` without `TCXO`.
- If the board ran the Meshtastic target `tlora-v2-1-1_6` (not `...-tcxo`) with a working radio, it is the non-TCXO revision: without the TCXO-enable signal the radio of a TCXO board has no clock and cannot work.

## Radio identification

- `RegVersion` (0x42) must read **0x12**. It is the same for SX1276/77/78, so it confirms SPI wiring and the chip family, not the band.
- The 433 MHz version (SX1278) is identified by the board labelling/antenna; the firmware uses the LF port (`LowFrequencyModeOn`) and accepts 410–525 MHz only.
- The firmware programs all parameters and reads the key registers back; the result is shown on the Diagnostics page (`Configured: yes`).

## Power amplifier notes

- Output is on PA_BOOST. 2–17 dBm normal mode, OCP 100 mA.
- +20 dBm uses `RegPaDac = 0x87` and OCP 140 mA. The SX1278 datasheet limits this mode to 1 % duty cycle (and VSWR ≤ 3:1); the firmware forces a 1 % duty-cycle limit when it is enabled.
- Never transmit without an antenna. The firmware enforces this: no frame is sent until the antenna is confirmed in the settings (`antenna_ok`, config v5; wizard, LoRa page or `antenna yes`).
- Bench tests with boards next to each other: 2 dBm. Measured at ~10 cm: RSSI −32 dBm, SNR 5–8 dB, no CRC errors caused by overload (docs/MEASUREMENTS.md).

## microSD

Slot on the board, own SPI bus (HSPI / `SPI2_HOST`), pins from LilyGO `utilities.h` (T3 V1.6): CS 13, MOSI 15, SCK 14, MISO 2. LoRa is on VSPI (`SPI3_HOST`, 5/19/27/18): the buses do not share pins, no SPI mutex between them is needed. ESP32 classic has only two SPI DMA channels; they are assigned explicitly (LoRa CH1, SD CH2) — with `SPI_DMA_CH_AUTO` for both the second allocation failed and ESP-IDF 6.1 crashed in its error path (`spicommon_dma_chan_free`).

- No card-detect pin: mounted at start, re-mounted after write errors (every 30 s while a survey runs) and when the web UI lists the files.
- FAT32 only (ESP-IDF 6.1 builds FatFs with `FF_FS_EXFAT = 0`). Long file names are enabled. The firmware never formats a card.
- **Strapping pins**: GPIO2 (MISO) must be low/floating to enter the download mode, GPIO15 (MOSI) controls boot messages. A card's pull-ups can prevent flashing over USB. Verified status: see TESTPLAN S8 (to be filled in after testing with a card in both boards). Until then: **remove the card before flashing**.
- Clock: 10 MHz (plenty for logging, tolerant of cheap cards).

## Flash layout

4 MB flash. Partition table **B** (`partitions.csv`, since 0.4.0-stage3 after the migration):

| Partition | Offset | Size | Why this size |
|-----------|--------|------|---------------|
| bootloader + table | 0x1000 / 0x8000 | 36 KB | ESP-IDF fixed |
| `nvs` | 0x9000 | 40 KB (was 24) | config blob + core keys, slot table, recovery data; later Telegram token / chat ids, server static key, per-device names |
| `otadata` | 0x13000 | 8 KB | standard |
| `phy_init` | 0x15000 | 4 KB | standard |
| `survey` | 0x16000 | 40 KB = 1280 records | fills the gap up to 0x20000 that app alignment would waste; 500–1000 records were asked for |
| `ota_0`, `ota_1` | 0x20000, 0x1F0000 | 2 × 1856 KB | image 0.4.0: 1.11 MB (58 %); estimate with bot TLS, tunnel/NAPT, MQTT, statistics ≈ 1.42 MB → 31 % headroom |
| `coredump` | 0x3C0000 | 64 KB | ELF core dump of the last crash, kept until read/erased (analysis of remote boards) |
| `stats` | 0x3D0000 | 192 KB | LittleFS for traffic statistics (stage 3b): ≈ 30 KB per client with copy-on-write and wear headroom → 3–4 clients |

No space is left free. The alternative with 1792 KB slots (26 % headroom) and 256 KB statistics was rejected: missing statistics space can be compensated by compacting buckets, missing firmware space can only be fixed over USB.

**Migration from table A** (`tools/migrate_partitions.sh`): NVS keeps its start at 0x9000, its old 24 KB are not touched; 0xF000–0x12FFF (old otadata and phy) becomes the NVS tail and is erased first — an NVS page with foreign data makes `nvs_flash_init()` fail, after which the firmware erases the whole NVS. The new otadata/phy/survey area and the coredump/stats area are erased, then bootloader, table, otadata and app are written. The survey ring of table A (0x3E0000) is lost: export it before (`tools/survey_dump.py <backup> --layout a`). Done on both bench boards on 2026-10-08: `config show` identical before and after, client re-joined, bulk test unchanged.

`tools/flash.sh` reads the otadata and app offsets from `partitions.csv`.

## Power consumption *(to be measured)*

Relevant for the planned RELAY-ONLY role on battery/solar. The LoRa receiver must stay on to forward frames; Wi-Fi is off in that role. Measured currents will be added to [MEASUREMENTS.md](MEASUREMENTS.md).
