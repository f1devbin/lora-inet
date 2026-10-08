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

## Power consumption *(to be measured)*

Relevant for the planned RELAY-ONLY role on battery/solar. The LoRa receiver must stay on to forward frames; Wi-Fi is off in that role. Measured currents will be added to [MEASUREMENTS.md](MEASUREMENTS.md).
