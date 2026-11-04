#include "console.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app/config.h"
#include "crypto/hash.h"
#include "app/coredump.h"
#include "app/recovery.h"
#include "app/safe_apply.h"
#include "app/version.h"
#include "driver/uart.h"
#include "app/survey.h"
#include "app/survey_log.h"
#include "hw/sdcard.h"
#include "link/link.h"
#include "link/mac.h"
#include "radio/radio_ctl.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "net/net_plan.h"
#include "net/wifi_mgr.h"
#include "web/web.h"

static const char *TAG = "console";

#define CONSOLE_UART      UART_NUM_0
#define CONSOLE_LINE_MAX  100

static const char *role_name(uint8_t r)
{
    return r == ROLE_SERVER ? "SERVER" : "CLIENT";
}

static bool printable(const char *s)
{
    for (; *s; s++) {
        if (*s < 0x20 || *s > 0x7E) {
            return false;
        }
    }
    return true;
}

static void reboot_soon(void)
{
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
}

// Network key over USB (USB access = physical access, like 'pass show'). Used by
// tools/netkey_copy.py to copy the key between boards without showing it.
static void key_fp(const uint8_t *k, char out[9])
{
    uint8_t h[CRYPTO_SHA256_LEN] = { 0 };
    crypto_sha256(k, CFG_NETKEY_LEN, h);
    snprintf(out, 9, "%02X%02X%02X%02X", h[0], h[1], h[2], h[3]);
}

static void cmd_netkey(const char *arg)
{
    app_config_t c;
    config_get(&c);
    char fp[9];
    if (strcmp(arg, "show") == 0) {
        if (!c.net_key_set) {
            printf("\nOK network key not set\n");
        } else {
            key_fp(c.net_key, fp);
            printf("\nOK network key set, fingerprint %s\n", fp);
        }
    } else if (strcmp(arg, "export confirm") == 0) {
        if (!c.net_key_set) {
            printf("\nERROR network key not set\n");
        } else {
            printf("\nOK netkey ");
            for (int i = 0; i < CFG_NETKEY_LEN; i++) {
                printf("%02X", c.net_key[i]);
            }
            printf("\n");
        }
    } else if (strncmp(arg, "set ", 4) == 0) {
        const char *hex = arg + 4;
        uint8_t k[CFG_NETKEY_LEN];
        bool ok = strlen(hex) == CFG_NETKEY_LEN * 2;
        for (int i = 0; ok && i < CFG_NETKEY_LEN; i++) {
            unsigned v;
            ok = sscanf(hex + 2 * i, "%2x", &v) == 1;
            k[i] = (uint8_t)v;
        }
        if (!ok) {
            printf("\nERROR key must be 64 hex characters\n");
        } else {
            memcpy(c.net_key, k, sizeof(k));
            c.net_key_set = true;
            esp_err_t err = config_update(&c);
            key_fp(k, fp);
            memset(k, 0, sizeof(k));
            if (err == ESP_OK) {
                printf("\nOK network key set, fingerprint %s\n", fp);
            } else {
                printf("\nERROR %s\n", esp_err_to_name(err));
            }
        }
    } else {
        printf("\nERROR use: netkey show | netkey export confirm | netkey set <64 hex>\n");
    }
    memset(&c, 0, sizeof(c));
}

static void cmd_pass_show(void)
{
    app_config_t c;
    config_get(&c);
    bool web_default = c.web_pass_is_default;
    bool ap_default = c.default_pass[0] && strcmp(c.ap_pass, c.default_pass) == 0;
    if (c.default_pass[0] && (web_default || ap_default)) {
        printf("\nOK generated password: %s (used by: %s%s%s)\n", c.default_pass,
               web_default ? "web UI" : "", web_default && ap_default ? ", " : "",
               ap_default ? "Wi-Fi AP" : "");
    } else {
        printf("\nERROR the generated password is no longer in use; set a new one with 'pass set <new>'\n");
    }
    memset(&c, 0, sizeof(c));
}

static void cmd_pass_set(const char *pw)
{
    size_t n = strlen(pw);
    if (n < CFG_PASS_MIN || n > CFG_PASS_MAX || !printable(pw)) {
        printf("\nERROR web password must be 8..64 printable ASCII characters\n");
        return;
    }
    if (config_set_web_password(pw) != ESP_OK) {
        printf("\nERROR saving the password failed\n");
        return;
    }
    web_logout_all();
    ESP_LOGW(TAG, "web password changed from the serial console");
    printf("\nOK web password changed (all web sessions logged out)\n");
}

