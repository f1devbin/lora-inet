#include "status.h"

#include <stdio.h>
#include <string.h>

#include "app/config.h"
#include "app/coredump.h"
#include "app/health.h"
#include "app/recovery.h"
#include "app/safe_apply.h"
#include "app/survey.h"
#include "app/survey_log.h"
#include "hw/sdcard.h"
#include "link/link.h"
#include "link/mac.h"
#include <time.h>
#include "net/dns_server.h"
#include "net/net_plan.h"
#include "app/version.h"
#include "web/web.h"
#include "esp_heap_caps.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "hw/board_io.h"

#define BAT_REFRESH_US (10 * 1000000LL)

static uint32_t s_bat_mv;
static int64_t  s_bat_ts = -BAT_REFRESH_US;

static const char *const s_sta_names[] = { "off", "connecting", "connected", "failed" };
static const char *const s_duty_names[] = { "off", "10%", "1%" };

void status_init(void)
{
    s_bat_mv = board_battery_mv();
    s_bat_ts = esp_timer_get_time();
}

const char *status_reset_reason(void)
{
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON:   return "power-on / EN";
    case ESP_RST_EXT:       return "external";
    case ESP_RST_SW:        return "software";
    case ESP_RST_PANIC:     return "panic";
    case ESP_RST_INT_WDT:   return "interrupt watchdog";
    case ESP_RST_TASK_WDT:  return "task watchdog";
    case ESP_RST_WDT:       return "watchdog";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    case ESP_RST_BROWNOUT:  return "brownout";
    default:                return "other";
    }
}

void status_collect(dev_status_t *out)
{
    memset(out, 0, sizeof(*out));
    int64_t now = esp_timer_get_time();
    if (now - s_bat_ts >= BAT_REFRESH_US) {
        s_bat_mv = board_battery_mv();
        s_bat_ts = now;
    }
    app_config_t cfg;
    config_get(&cfg);

    out->uptime_s = (uint64_t)(now / 1000000);
    out->heap_free = esp_get_free_heap_size();
    out->heap_min = esp_get_minimum_free_heap_size();
    out->heap_largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    out->bat_mv = s_bat_mv;
    out->role = cfg.role;
    out->pass_default = cfg.web_pass_is_default;
    out->setup_done = cfg.setup_done;
    strlcpy(out->name, cfg.name, sizeof(out->name));
    out->apply_pending = safe_apply_pending(&out->apply_remaining_s);
    out->apply_lkg = safe_apply_has_lkg();
    out->recovery = recovery_active();
    out->recovery_remaining_s = recovery_remaining_s();
    out->dns_queries = dns_server_queries();
    out->antenna_ok = cfg.antenna_ok;
    out->fav_count = cfg.fav_count > CFG_FAV_MAX ? CFG_FAV_MAX : cfg.fav_count;
    memcpy(out->favorites, cfg.favorites, sizeof(out->favorites));
    wifi_mgr_get_status(&out->wifi);
    radio_ctl_get_status(&out->radio);
    memset(&cfg, 0, sizeof(cfg));
}

static void add_ip(cJSON *obj, const char *key, uint32_t addr)
{
    char buf[16];
    esp_ip4_addr_t ip = { .addr = addr };
    snprintf(buf, sizeof(buf), IPSTR, IP2STR(&ip));
    cJSON_AddStringToObject(obj, key, addr ? buf : "");
}

static const char *role_str(uint8_t r)
{
    return r == ROLE_SERVER ? "SERVER" : r == ROLE_RELAY ? "RELAY" : "CLIENT";
}

