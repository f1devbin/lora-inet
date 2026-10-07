# Measurements

Each entry: date, firmware version, profile (SF/BW/CR, frequency, power), conditions (distance, antennas, indoor/outdoor), and results (RSSI, SNR, RTT, loss, throughput, current). Calculated values are marked as such.

## Calculated reference (not measured)

SX1278, CR 4/5, preamble 8, explicit header, CRC on.

| Profile | SF / BW | Raw bitrate | Airtime 255 B | Airtime 40 B |
|---------|---------|-------------|---------------|--------------|
| FAST | 7 / 500 kHz | 21 875 bit/s | 99.9 ms | 20.5 ms |
| BALANCED | 8 / 250 kHz | 6 250 bit/s | 353.5 ms | 77.1 ms |
| RANGE | 10 / 125 kHz | 976 bit/s | 2 295.8 ms | 534.5 ms |

Relays on the same frequency multiply airtime per delivered frame by (hops + 1): upper bound ½ of direct throughput with 1 relay, ⅓ with 2.

## Results

No radio measurements yet. Stage 1 has no radio link; the first entries come with stage 2 (PING/PONG, RSSI/SNR/RTT/loss).

### 2026-10-07 — firmware 0.1.0-stage1, idle heap

ESP-IDF 6.1.0, CLIENT role (Wi-Fi AP only), web server and serial console running, no web clients: free heap **201 KB**, largest block 110 KB. Firmware image 911 KB (slot 1.9 MB).

### 2026-10-07 — Mosquitto broker on ESP-IDF 6.1.0

Scratch firmware (not part of the product), board T3 V1.6.1, `espressif/mosquitto` 2.0.20~9 + `espressif/mqtt` 1.1.0, Wi-Fi AP+STA started (STA not connected), broker on 0.0.0.0:1883. Clients are esp-mqtt instances on the same board connecting over loopback, so their numbers include the client side too.

| Step | Free heap | Δ |
|------|-----------|---|
| boot, before Wi-Fi | 271 440 B | |
| Wi-Fi AP+STA + lwIP up | 217 744 B | −53.7 KB |
| broker running (6 KB task stack included) | 208 508 B | −9.2 KB |
| + 1 loopback client connected | 196 632 B | −11.9 KB |
| + 2nd loopback client | 185 644 B | −11.0 KB |
| 50 retained publishes to one topic | 183 344 B | −2.3 KB |

The esp-mqtt client itself costs ≈ 6–7 KB (task stack + buffers), so the broker side is ≈ 5 KB per connected client. Minimum free heap during the test: 179 640 B. All 50 messages reached `handle_message_cb`. Largest free block stayed at 110 KB.