static void cmd_appass_show(void)
{
    if (recovery_active()) {
        printf("\nOK recovery mode: AP password %s (%lu s left)\n", recovery_password(),
               (unsigned long)recovery_remaining_s());
        return;
    }
    app_config_t c;
    config_get(&c);
    printf("\nOK AP %s password %s\n", c.ap_ssid, c.ap_pass);
    memset(&c, 0, sizeof(c));
}

static void cmd_appass_set(const char *pw)
{
    size_t n = strlen(pw);
    if (n < CFG_PASS_MIN || n > 63 || !printable(pw)) {
        printf("\nERROR AP password must be 8..63 printable ASCII characters\n");
        return;
    }
    app_config_t c;
    config_get(&c);
    strlcpy(c.ap_pass, pw, sizeof(c.ap_pass));
    esp_err_t err = config_update(&c);
    memset(&c, 0, sizeof(c));
    if (err != ESP_OK) {
        printf("\nERROR saving the AP password failed\n");
        return;
    }
    ESP_LOGW(TAG, "AP password changed from the serial console");
    printf("\nOK AP password changed, applied after reboot\n");
}

static void cmd_role_set(const char *arg)
{
    uint8_t role;
    if (strcmp(arg, "server") == 0) {
        role = ROLE_SERVER;
    } else if (strcmp(arg, "client") == 0) {
        role = ROLE_CLIENT;
    } else {
        printf("\nERROR use 'role set server' or 'role set client'\n");
        return;
    }
    app_config_t c;
    config_get(&c);
    c.role = role;
    c.ap_mgmt_off = false;   // the console path never leaves the board without its AP
    esp_err_t err = config_update(&c);
    memset(&c, 0, sizeof(c));
    if (err != ESP_OK) {
        printf("\nERROR saving failed\n");
        return;
    }
    printf("\nOK role %s, rebooting (management AP stays on: http://" NET_MGMT_IP_STR "/)\n", role_name(role));
    reboot_soon();
}

static void cmd_ap_show(void)
{
    app_config_t c;
    config_get(&c);
    wifi_status_t w;
    wifi_mgr_get_status(&w);
    printf("\nOK AP %s, %s, web http://" NET_MGMT_IP_STR "/, channel %u, max clients %u, clients now %u%s\n",
           c.ap_ssid, w.ap_on ? "on" : "OFF", w.ap_channel, c.ap_max_conn, w.ap_clients,
           recovery_active() ? ", RECOVERY password active" : "");
    memset(&c, 0, sizeof(c));
}

static void cmd_config_show(void)
{
    app_config_t c;
    config_get(&c);
    wifi_status_t w;
    wifi_mgr_get_status(&w);
    uint32_t left = 0;
    bool pending = safe_apply_pending(&left);
    printf("\nOK config: name %s, role %s, AP %s (%s, ch %u), uplink %s (%s)\n", c.name, role_name(c.role),
           c.ap_ssid, c.ap_mgmt_off ? "off by setting" : "on", c.ap_channel,
           c.sta_ssid[0] ? c.sta_ssid : "-", c.sta_pass[0] ? "password set" : "no password");
    printf("   lora %s %.3f MHz SF%u BW%lu CR4/%u %d dBm%s, duty %u, net key %s, setup %s\n",
           lora_profile_name(c.lora_profile), c.lora.freq_hz / 1e6, c.lora.sf,
           (unsigned long)lora_bw_hz(c.lora.bw), c.lora.cr, c.lora.power_dbm, c.lora.high_power ? " HIGH" : "",
           c.duty_limit, c.net_key_set ? "set" : "not set", c.setup_done ? "done" : "pending");
    printf("   web password %s, changes %s%s, last known good %s\n",
           c.web_pass_is_default ? "generated" : "set by user", pending ? "PENDING confirmation" : "confirmed",
           pending ? "" : "", safe_apply_has_lkg() ? "stored" : "none");
    if (pending) {
        printf("   rollback in %lu s unless confirmed ('config confirm')\n", (unsigned long)left);
    }
    memset(&c, 0, sizeof(c));
}