static cJSON *neigh_json(const link_neigh_t *n, const dev_status_t *st)
{
    cJSON *o = cJSON_CreateObject();
    char id[13];
    snprintf(id, sizeof(id), "%02X%02X%02X%02X%02X%02X", n->mac[0], n->mac[1], n->mac[2], n->mac[3], n->mac[4], n->mac[5]);
    bool fav = false;
    for (int i = 0; i < st->fav_count; i++) {
        fav |= memcmp(st->favorites[i], n->mac, 6) == 0;
    }
    cJSON_AddStringToObject(o, "id", id);
    cJSON_AddStringToObject(o, "name", n->name);
    cJSON_AddStringToObject(o, "role", role_str(n->role));
    cJSON_AddBoolToObject(o, "online", n->online);
    cJSON_AddBoolToObject(o, "fav", fav);
    cJSON_AddNumberToObject(o, "age_s", n->age_s);
    cJSON_AddNumberToObject(o, "rssi", n->rssi);
    cJSON_AddNumberToObject(o, "snr", n->snr);
    cJSON_AddNumberToObject(o, "rssi_avg", (int)(n->rssi_avg - 0.5f));
    cJSON_AddNumberToObject(o, "snr_avg", (int)(n->snr_avg * 10) / 10.0);
    cJSON_AddNumberToObject(o, "rx_frames", n->rx_frames);
    cJSON_AddNumberToObject(o, "rx_lost", n->rx_lost);
    cJSON_AddNumberToObject(o, "pings", n->pings);
    cJSON_AddNumberToObject(o, "pongs", n->pongs);
    cJSON_AddNumberToObject(o, "loss_pct", n->loss_pct);
    cJSON_AddNumberToObject(o, "rtt_ms", n->rtt_ms);
    cJSON_AddNumberToObject(o, "rtt_min_ms", n->rtt_min_ms);
    cJSON_AddNumberToObject(o, "rtt_max_ms", n->rtt_max_ms);
    cJSON_AddNumberToObject(o, "rtt_avg_ms", (int)(n->rtt_avg_ms + 0.5f));
    if (n->remote_valid) {
        cJSON_AddNumberToObject(o, "remote_rssi", n->remote_rssi);
        cJSON_AddNumberToObject(o, "remote_snr", n->remote_snr);
    }
    cJSON_AddNumberToObject(o, "peer_rtt_ms", n->peer_rtt_ms);
    cJSON_AddNumberToObject(o, "peer_loss_pct", n->peer_loss_pct);
    return o;
}

