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

### 2026-10-08 — stage 3 transport (bench)

Both boards ~10 cm, 2 dBm, 434.300 MHz, no SD card. `lora bulk <bytes> 1000` = packets of 1000 B (5 fragments), goodput = test payload over the time until every frame is acknowledged. "Loss 20 %" = `lora drop 20` on both boards: 20 % of received frames discarded in software in each direction (so ≈ 36 % of turns lose either the POLL or the answer).

| Firmware | Profile | Condition | Direction | Goodput | Retransmissions | Given up |
|----------|---------|-----------|-----------|---------|-----------------|----------|
| 0.4.0 (v1 header) | FAST | clean | down / up | 13.4 / 14.1 kbit/s | 0 | 0 |
| 0.4.0 (v1) | BALANCED | clean | down | 4.25 kbit/s | 0 | 0 |
| 0.4.0 (v1), before fixes | FAST | loss 20 % | down | 5.0–5.2 kbit/s | 86–96 | 1–7 (packets lost) |
| 0.4.0 (v1), probe + early end of silent turns | FAST | loss 20 % | down / up | 9.9 / 8.8 kbit/s | 27 / 28 | 0 |
| 0.4.0 (v2 header, 223 B payload) | FAST | clean | down / up | 12.7 / 13.3 kbit/s | 1 / 0 | 0 |
| 0.4.0 (v2) | BALANCED | clean | down | 3.9 kbit/s (10 KB) | 2 | 0 |

Duty-cycle limit 1 % (36 s/h): downlink 100 KB with the limit on both boards delivered 69 KB in whole packets, then data stopped at the reserve; the client stayed joined with an idle POLL every 13.2 s (observed > 4 min). Same on the uplink with the limit on the client only: 72 KB, server polled every 15.2 s (the client's interval).

Rescue path (v1): client alone switched to RANGE; uptime 219 s lost the server → search → rescue listen at 280 s → rescue BEACON at 297 s → joined on the server's profile at 302 s (83 s after the loss). Search window since then: max(45 s, 3 × BEACON interval + 5 s).

What changed the numbers under loss: lost turns no longer consume retries; after a silent turn the server sends a bare POLL to learn what arrived instead of resending the whole window (duplicates 57 → 0); a turn without an answer preamble ends after ≈ 70 ms instead of the full answer window (≈ 0.9 s).

### 2026-10-08 — survey mode, first run (bench)

Firmware 0.3.0-survey, both boards on the table (~10 cm), FAST, 2 dBm, no SD card (flash buffer). CLIENT: 26 PINGs in 80 s, 26 answers, ↓ −32 dBm / 5.2 dB, ↑ −32 dBm / 5.2 dB, RTT 43 ms, level 4. Flash export: 78 records, CSV and JSON valid. Free heap with survey + journal + SD driver: 158 KB (min 143 KB).

### 2026-10-08 — firmware 0.2.0-stage2 (pre-release), bench link test

Conditions: both boards (T3 V1.6.1, stock 433 MHz antennas) on one table, antennas ~10 cm apart, indoor, no obstacles; **2 dBm**, 434.300 MHz, CR 4/5, preamble 8, sync 0x37. `lora test <count> <size>` (each PING answered by a PONG of the same size). Losses marked † are single collisions with the other board's own BEACON / keepalive at the start of a test (stage-2 contention, see PROTOCOL.md), not radio errors.

| Profile | Frame | Count | Answered | RTT avg (min–max) | Airtime PING+PONG (calc.) | RSSI / SNR (we hear) | RSSI / SNR (peer hears us) |
|---------|-------|-------|----------|-------------------|---------------------------|----------------------|----------------------------|
| FAST SF7/500 | 32 B | 100 | 100 | 41 ms (41–42) | 35 ms | −32 dBm / 5.3 dB | −32 dBm / 5.1 dB |
| FAST | 128 B | 50 | 50 | 115 ms (114–151) | 107 ms | −32 / 5.0 | −32 / 5.1 |
| FAST | 255 B | 50 | 50 | 206 ms (206–206) | 199 ms | −32 / 5.4 | −32 / 5.2 |
| BALANCED SF8/250 | 32 B | 50 | 49 † | 140 ms (140–141) | 133 ms | −33 / 7.6 | −34 / 7.4 |
| BALANCED | 255 B | 20 | 20 (19 † in one run) | 715 ms (714–716) | 707 ms | −34 / 7.6 | −34 / 7.6 |
| RANGE SF10/125 | 32 B | 20 | 20 | 923 ms (923–923) | 905 ms | −34 / 7.3 | −34 / 7.9 |
| RANGE | 128 B | 5 | 5 | 2480 ms | 2461 ms | −34 / 7.4 | −35 / 7.5 |

Observations:

- **All values above are bench values at ~10 cm.** SNR of only 5 dB (FAST) / 7–8 dB (BALANCED, RANGE) at RSSI −32 dBm is not a real quality figure: at this distance the antennas are in each other's near field and the receiver front end is close to overload, so the demodulator sees a distorted signal. Re-measure at 1–2 m before drawing any conclusion about SNR; real link quality only from the range tests (TESTPLAN L6/L7).
- RTT − airtime = 6–19 ms: 3 ms deliberate PONG turnaround + queue/SPI/task switching. The firmware path is not the bottleneck.
- Measured airtime matches the calculation (RTT tracks 2 × airtime within a few ms on all profiles).
- Ping-pong goodput (both directions, 255 B, FAST): 2 × 255 B per 0.26 s ≈ 15.7 kbit/s of raw frames; stop-and-wait. Application throughput comes with stage 3 (window > 1) and is measured in stage 10.
- Before the quiet-time fix, RANGE 128 B lost 3 of 5 (own BEACON/keepalive of the responder collided with the long exchange). With the fix: 5/5.
- The SERVER board had a stored 1 % duty limit: a long RANGE run used up its 36 s/h budget and 14 PINGs were not transmitted. Reported now as "not sent (duty limit)" instead of loss.
- Idle heap with radio + link tasks: 172 KB (stage 1: 187–201 KB).
- Unrelated LoRa traffic seen in an earlier run (CRC errors / frames without CRC, other users of 434 MHz) is counted and dropped.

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