static void cmd_antenna(const char *arg)
{
    app_config_t c;
    config_get(&c);
    if (strcmp(arg, "show") == 0) {
        printf("\nOK antenna %s\n", c.antenna_ok ? "confirmed, TX enabled" : "NOT confirmed, TX disabled");
    } else if (strcmp(arg, "yes") == 0 || strcmp(arg, "no") == 0) {
        c.antenna_ok = arg[0] == 'y';
        if (config_update(&c) != ESP_OK) {
            printf("\nERROR saving failed\n");
        } else {
            radio_ctl_apply(&c);
            printf("\nOK antenna %s\n", c.antenna_ok ? "confirmed, TX enabled" : "not confirmed, TX disabled");
        }
    } else {
        printf("\nERROR use 'antenna show', 'antenna yes' or 'antenna no'\n");
    }
    memset(&c, 0, sizeof(c));
}

static void cmd_radio_show(void)
{
    radio_status_t r;
    radio_ctl_get_status(&r);
    const radio_stats_t *s = &r.stats;
    printf("\nOK radio %s %.3f MHz SF%u BW%lu CR4/%u %d dBm%s, TX %s, raw %lu bit/s\n",
           lora_profile_name(r.profile), r.params.freq_hz / 1e6, r.params.sf,
           (unsigned long)lora_bw_hz(r.params.bw), r.params.cr, r.params.power_dbm,
           r.params.high_power ? " HIGH" : "", r.tx_enabled ? "enabled" : "DISABLED (antenna)",
           (unsigned long)lora_raw_bitrate_bps(&r.params));
    printf("   tx %lu frames %lu B airtime %lu ms; rx %lu frames %lu B, crc err %lu, no-crc %lu\n",
           (unsigned long)s->tx_frames, (unsigned long)s->tx_bytes, (unsigned long)(s->tx_airtime_us / 1000),
           (unsigned long)s->rx_frames, (unsigned long)s->rx_bytes, (unsigned long)s->rx_crc_err,
           (unsigned long)s->rx_no_crc);
    printf("   dropped: antenna %lu, duty %lu, queue %lu; tx timeout %lu, lbt defer %lu; duty used %lu ms/h\n",
           (unsigned long)s->tx_drop_antenna, (unsigned long)s->tx_drop_duty, (unsigned long)s->tx_drop_queue,
           (unsigned long)s->tx_timeout, (unsigned long)s->lbt_defer, (unsigned long)s->duty_used_ms);
}

// Physical access (USB): applied immediately, no rollback. High power is always switched off here.
static void cmd_radio_power(const char *arg)
{
    int dbm = atoi(arg);
    if (dbm < LORA_POWER_MIN_DBM || dbm > LORA_POWER_MAX_DBM) {
        printf("\nERROR power must be %d..%d dBm (+20 dBm only via the web UI)\n", LORA_POWER_MIN_DBM, LORA_POWER_MAX_DBM);
        return;
    }
    app_config_t c;
    config_get(&c);
    c.lora.power_dbm = (int8_t)dbm;
    c.lora.high_power = false;
    esp_err_t err = config_update(&c);
    if (err == ESP_OK) {
        err = radio_ctl_apply(&c);
    }
    memset(&c, 0, sizeof(c));
    if (err == ESP_OK) {
        printf("\nOK power %d dBm, high power off\n", dbm);
    } else {
        printf("\nERROR %s\n", esp_err_to_name(err));
    }
}

// Duty-cycle limit (own transmissions). +20 dBm forces 1 % regardless of this setting.
static void cmd_radio_duty(const char *arg)
{
    uint8_t d;
    if (strcmp(arg, "off") == 0) {
        d = DUTY_LIMIT_OFF;
    } else if (strcmp(arg, "10") == 0) {
        d = DUTY_LIMIT_10;
    } else if (strcmp(arg, "1") == 0) {
        d = DUTY_LIMIT_1;
    } else {
        printf("\nERROR use: radio duty off|10|1\n");
        return;
    }
    app_config_t c;
    config_get(&c);
    c.duty_limit = d;
    bool hp = c.lora.high_power;
    esp_err_t err = config_update(&c);
    if (err == ESP_OK) {
        err = radio_ctl_apply(&c);
    }
    memset(&c, 0, sizeof(c));
    if (err == ESP_OK) {
        printf("\nOK duty-cycle limit %s%s\n", arg[0] == 'o' ? "off" : arg[0] == '1' && arg[1] ? "10 %" : "1 %",
               hp ? " (high power on: 1 % is enforced)" : "");
    } else {
        printf("\nERROR %s\n", esp_err_to_name(err));
    }
}