cJSON *status_to_json(const dev_status_t *st)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return NULL;
    }
    cJSON_AddNumberToObject(root, "api", WEB_API_VERSION);   // also pushed over the WebSocket
    coredump_info_t cd;
    coredump_get(&cd);
    cJSON *cdj = cJSON_AddObjectToObject(root, "coredump");
    cJSON_AddBoolToObject(cdj, "present", cd.present);
    cJSON_AddNumberToObject(cdj, "size", cd.size);
    cJSON_AddStringToObject(cdj, "reason", cd.reason);
    char bak[96];
    cJSON *bk = cJSON_AddObjectToObject(root, "reset_backup");
    bool has_bak = config_backup_info(bak, sizeof(bak));
    cJSON_AddBoolToObject(bk, "present", has_bak);
    cJSON_AddStringToObject(bk, "reason", has_bak ? bak : "");
    cJSON_AddBoolToObject(bk, "storage_rescued", config_nvs_rescued());
    uint8_t mac[6];
    char mac_str[18];
    config_mac(mac);
    snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    cJSON_AddStringToObject(root, "id", config_device_id());
    cJSON_AddStringToObject(root, "mac", mac_str);
    cJSON_AddStringToObject(root, "role", st->role == ROLE_SERVER ? "SERVER" : "CLIENT");
    cJSON_AddStringToObject(root, "fw", FW_VERSION);
    cJSON_AddNumberToObject(root, "uptime_s", (double)st->uptime_s);
    cJSON_AddNumberToObject(root, "heap_free", st->heap_free);
    cJSON_AddNumberToObject(root, "heap_min", st->heap_min);
    cJSON_AddNumberToObject(root, "heap_largest", st->heap_largest);
    cJSON_AddNumberToObject(root, "bat_mv", st->bat_mv);
    cJSON_AddStringToObject(root, "reset_reason", status_reset_reason());
    cJSON_AddBoolToObject(root, "pass_default", st->pass_default);
    cJSON_AddBoolToObject(root, "setup_done", st->setup_done);
    cJSON_AddStringToObject(root, "name", st->name);
    cJSON_AddStringToObject(root, "mgmt_url", "http://" NET_MGMT_IP_STR "/");
    if (st->wifi.sta_ip) {
        char lan[32];
        esp_ip4_addr_t a = { .addr = st->wifi.sta_ip };
        snprintf(lan, sizeof(lan), "http://" IPSTR "/", IP2STR(&a));
        cJSON_AddStringToObject(root, "lan_url", lan);   // web UI from the home network
    } else {
        cJSON_AddNullToObject(root, "lan_url");
    }
    cJSON_AddStringToObject(root, "health", health_state());
    cJSON *ap = cJSON_AddObjectToObject(root, "apply");
    cJSON_AddBoolToObject(ap, "pending", st->apply_pending);
    cJSON_AddNumberToObject(ap, "remaining_s", st->apply_remaining_s);
    cJSON_AddBoolToObject(ap, "lkg", st->apply_lkg);
    cJSON *rc = cJSON_AddObjectToObject(root, "recovery");
    cJSON_AddBoolToObject(rc, "active", st->recovery);
    cJSON_AddNumberToObject(rc, "remaining_s", st->recovery_remaining_s);

    cJSON *w = cJSON_AddObjectToObject(root, "wifi");
    cJSON_AddBoolToObject(w, "ap_on", st->wifi.ap_on);
    cJSON_AddBoolToObject(w, "uplink_conflict", st->wifi.uplink_subnet_conflict);
    cJSON_AddNumberToObject(w, "dns_queries", st->dns_queries);
    cJSON_AddStringToObject(w, "ap_ssid", st->wifi.ap_ssid);
    add_ip(w, "ap_ip", st->wifi.ap_ip);
    cJSON_AddNumberToObject(w, "ap_channel", st->wifi.ap_channel);
    cJSON_AddNumberToObject(w, "ap_clients", st->wifi.ap_clients);
    cJSON_AddStringToObject(w, "sta_state", s_sta_names[st->wifi.sta_state]);
    cJSON_AddStringToObject(w, "sta_ssid", st->wifi.sta_ssid);
    add_ip(w, "sta_ip", st->wifi.sta_ip);
    add_ip(w, "sta_gw", st->wifi.sta_gw);
    add_ip(w, "sta_dns", st->wifi.sta_dns);
    cJSON_AddNumberToObject(w, "sta_rssi", st->wifi.sta_rssi);
    cJSON_AddNumberToObject(w, "sta_reason", st->wifi.sta_disconnect_reason);

    const radio_status_t *r = &st->radio;
    cJSON *l = cJSON_AddObjectToObject(root, "lora");
    cJSON_AddBoolToObject(l, "present", r->chip.present);
    cJSON_AddNumberToObject(l, "version", r->chip.version);
    cJSON_AddBoolToObject(l, "configured", r->chip.configured);
    cJSON_AddStringToObject(l, "error", r->last_err == ESP_OK ? "" : esp_err_to_name(r->last_err));
    cJSON_AddStringToObject(l, "profile", lora_profile_name(r->profile));
    cJSON_AddNumberToObject(l, "freq_hz", r->params.freq_hz);
    cJSON_AddNumberToObject(l, "freq_hz_set", r->chip.freq_hz_set);
    cJSON_AddNumberToObject(l, "sf", r->params.sf);
    cJSON_AddNumberToObject(l, "bw_hz", lora_bw_hz(r->params.bw));
    cJSON_AddNumberToObject(l, "cr", r->params.cr);
    cJSON_AddNumberToObject(l, "sync_word", r->params.sync_word);
    cJSON_AddNumberToObject(l, "preamble", r->params.preamble);
    cJSON_AddNumberToObject(l, "power_dbm", r->params.power_dbm);
    cJSON_AddBoolToObject(l, "high_power", r->params.high_power);
    cJSON_AddStringToObject(l, "duty_limit", s_duty_names[r->duty_limit <= DUTY_LIMIT_1 ? r->duty_limit : 0]);
    if (r->chip.configured) {
        cJSON_AddNumberToObject(l, "raw_bps", lora_raw_bitrate_bps(&r->params));
        cJSON_AddNumberToObject(l, "airtime_255_ms", lora_airtime_us(&r->params, 255) / 1000.0);
    }

    cJSON_AddBoolToObject(l, "tx_enabled", r->tx_enabled);
    const radio_stats_t *rs = &r->stats;
    cJSON *x = cJSON_AddObjectToObject(l, "stats");
    cJSON_AddNumberToObject(x, "tx_frames", rs->tx_frames);
    cJSON_AddNumberToObject(x, "tx_bytes", rs->tx_bytes);
    cJSON_AddNumberToObject(x, "tx_airtime_ms", (double)(rs->tx_airtime_us / 1000));
    cJSON_AddNumberToObject(x, "rx_frames", rs->rx_frames);
    cJSON_AddNumberToObject(x, "rx_bytes", rs->rx_bytes);
    cJSON_AddNumberToObject(x, "rx_crc_err", rs->rx_crc_err);
    cJSON_AddNumberToObject(x, "rx_no_crc", rs->rx_no_crc);
    cJSON_AddNumberToObject(x, "tx_drop_antenna", rs->tx_drop_antenna);
    cJSON_AddNumberToObject(x, "tx_drop_duty", rs->tx_drop_duty);
    cJSON_AddNumberToObject(x, "tx_drop_queue", rs->tx_drop_queue);
    cJSON_AddNumberToObject(x, "tx_timeout", rs->tx_timeout);
    cJSON_AddNumberToObject(x, "lbt_defer", rs->lbt_defer);
    cJSON_AddNumberToObject(x, "duty_used_ms", rs->duty_used_ms);
    if (rs->duty_budget_ms != UINT32_MAX) {
        cJSON_AddNumberToObject(x, "duty_budget_ms", rs->duty_budget_ms);
    }

    cJSON *k = cJSON_AddObjectToObject(root, "link");
    cJSON_AddStringToObject(k, "state", link_state());
    link_neigh_t peer;
    if (link_peer(&peer)) {
        cJSON_AddItemToObject(k, "peer", neigh_json(&peer, st));
    }
    link_test_t tst;
    link_test_get(&tst);
    if (tst.running || tst.done) {
        cJSON *t = cJSON_AddObjectToObject(k, "test");
        cJSON_AddBoolToObject(t, "running", tst.running);
        cJSON_AddStringToObject(t, "error", tst.error);
        cJSON_AddNumberToObject(t, "count", tst.count);
        cJSON_AddNumberToObject(t, "size", tst.frame_len);
        cJSON_AddNumberToObject(t, "sent", tst.sent);
        cJSON_AddNumberToObject(t, "received", tst.received);
        if (tst.received) {
            cJSON_AddNumberToObject(t, "rtt_min_ms", tst.rtt_min_ms);
            cJSON_AddNumberToObject(t, "rtt_avg_ms", (int)(tst.rtt_avg_ms + 0.5f));
            cJSON_AddNumberToObject(t, "rtt_max_ms", tst.rtt_max_ms);
            cJSON_AddNumberToObject(t, "rssi", (int)tst.rssi_avg);
            cJSON_AddNumberToObject(t, "snr", (int)(tst.snr_avg * 10) / 10.0);
            cJSON_AddNumberToObject(t, "remote_rssi", (int)tst.remote_rssi_avg);
            cJSON_AddNumberToObject(t, "remote_snr", (int)(tst.remote_snr_avg * 10) / 10.0);
        }
        cJSON_AddNumberToObject(t, "duration_ms", tst.duration_ms);
        cJSON_AddNumberToObject(t, "airtime_ms", tst.airtime_ms);
        cJSON_AddNumberToObject(t, "tx_dropped", tst.tx_dropped);
    }
    mac_status_t ms;   // ~0.9 KB on the stack: status task and httpd both build this JSON
    mac_get_status(&ms);
    cJSON *m = cJSON_AddObjectToObject(k, "mac");
    cJSON_AddStringToObject(m, "state", ms.state);
    cJSON_AddNumberToObject(m, "slot", ms.slot);
    cJSON_AddNumberToObject(m, "idle_max_ms", ms.idle_max_ms);
    cJSON_AddNumberToObject(m, "switch_in_ms", ms.switch_in_ms);
    cJSON_AddNumberToObject(m, "joins", ms.joins);
    cJSON_AddNumberToObject(m, "rescue_beacons", ms.rescue_beacons);
    cJSON_AddNumberToObject(m, "duty_waits", ms.duty_waits);
    cJSON_AddNumberToObject(m, "join_dups", ms.join_dups);
    cJSON_AddNumberToObject(m, "early_misses", ms.early_misses);
    cJSON *pv = cJSON_AddObjectToObject(m, "proto");
    cJSON_AddNumberToObject(pv, "version", ms.proto_cur);
    cJSON_AddNumberToObject(pv, "min", ms.proto_min);
    if (ms.proto.kind == MAC_PROTO_OK) {
        cJSON_AddNullToObject(pv, "problem");
    } else {
        static const char *const kinds[] = { "", "server_refused", "client_refused", "heard" };
        cJSON *pp = cJSON_AddObjectToObject(pv, "problem");
        cJSON_AddStringToObject(pp, "kind", kinds[ms.proto.kind]);
        cJSON_AddNumberToObject(pp, "peer_version", ms.proto.peer_cur);
        cJSON_AddNumberToObject(pp, "peer_min", ms.proto.peer_min);
        if (ms.proto.kind != MAC_PROTO_HEARD) {
            char pid[13];
            snprintf(pid, sizeof(pid), "%02X%02X%02X%02X%02X%02X", ms.proto.mac[0], ms.proto.mac[1], ms.proto.mac[2],
                     ms.proto.mac[3], ms.proto.mac[4], ms.proto.mac[5]);
            cJSON_AddStringToObject(pp, "peer_id", pid);
        }
        cJSON_AddNumberToObject(pp, "age_s", ms.proto.age_s);
    }
    cJSON *sa = cJSON_AddArrayToObject(m, "sessions");
    for (int i = 0; i < ms.n; i++) {
        const mac_session_info_t *x = &ms.s[i];
        cJSON *o = cJSON_CreateObject();
        char id[13];
        snprintf(id, sizeof(id), "%02X%02X%02X%02X%02X%02X", x->mac[0], x->mac[1], x->mac[2], x->mac[3], x->mac[4], x->mac[5]);
        cJSON_AddStringToObject(o, "id", id);
        cJSON_AddNumberToObject(o, "slot", x->slot);
        cJSON_AddBoolToObject(o, "online", x->online);
        cJSON_AddNumberToObject(o, "turns", x->turns);
        cJSON_AddNumberToObject(o, "missed", x->missed_total);
        cJSON_AddNumberToObject(o, "stale", x->stale_rx);
        cJSON_AddNumberToObject(o, "probes", x->probes);
        cJSON_AddNumberToObject(o, "proto", x->proto);
        cJSON_AddNumberToObject(o, "duty_held", x->duty_held);
        cJSON_AddNumberToObject(o, "idle_ms", x->idle_ms);
        cJSON_AddNumberToObject(o, "queued", x->queued);
        cJSON_AddNumberToObject(o, "tx_new", x->tx_new);
        cJSON_AddNumberToObject(o, "tx_retx", x->tx_retx);
        cJSON_AddNumberToObject(o, "tx_given_up", x->tx_given_up);
        cJSON_AddNumberToObject(o, "rx_delivered", x->rx_delivered);
        cJSON_AddNumberToObject(o, "rx_dup", x->rx_dup);
        cJSON_AddNumberToObject(o, "reasm_done", x->reasm_done);
        cJSON_AddNumberToObject(o, "reasm_timeouts", x->reasm_timeouts);
        cJSON_AddNumberToObject(o, "test_rx_bytes", x->test_rx_bytes);
        cJSON_AddItemToArray(sa, o);
    }
    if (ms.bulk.running || ms.bulk.done) {
        cJSON *b = cJSON_AddObjectToObject(m, "bulk");
        cJSON_AddBoolToObject(b, "running", ms.bulk.running);
        cJSON_AddStringToObject(b, "error", ms.bulk.error);
        cJSON_AddNumberToObject(b, "bytes", ms.bulk.bytes);
        cJSON_AddNumberToObject(b, "pkt_size", ms.bulk.pkt_size);
        cJSON_AddNumberToObject(b, "queued_bytes", ms.bulk.queued_bytes);
        cJSON_AddNumberToObject(b, "duration_ms", ms.bulk.duration_ms);
        cJSON_AddNumberToObject(b, "goodput_bps", ms.bulk.goodput_bps);
        cJSON_AddNumberToObject(b, "retx", ms.bulk.retx);
        cJSON_AddNumberToObject(b, "given_up", ms.bulk.given_up);
    }

    link_counters_t lc;
    link_get_counters(&lc);
    cJSON *c = cJSON_AddObjectToObject(k, "counters");
    cJSON_AddNumberToObject(c, "rx_foreign", lc.rx_foreign);
    cJSON_AddNumberToObject(c, "rx_other_net", lc.rx_other_net);
    cJSON_AddNumberToObject(c, "rx_version", lc.rx_version);
    cJSON_AddNumberToObject(c, "rx_short", lc.rx_short);
    cJSON_AddNumberToObject(c, "rx_own", lc.rx_own);
    cJSON_AddNumberToObject(c, "rx_unhandled", lc.rx_unhandled);
    cJSON_AddNumberToObject(c, "beacons_tx", lc.beacons_tx);
    cJSON_AddNumberToObject(c, "pings_tx", lc.pings_tx);
    cJSON_AddNumberToObject(c, "pongs_tx", lc.pongs_tx);
    cJSON_AddNumberToObject(c, "pongs_rx", lc.pongs_rx);
    cJSON_AddNumberToObject(c, "pings_lost", lc.pings_lost);
    cJSON_AddNumberToObject(k, "beacon_eff_s", lc.beacon_eff_s);
    cJSON_AddNumberToObject(k, "ping_eff_s", lc.ping_eff_s);

    survey_state_t sv;
    survey_get(&sv);
    cJSON *s = cJSON_AddObjectToObject(root, "survey");
    cJSON_AddBoolToObject(s, "on", sv.on);
    cJSON_AddNumberToObject(s, "interval_s", sv.interval_s);
    cJSON_AddBoolToObject(s, "have_reply", sv.have_reply);
    cJSON_AddNumberToObject(s, "reply_age_s", sv.reply_age_s);
    cJSON_AddBoolToObject(s, "no_link", sv.no_link);
    cJSON_AddBoolToObject(s, "tx_off", sv.tx_off);
    cJSON_AddBoolToObject(s, "duty_skip", sv.duty_skip);
    if (sv.have_reply) {
        cJSON_AddNumberToObject(s, "rssi_down", sv.rssi_down);
        cJSON_AddNumberToObject(s, "snr_down", sv.snr_down);
        if (sv.up_valid) {
            cJSON_AddNumberToObject(s, "rssi_up", sv.rssi_up);
            cJSON_AddNumberToObject(s, "snr_up", sv.snr_up);
        }
        cJSON_AddNumberToObject(s, "rtt_ms", sv.rtt_ms);
        cJSON_AddNumberToObject(s, "level", sv.level);
    }
    cJSON_AddNumberToObject(s, "loss_pct", sv.loss_pct);
    cJSON_AddNumberToObject(s, "pings", sv.pings);
    cJSON_AddNumberToObject(s, "replies", sv.replies);
    cJSON_AddNumberToObject(s, "lost", sv.lost);
    cJSON_AddNumberToObject(s, "skipped", sv.skipped);
    cJSON_AddNumberToObject(s, "battery_pct", board_battery_pct(st->bat_mv));

    slog_status_t ls;
    survey_log_get_status(&ls);
    cJSON *g = cJSON_AddObjectToObject(root, "storage");
    cJSON_AddStringToObject(g, "backend", ls.backend == SLOG_SD ? "sd" : ls.backend == SLOG_FLASH ? "flash" : "off");
    cJSON_AddBoolToObject(g, "sd_mounted", ls.sd_mounted);
    cJSON_AddBoolToObject(g, "sd_error", ls.sd_error);
    cJSON_AddStringToObject(g, "sd_file", ls.sd_file);
    cJSON_AddNumberToObject(g, "sd_total_mb", (double)(ls.sd_total / (1024 * 1024)));
    cJSON_AddNumberToObject(g, "sd_free_mb", (double)(ls.sd_free / (1024 * 1024)));
    cJSON_AddNumberToObject(g, "flash_records", ls.flash_records);
    cJSON_AddNumberToObject(g, "flash_capacity", ls.flash_capacity);
    cJSON_AddNumberToObject(g, "written", ls.written);
    cJSON_AddNumberToObject(g, "dropped", ls.dropped);
    cJSON_AddNumberToObject(g, "session", ls.session);
    time_t now_t = time(NULL);
    cJSON_AddBoolToObject(root, "time_synced", now_t >= 1700000000);
    if (now_t >= 1700000000) {
        cJSON_AddNumberToObject(root, "unix_s", (double)now_t);
    }

    link_neigh_t nb[LINK_NEIGH_MAX];
    int n = link_neighbours(nb, LINK_NEIGH_MAX);
    cJSON *arr = cJSON_AddArrayToObject(root, "neighbours");
    for (int i = 0; i < n; i++) {
        cJSON_AddItemToArray(arr, neigh_json(&nb[i], st));
    }
    return root;
}
