# LoRa Internet Gateway

[Русская версия](README.ru.md)

Firmware for **LILYGO T3 V1.6.1 / LoRa32 V2.1_1.6** boards (ESP32 + SX1278, 433 MHz) that links a place without Internet (e.g. a summer house) to home over LoRa. Two services share one radio link:

- **Data channel MQTT ↔ LoRa** — sensors and switches at the remote site appear in Home Assistant at home. Works over long range on slow profiles.
- **IP tunnel** — real (slow) Internet for phones and laptops at the remote site.

```
remote site:  sensors / phone ── Wi-Fi ── [CLIENT board] ~~~ LoRa 433 MHz ~~~ [SERVER board] ── Wi-Fi ── router ── Internet
                                                          (optional relays)                     └── MQTT broker ── Home Assistant
```

One firmware; the role (SERVER, CLIENT, later RELAY) and the services are chosen in the web UI. No Linux host is needed.

> **Status: experimental.** Stage 1 (hardware bring-up, configuration, web UI) is in progress. There is no LoRa link yet. See [Roadmap](#roadmap).

## What to expect

LoRa is slow and half-duplex. **Calculated** airtime of one frame (SX1278, CR 4/5, preamble 8, explicit header, CRC on):

| Profile  | SF / BW      | Raw LoRa bitrate | 255 B frame | 40 B frame |
|----------|--------------|------------------|-------------|------------|
| FAST     | 7 / 500 kHz  | 21.9 kbit/s      | 100 ms      | 21 ms      |
| BALANCED | 8 / 250 kHz  | 6.25 kbit/s      | 354 ms      | 77 ms      |
| RANGE    | 10 / 125 kHz | 0.98 kbit/s      | 2.30 s      | 0.53 s     |

Design targets (**not measured yet**; results will go to [docs/MEASUREMENTS.md](docs/MEASUREMENTS.md)):

| | Direct | Via 1 relay | Via 2 relays |
|---|---|---|---|
| Tunnel throughput, FAST | 8–12 kbit/s | ≤ 4–6 kbit/s (≤ ½) | ≤ 2.5–4 kbit/s (≤ ⅓) |
| Ping, FAST, idle | 150–250 ms | ×2 | ×3 |
| Sensor value / command, RANGE | ≈ 1–3 s | ×2 | ×3 |

Relays work on the same frequency, so every hop sends each frame again: airtime per frame is multiplied by (hops + 1). The fractions above are upper bounds; hidden nodes, turnaround times and duty-cycle limits make real numbers lower.

The tunnel is good enough for messengers (text), e-mail, SSH and light text pages; not for images, video or calls. The data channel is the robust part: a temperature value costs a few bytes on air.

## Hardware

| Item  | Value |
|-------|-------|
| Board | LILYGO T3 V1.6.1 (a.k.a. LoRa32 V2.1_1.6), **without TCXO** |
| MCU   | ESP32-PICO-D4, 4 MB flash, no PSRAM |
| Radio | SX1278, 433 MHz band (410–525 MHz) |
| Display | SSD1306 128×64, I²C |

Pin map, revisions and how to check your board: [docs/HARDWARE.md](docs/HARDWARE.md).

## Quick start

Requirements: Python 3, [PlatformIO Core](https://platformio.org/install/cli), a USB data cable.

```bash
git clone <this repository> lora-inet && cd lora-inet
python3 -m venv venv && ./venv/bin/pip install platformio esptool

# Optional but recommended: back up the current firmware (e.g. Meshtastic) first
./tools/backup_flash.sh /dev/serial/by-id/usb-1a86_USB_Single_Serial_XXXXXXXXXX-if00 board-a

# Build and flash
./venv/bin/pio run
./venv/bin/esptool --port <port> erase-flash          # first time only: removes old NVS data
./venv/bin/pio run -t upload --upload-port <port>
./venv/bin/pio device monitor -p <port>

# Alternative without PlatformIO at flash time (uses the build output):
#   ESPTOOL=./venv/bin/esptool tools/flash.sh <port> --erase
#   ./venv/bin/python tools/serial_log.py <port> 15 --reset
```

First configuration:

1. The display shows the generated password (inverted line at the bottom, below `Password:`). No display (or a broken one)? Use USB: `pass show` in a serial terminal (115200 baud), or set your own passwords with `./venv/bin/python tools/set_password.py <port> --ap`.
2. Join Wi-Fi `LoRaGW-XXXX` (XXXX = last 4 hex digits of the MAC) with that password.
3. Open `http://10.218.253.1/` (a fresh device is a CLIENT without a slot), log in with the same password.
4. **Wi-Fi** page: choose the role. For SERVER enter the router SSID/password. Save and reboot.
5. **Security** page: change the web password; generate a network key on one board and copy it to the others.
6. **LoRa** page: pick a profile. All boards must use the same settings.

Default addresses: SERVER `http://10.218.254.1/`, unregistered CLIENT `http://10.218.253.1/`, registered CLIENT N `http://10.218.N.1/`.

The generated password is created once (first start or factory reset) and stored in NVS; reboots and firmware updates do not change it (settings are migrated between firmware versions, never reset). Passwords you set (web UI or USB) are stored permanently. For your own builds you can replace the random first-boot password with a fixed one in `src/config_local.h` (template `src/config_local.example.h`) or `platformio_override.ini` — both are git-ignored. It applies when a device starts with empty config (install with `--erase`, or after a factory reset).

Factory reset without the web UI: press **RESET 5 times**, each time within 10 s after the board starts. Note: flashing and opening a serial monitor also reset the board; five such resets in quick succession trigger the factory reset too.

## Scenario: summer house ↔ home with Home Assistant *(planned, stages 5–7)*

Home: SERVER board in Wi-Fi range of the router, connected to the existing MQTT broker (e.g. Mosquitto used by Home Assistant). Summer house: CLIENT board with a built-in MQTT broker; ESPHome/Tasmota devices connect to it over the CLIENT's Wi-Fi.

Planned configuration (web UI, MQTT page):

```text
SERVER  broker: mqtt://<broker-host>:1883, user/password, base topic "lorabridge",
        Home Assistant discovery: on
CLIENT  local broker: on (10.218.N.1:1883)
        remote -> home:  dacha/+/temperature, dacha/water/leak, tele/boiler/STATE
        home -> remote:  cmnd/boiler/POWER
        deadband: 0.2 for temperatures, min interval 10 s, heartbeat 15 min
```

Resulting topics on the home broker (`<id>` = CLIENT device ID):

| Topic | Content |
|-------|---------|
| `lorabridge/<id>/availability` | `online` / `offline` by LoRa link state (retained) |
| `lorabridge/<id>/rssi`, `/snr`, `/last_seen`, `/battery` | link metrics |
| `lorabridge/<id>/dacha/kitchen/temperature` | forwarded sensor value |
| `lorabridge/<id>/set/cmnd/boiler/POWER` | publish `OFF` here to switch the boiler at the remote site |
| `lorabridge/<id>/result/cmnd/boiler/POWER` | `delivered` / `failed` — whether the command reached the CLIENT |

Commands have the highest priority on air and are acknowledged over LoRa. Values are sent on change only; if the link is down the CLIENT keeps the last value per topic and sends it when the link returns.

## Web UI

Pages: Dashboard, Wi-Fi, LoRa, Network, Security, Diagnostics, System (later: MQTT, Neighbours). English and Russian. High-contrast dark theme, large fonts, works on phones. Live status over WebSocket.

Screenshots will be added after hardware testing of stage 1.

## Legal: 433 MHz

You are responsible for complying with the radio regulations of your country. The defaults are conservative: 434.300 MHz (a 500 kHz channel fits inside 433.05–434.79 MHz), 10 dBm. Frequency, power (2–17 dBm, optional +20 dBm) and the duty-cycle limit (off / 10 % / 1 %) are configurable; the UI warns when settings leave the 433.05–434.79 MHz band or exceed 10 dBm. In many European countries this band allows 10 mW e.r.p. with a duty-cycle limit.

The +20 dBm mode of the SX1278 is limited to 1 % duty cycle by its datasheet; the firmware enforces that limit when the mode is enabled.

## Limitations

- Experimental firmware, stage 1: no LoRa link, no data channel, no tunnel yet.
- Half-duplex radio: uplink and downlink share airtime; ping grows under load. Each relay hop cuts throughput further (see above).
- First HTTPS connection to a new host takes several seconds (TLS handshake is 3–6 KB).
- Phones generate background traffic; the CLIENT will mark its Wi-Fi as metered.
- Config and keys are stored in NVS without flash encryption: physical access to the board means access to the secrets.
- Build: the ESP-IDF port of Mosquitto (planned for the CLIENT's local broker) is compiled with `-Wno-error`, because the upstream source redefines `_GNU_SOURCE` and fails under ESP-IDF's warnings-as-errors. Only that component is affected; our code keeps `-Werror`. See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md#mqtt-components-planned).

## Roadmap

Proposed order (data channel before the IP tunnel: simpler and immediately useful; OTA before boards are installed remotely).

| # | Stage | Status |
|---|-------|--------|
| 1 | Hardware, NVS config, role, failsafe AP, web UI, OLED, factory reset | **in progress** |
| 2 | LoRa link: PING/PONG, RSSI/SNR/RTT/loss, neighbour list | planned |
| 3 | Reliable transport: priority queues, seq, selective ACK, window, fragmentation | planned |
| 4 | Encryption (AES-128-GCM, HKDF session keys), JOIN, client allowlist | planned |
| 5 | Data channel, SERVER side: MQTT client, availability and link metrics, HA discovery | planned |
| 6 | OTA firmware update | planned |
| 7 | Data channel, CLIENT side: local broker, topic whitelists and ids, deadband, commands with ACK, on-board sensors (I²C/GPIO) | planned |
| 8 | CLIENT access point DHCP/DNS + IP tunnel (ICMP, then NAPT) | planned |
| 9 | DNS cache, UDP, TCP, HTTP, HTTPS; connectivity-check handling | planned |
| 10 | Built-in speed test, diagnostics | planned |
| 11 | AUTO radio profile | planned |
| 12 | Relays (favorites, hop limit) and RELAY-ONLY low-power role | planned |

## Documentation

- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) — services, layers, tasks, RAM budget
- [docs/PROTOCOL.md](docs/PROTOCOL.md) — over-the-air frame format, relaying, data channel
- [docs/HARDWARE.md](docs/HARDWARE.md) — board, pins, revisions
- [docs/MEASUREMENTS.md](docs/MEASUREMENTS.md) — measured results
- [docs/TESTPLAN.md](docs/TESTPLAN.md) — host tests, config migration rules, OTA rollback checks
- [CHANGELOG.md](CHANGELOG.md)

## FAQ / troubleshooting

**The display shows nothing.** Check the serial log (115200 baud). The firmware keeps running without a display.

**`LoRa: NOT FOUND` / `RegVersion 0x00` or `0xFF`.** SPI does not answer: wrong board revision or a damaged module. See [docs/HARDWARE.md](docs/HARDWARE.md).

**The display is broken / missing, where is the password?** Over USB. Serial console (115200 baud) commands: `help`, `pass show`, `pass set <new>` (web UI), `appass set <new>` (Wi-Fi AP, after reboot), `id`, `reboot`. Or the script: `./venv/bin/python tools/set_password.py /dev/serial/by-id/<port> --ap` (asks for the new password, sets web UI and AP, reboots). USB access is treated like the display: physical access to the board.

**I forgot the web password.** Factory reset (RESET 5×). A new password is generated and shown on the display.

**Upload fails.** Remove the microSD card: its MISO line is GPIO2, a strapping pin.

**Why not just Meshtastic?** Meshtastic carries short text messages. This project carries MQTT values with acknowledged commands and an IP tunnel, between a fixed home and remote site.

## License

[MIT](LICENSE). All code in this repository is original; third-party material is listed in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md#third-party-material).