// Preset profile, USB only (bench tests). Both boards must be switched: no negotiation before stage 3.
static void cmd_radio_profile(const char *arg)
{
    char up[12];
    size_t n = strlen(arg);
    if (n == 0 || n >= sizeof(up)) {
        printf("\nERROR use 'radio profile fast|balanced|range'\n");
        return;
    }
    for (size_t i = 0; i <= n; i++) {
        up[i] = (char)((arg[i] >= 'a' && arg[i] <= 'z') ? arg[i] - 32 : arg[i]);
    }
    int prof = lora_profile_from_name(up);
    if (prof < 0 || prof == LORA_PROFILE_CUSTOM) {
        printf("\nERROR use 'radio profile fast|balanced|range' (CUSTOM only via the web UI)\n");
        return;
    }
    app_config_t c;
    config_get(&c);
    c.lora_profile = (uint8_t)prof;
    lora_profile_apply((lora_profile_t)prof, &c.lora);
    esp_err_t err = config_update(&c);
    if (err == ESP_OK) {
        err = link_radio_apply(&c);
    }
    bool server = c.role == ROLE_SERVER;
    memset(&c, 0, sizeof(c));
    if (err == ESP_OK) {
        printf("\nOK profile %s (%s)\n", up, server ? "joined clients follow at the agreed time" : "local only");
    } else {
        printf("\nERROR %s\n", esp_err_to_name(err));
    }
}

static void print_neigh(const link_neigh_t *n)
{
    printf("   %02X%02X%02X%02X%02X%02X %-16s %-6s %s age %lus rssi %d snr %.1f rx %lu lost %lu",
           n->mac[0], n->mac[1], n->mac[2], n->mac[3], n->mac[4], n->mac[5], n->name,
           n->role == ROLE_SERVER ? "SERVER" : n->role == ROLE_RELAY ? "RELAY" : "CLIENT",
           n->online ? "online " : "offline", (unsigned long)n->age_s, n->rssi, n->snr,
           (unsigned long)n->rx_frames, (unsigned long)n->rx_lost);
    if (n->pings) {
        printf(" ping %lu/%lu loss %d%% rtt %ld/%.0f/%ld ms", (unsigned long)n->pongs, (unsigned long)n->pings,
               n->loss_pct, (long)n->rtt_min_ms, n->rtt_avg_ms, (long)n->rtt_max_ms);
    }
    if (n->remote_valid) {
        printf(" hears us %d dBm %.1f dB", n->remote_rssi, n->remote_snr);
    }
    printf("\n");
}

static void cmd_neigh(void)
{
    link_neigh_t nb[LINK_NEIGH_MAX];
    int n = link_neighbours(nb, LINK_NEIGH_MAX);
    link_counters_t lc;
    link_get_counters(&lc);
    printf("\nOK %d neighbour(s), link %s; BEACON every %lu s, keepalive every %lu s (after airtime caps)\n",
           n, link_state(), (unsigned long)lc.beacon_eff_s, (unsigned long)lc.ping_eff_s);
    for (int i = 0; i < n; i++) {
        print_neigh(&nb[i]);
    }
}

