# Captive portal

The management access point (`LoRaGW-XXXX`, 10.10.10.0/24) is a captive portal in every role, so phones and laptops open the web UI by themselves after joining.

## How it works

| Mechanism | Implementation |
|-----------|----------------|
| DNS | `src/net/dns_server.c`: every A query is answered with 10.10.10.10, TTL 15 s; other types get an empty NOERROR |
| DHCP | DNS server = 10.10.10.10; option 114 (RFC 8910) = `http://10.10.10.10/captive-portal/api` |
| RFC 8908 API | `GET /captive-portal/api` → `application/captive+json` `{"captive": true, "user-portal-url": "http://10.10.10.10/"}` |
| OS probes | `/generate_204`, `/gen_204` (Android), `/hotspot-detect.html`, `/library/test/success.html` (Apple), `/connecttest.txt`, `/ncsi.txt`, `/redirect` (Windows), `/check_network_status.txt` (NetworkManager), `/canonical.html`, `/success.txt` (Firefox) → `302` to `http://10.10.10.10/` |
| Other hosts / paths | `302` to the portal (`/api/*` → JSON 404) |

The page is a single embedded HTML file (no external resources), so it works without Internet.

Stage 8 (tunnel) adds: "Internet available" answers to probes on a CLIENT when the tunnel is up, a status page when it is down, an optional welcome page, MAC exemptions for ESPHome/Tasmota devices and no DNS hijack for local names.

## Results

| Client | Result | Notes |
|--------|--------|-------|
| Android | not tested yet | RFC 8910 URI must be https per the RFC; Android may ignore an http URI and fall back to the probe |
| Kubuntu (NetworkManager) | not tested yet | |

Test procedure: TESTPLAN A7.
