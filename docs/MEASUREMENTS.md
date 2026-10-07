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