// Blocks the console task until the test ends (other tasks keep running).
static void cmd_lora_test(const char *args)
{
    int count = 1, size = LINK_PING_MIN_FRAME;
    if (args && *args) {
        sscanf(args, "%d %d", &count, &size);
    }
    const char *why = NULL;
    if (link_test_start((uint16_t)count, (uint16_t)size, &why) != ESP_OK) {
        printf("\nERROR %s\n", why ? why : "cannot start");
        return;
    }
    link_test_t t;
    for (int i = 0; i < 6000; i++) {   // up to 10 min
        vTaskDelay(pdMS_TO_TICKS(100));
        link_test_get(&t);
        if (!t.running) {
            break;
        }
    }
    if (t.running) {
        printf("\nERROR test still running, see 'neigh'\n");
        return;
    }
    if (t.error[0] && !t.tx_dropped) {
        printf("\nERROR link test: %s\n", t.error);
        return;
    }
    printf("\nOK link test %u x %u B: answered %u/%u (loss %u%%), duration %lu ms, airtime PING+PONG %lu ms\n",
           t.count, t.frame_len, t.received, t.sent, t.sent ? (unsigned)((t.sent - t.received) * 100 / t.sent) : 0,
           (unsigned long)t.duration_ms, (unsigned long)t.airtime_ms);
    if (t.tx_dropped) {
        printf("   WARNING %u PING(s) were not transmitted (duty-cycle limit / queue): not radio loss\n", t.tx_dropped);
    }
    if (t.received) {
        printf("   RTT min/avg/max %ld/%.0f/%ld ms; we hear peer %.0f dBm %.1f dB; peer hears us %.0f dBm %.1f dB\n",
               (long)t.rtt_min_ms, t.rtt_avg_ms, (long)t.rtt_max_ms, t.rssi_avg, t.snr_avg,
               t.remote_rssi_avg, t.remote_snr_avg);
    }
}

static void cmd_survey(const char *arg)
{
    app_config_t c;
    config_get(&c);
    if (strcmp(arg, "on") == 0 || strcmp(arg, "off") == 0) {
        c.survey_on = arg[1] == 'n';
        printf(config_update(&c) == ESP_OK ? "\nOK survey %s\n" : "\nERROR saving failed\n", c.survey_on ? "ON" : "off");
    } else if (strncmp(arg, "mark", 4) == 0) {
        survey_mark(arg[4] == ' ' ? arg + 5 : "");
        printf("\nOK point marked\n");
    } else if (strcmp(arg, "show") == 0) {
        survey_state_t s;
        survey_get(&s);
        slog_status_t ls;
        survey_log_get_status(&ls);
        printf("\nOK survey %s, interval %lu s, pings %lu, replies %lu, lost %lu, skipped (duty) %lu, loss20 %d%%\n",
               s.on ? "ON" : "off", (unsigned long)s.interval_s, (unsigned long)s.pings, (unsigned long)s.replies,
               (unsigned long)s.lost, (unsigned long)s.skipped, s.loss_pct);
        if (s.have_reply) {
            printf("   last %lus ago: down %d dBm %.1f dB, up %d dBm %.1f dB, RTT %lu ms, level %u%s\n",
                   (unsigned long)s.reply_age_s, s.rssi_down, s.snr_down, s.up_valid ? s.rssi_up : 0,
                   s.up_valid ? s.snr_up : 0.0f, (unsigned long)s.rtt_ms, s.level, s.no_link ? ", NO LINK" : "");
        }
        printf("   journal %s%s%s, flash ring %lu/%lu, written %lu, dropped %lu, session %u\n",
               ls.backend == SLOG_SD ? "SD " : ls.backend == SLOG_FLASH ? "flash" : "off",
               ls.backend == SLOG_SD ? ls.sd_file : "", ls.sd_error ? " (SD error/full)" : "",
               (unsigned long)ls.flash_records, (unsigned long)ls.flash_capacity, (unsigned long)ls.written,
               (unsigned long)ls.dropped, ls.session);
    } else {
        printf("\nERROR use 'survey on|off|show|mark [note]'\n");
    }
    memset(&c, 0, sizeof(c));
}

static void cmd_sd(void)
{
    if (!sdcard_mounted()) {
        sdcard_mount();
    }
    sdcard_status_t s;
    sdcard_get_status(&s);
    if (!s.mounted) {
        printf("\nOK no SD card (mount attempts failed: %lu)\n", (unsigned long)s.errors);
        return;
    }
    printf("\nOK SD %s, %llu MB total, %llu MB free\n", s.type, (unsigned long long)(s.total_bytes >> 20),
           (unsigned long long)(s.free_bytes >> 20));
}

static void cmd_link_show(void)
{
    static mac_status_t m;
    mac_get_status(&m);
    printf("\nOK link %s, state %s%s, boot %04X, idle POLL up to %lu ms, joins %lu (repeated %lu), rescue BEACONs %lu, duty waits %lu, early misses %lu",
           link_state(), m.state, "", m.boot_id, (unsigned long)m.idle_max_ms, (unsigned long)m.joins, (unsigned long)m.join_dups,
           (unsigned long)m.rescue_beacons, (unsigned long)m.duty_waits,
           (unsigned long)m.early_misses);
    if (m.role != ROLE_SERVER && m.slot) {
        printf(", own slot %u", m.slot);
    }
    if (m.switch_in_ms >= 0) {
        printf(", PROFILE SWITCH in %ld ms", (long)m.switch_in_ms);
    }
    printf("\n   protocol v%u (understands v%u..v%u)", m.proto_cur, m.proto_min, m.proto_cur);
    if (m.proto.kind == MAC_PROTO_SERVER_REFUSED) {
        printf("; VERSION MISMATCH: server v%u..v%u refused us %lu s ago", m.proto.peer_min, m.proto.peer_cur, (unsigned long)m.proto.age_s);
    } else if (m.proto.kind == MAC_PROTO_CLIENT_REFUSED) {
        printf("; VERSION MISMATCH: client %02X%02X v%u..v%u refused %lu s ago", m.proto.mac[4], m.proto.mac[5],
               m.proto.peer_min, m.proto.peer_cur, (unsigned long)m.proto.age_s);
    } else if (m.proto.kind == MAC_PROTO_HEARD) {
        printf("; heard frames of protocol v%u %lu s ago (not understood)", m.proto.peer_cur, (unsigned long)m.proto.age_s);
    }
    printf("\n");
    for (int i = 0; i < m.n; i++) {
        const mac_session_info_t *s = &m.s[i];
        printf("   slot %u %02X%02X%02X%02X%02X%02X %s turns %lu missed %lu stale %lu probes %lu held %lu proto v%u idle %lu ms queued %lu | tx new %lu retx %lu "
               "gave up %lu | rx %lu dup %lu skip %lu | reasm %lu timeout %lu evicted %lu | test rx %lu B\n",
               s->slot, s->mac[0], s->mac[1], s->mac[2], s->mac[3], s->mac[4], s->mac[5],
               s->online ? "online" : "OFFLINE", (unsigned long)s->turns, (unsigned long)s->missed_total, (unsigned long)s->stale_rx, (unsigned long)s->probes, (unsigned long)s->duty_held, s->proto,
               (unsigned long)s->idle_ms, (unsigned long)s->queued, (unsigned long)s->tx_new,
               (unsigned long)s->tx_retx, (unsigned long)s->tx_given_up, (unsigned long)s->rx_delivered,
               (unsigned long)s->rx_dup, (unsigned long)s->rx_skipped, (unsigned long)s->reasm_done,
               (unsigned long)s->reasm_timeouts, (unsigned long)s->reasm_dropped, (unsigned long)s->test_rx_bytes);
    }
}

// Blocks the console task until the transfer ends.
static void cmd_lora_bulk(const char *args)
{
    int bytes = 10000, pkt = 1000;
    if (args && *args) {
        sscanf(args, "%d %d", &bytes, &pkt);
    }
    const char *why = NULL;
    if (mac_bulk_start((uint32_t)bytes, (uint32_t)pkt, &why) != ESP_OK) {
        printf("\nERROR %s\n", why ? why : "cannot start");
        return;
    }
    static mac_status_t m;
    for (int i = 0; i < 6000; i++) {   // up to 10 min
        vTaskDelay(pdMS_TO_TICKS(100));
        mac_get_status(&m);
        if (!m.bulk.running) {
            break;
        }
    }
    if (m.bulk.running) {
        printf("\nERROR still running after 10 min (%lu of %lu B queued)\n", (unsigned long)m.bulk.queued_bytes,
               (unsigned long)m.bulk.bytes);
        return;
    }
    if (m.bulk.error[0]) {
        printf("\nERROR bulk test: %s\n", m.bulk.error);
        return;
    }
    printf("\nOK bulk %lu B in packets of %lu B: %lu ms, goodput %lu bit/s, retransmissions %lu, given up %lu\n",
           (unsigned long)m.bulk.bytes, (unsigned long)m.bulk.pkt_size, (unsigned long)m.bulk.duration_ms,
           (unsigned long)m.bulk.goodput_bps, (unsigned long)m.bulk.retx, (unsigned long)m.bulk.given_up);
}

static void handle(char *line)
{
    if (line[0] == '\0') {
        return;
    }
    if (strcmp(line, "help") == 0) {
        printf("\nOK commands: id | role show | role set <server|client> | ap show | appass show | "
               "appass set <new> | pass show | pass set <new> | config show | config confirm | "
               "config rollback | factory-reset confirm | reboot | antenna show|yes|no | radio show | "
               "radio power <2..17> | radio duty off|10|1 | radio profile <fast|balanced|range> | survey on|off|show|mark [note] | sd | neigh | link show | lora ping | lora test [count] [size] | lora bulk [bytes] [packet] | lora drop <pct> | netkey show | netkey export confirm | netkey set <hex> | setup done | config backup | config restore-backup confirm | config discard-backup confirm | coredump [erase] | debug crash confirm\n");
    } else if (strcmp(line, "id") == 0) {
        app_config_t c;
        config_get(&c);
        printf("\nOK %s %s, device ID %s, role %s, AP %s, web password %s%s\n", FW_NAME, FW_VERSION,
               config_device_id(), role_name(c.role), c.ap_ssid,
               c.web_pass_is_default ? "generated" : "set by user", recovery_active() ? ", RECOVERY MODE" : "");
        memset(&c, 0, sizeof(c));
    } else if (strcmp(line, "role show") == 0) {
        app_config_t c;
        config_get(&c);
        printf("\nOK role %s\n", role_name(c.role));
        memset(&c, 0, sizeof(c));
    } else if (strncmp(line, "role set ", 9) == 0) {
        cmd_role_set(line + 9);
    } else if (strcmp(line, "ap show") == 0) {
        cmd_ap_show();
    } else if (strcmp(line, "appass show") == 0) {
        cmd_appass_show();
    } else if (strncmp(line, "appass set ", 11) == 0) {
        cmd_appass_set(line + 11);
    } else if (strcmp(line, "pass show") == 0) {
        cmd_pass_show();
    } else if (strncmp(line, "pass set ", 9) == 0) {
        cmd_pass_set(line + 9);
    } else if (strcmp(line, "config show") == 0) {
        cmd_config_show();
    } else if (strcmp(line, "config confirm") == 0) {
        printf(safe_apply_confirm() == ESP_OK ? "\nOK changes confirmed\n" : "\nERROR nothing pending\n");
    } else if (strcmp(line, "config rollback") == 0) {
        if (!safe_apply_has_lkg()) {
            printf("\nERROR no last known good settings stored\n");
            return;
        }
        printf("\nOK rolling back to last known good settings, rebooting\n");
        fflush(stdout);
        esp_err_t err = safe_apply_rollback("requested from the serial console");
        printf("\nERROR rollback failed: %s\n", err == ESP_ERR_NOT_FOUND ? "no last known good settings stored"
                                                                         : esp_err_to_name(err));
    } else if (strcmp(line, "factory-reset confirm") == 0) {
        printf(config_factory_reset("factory reset from the USB console") == ESP_OK ? "\nOK factory reset, rebooting\n" : "\nERROR erase failed\n");
        reboot_soon();
    } else if (strcmp(line, "factory-reset") == 0) {
        printf("\nERROR type 'factory-reset confirm' to erase all settings\n");
    } else if (strncmp(line, "antenna ", 8) == 0) {
        cmd_antenna(line + 8);
    } else if (strcmp(line, "radio show") == 0) {
        cmd_radio_show();
    } else if (strncmp(line, "radio power ", 12) == 0) {
        cmd_radio_power(line + 12);
    } else if (strncmp(line, "radio duty ", 11) == 0) {
        cmd_radio_duty(line + 11);
    } else if (strncmp(line, "radio profile ", 14) == 0) {
        cmd_radio_profile(line + 14);
    } else if (strncmp(line, "survey ", 7) == 0) {
        cmd_survey(line + 7);
    } else if (strcmp(line, "sd") == 0) {
        cmd_sd();
    } else if (strncmp(line, "lora drop ", 10) == 0) {
        link_sim_drop((uint8_t)atoi(line + 10));
        printf("\nOK dropping %d %% of received frames until reboot (test only)\n", atoi(line + 10));
    } else if (strcmp(line, "link show") == 0) {
        cmd_link_show();
    } else if (strcmp(line, "lora bulk") == 0 || strncmp(line, "lora bulk ", 10) == 0) {
        cmd_lora_bulk(line[9] ? line + 10 : "");
    } else if (strcmp(line, "neigh") == 0) {
        cmd_neigh();
    } else if (strcmp(line, "lora ping") == 0) {
        cmd_lora_test("1 32");
    } else if (strcmp(line, "lora test") == 0 || strncmp(line, "lora test ", 10) == 0) {
        cmd_lora_test(line[9] ? line + 10 : "");
    } else if (strncmp(line, "netkey ", 7) == 0) {
        cmd_netkey(line + 7);
    } else if (strcmp(line, "setup done") == 0) {
        app_config_t c;
        config_get(&c);
        c.setup_done = true;
        printf(config_update(&c) == ESP_OK ? "\nOK setup marked as done\n" : "\nERROR save failed\n");
        memset(&c, 0, sizeof(c));
    } else if (strcmp(line, "config backup") == 0) {
        char why[96];
        if (config_backup_info(why, sizeof(why))) {
            printf("\nOK backup from before a reset: %s%s\n", why, config_nvs_rescued() ? " (raw storage copy in the survey partition)" : "");
        } else {
            printf("\nOK no backup\n");
        }
    } else if (strcmp(line, "config restore-backup confirm") == 0) {
        app_config_t c;
        config_get(&c);
        bool done = c.setup_done;
        memset(&c, 0, sizeof(c));
        esp_err_t err = done ? ESP_ERR_INVALID_STATE : config_restore_backup();
        if (err == ESP_OK) {
            printf("\nOK settings restored, rebooting\n");
            reboot_soon();
        } else {
            printf("\nERROR %s\n", done ? "device is already set up (restore only after a reset)" : esp_err_to_name(err));
        }
    } else if (strcmp(line, "config discard-backup confirm") == 0) {
        printf(config_discard_backup() == ESP_OK ? "\nOK backup discarded\n" : "\nERROR discard failed\n");
    } else if (strcmp(line, "coredump") == 0) {
        coredump_info_t cd;
        coredump_get(&cd);
        if (cd.present) {
            printf("\nOK core dump stored: %lu B, %s\n", (unsigned long)cd.size, cd.reason[0] ? cd.reason : "reason unknown");
        } else {
            printf("\nOK no core dump stored\n");
        }
    } else if (strcmp(line, "coredump erase") == 0) {
        printf(coredump_erase() == ESP_OK ? "\nOK core dump erased\n" : "\nERROR erase failed\n");
    } else if (strcmp(line, "debug crash confirm") == 0) {
        // Test of the core dump path (TESTPLAN): USB access only, explicit confirmation.
        printf("\nOK crashing now (test)\n");
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(100));
        volatile int *volatile bad = (int *)0;
        *bad = 1;   // LoadStoreError / StoreProhibited -> panic -> core dump
    } else if (strcmp(line, "reboot") == 0) {
        printf("\nOK rebooting\n");
        reboot_soon();
    } else {
        // Do not echo the line: it may contain a mistyped password.
        printf("\nERROR unknown command, type 'help'\n");
    }
    fflush(stdout);
}

static void console_task(void *arg)
{
    char line[CONSOLE_LINE_MAX + 1];
    size_t len = 0;
    bool overflow = false;
    for (;;) {
        uint8_t ch;
        if (uart_read_bytes(CONSOLE_UART, &ch, 1, portMAX_DELAY) != 1) {
            continue;
        }
        if (ch == '\r' || ch == '\n') {
            line[len] = '\0';
            if (overflow) {
                printf("\nERROR line too long\n");
            } else {
                handle(line);
            }
            memset(line, 0, sizeof(line));
            len = 0;
            overflow = false;
        } else if (ch == 0x08 || ch == 0x7F) {   // backspace
            if (len) {
                len--;
            }
        } else if (ch >= 0x20 && ch < 0x7F) {
            if (len < CONSOLE_LINE_MAX) {
                line[len++] = (char)ch;
            } else {
                overflow = true;
            }
        }
    }
}

esp_err_t console_start(void)
{
    // RX via the UART driver; log output keeps using the default console path on the same UART.
    esp_err_t err = uart_driver_install(CONSOLE_UART, 256, 0, 0, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uart driver install failed: %s", esp_err_to_name(err));
        return err;
    }
    if (xTaskCreate(console_task, "console", 6144, NULL, 2, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
