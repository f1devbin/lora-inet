#include "web.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "app/config.h"
#include "app/status.h"
#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "crypto/hash.h"
#include "net/wifi_mgr.h"
#include "radio/radio_ctl.h"

static const char *TAG = "web";

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");

#define MAX_BODY          2048
#define MAX_SESSIONS      4
#define SESSION_TTL_US    (12LL * 3600 * 1000000)
#define TOKEN_HEX_LEN     32
#define LOGIN_MAX_FAILS   5
#define LOGIN_LOCKOUT_US  (30LL * 1000000)
#define MAX_WS_CLIENTS    4

typedef struct {
    char    token[TOKEN_HEX_LEN + 1];
    int64_t expires;
} session_t;

static httpd_handle_t    s_server;
static SemaphoreHandle_t s_lock;
static session_t         s_sessions[MAX_SESSIONS];
static int               s_ws_fds[MAX_WS_CLIENTS];
static int               s_login_fails;
static int64_t           s_lockout_until;

// ---------------------------------------------------------------- helpers

static void set_common_headers(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    httpd_resp_set_hdr(req, "X-Frame-Options", "DENY");
}

static esp_err_t send_json(httpd_req_t *req, cJSON *obj)
{
    set_common_headers(req);
    httpd_resp_set_type(req, "application/json");
    char *txt = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (!txt) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    esp_err_t err = httpd_resp_sendstr(req, txt);
    cJSON_free(txt);
    return err;
}

static esp_err_t send_error(httpd_req_t *req, const char *status, const char *msg)
{
    httpd_resp_set_status(req, status);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "error", msg);
    return send_json(req, o);
}

static esp_err_t send_ok(httpd_req_t *req, bool reboot_required)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    cJSON_AddBoolToObject(o, "reboot_required", reboot_required);
    return send_json(req, o);
}

// Reads and parses a JSON body. On failure an error response is already sent.
static cJSON *read_json(httpd_req_t *req)
{
    if (req->content_len == 0 || req->content_len > MAX_BODY) {
        send_error(req, "400 Bad Request", "body missing or too large");
        return NULL;
    }
    char *buf = malloc(req->content_len + 1);
    if (!buf) {
        httpd_resp_send_500(req);
        return NULL;
    }
    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, buf + got, req->content_len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (r <= 0) {
            free(buf);
            return NULL;
        }
        got += r;
    }
    buf[got] = '\0';
    cJSON *j = cJSON_Parse(buf);
    memset(buf, 0, got);   // may contain passwords
    free(buf);
    if (!cJSON_IsObject(j)) {
        cJSON_Delete(j);
        send_error(req, "400 Bad Request", "invalid JSON");
        return NULL;
    }
    return j;
}

static const char *json_str(const cJSON *j, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(j, key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

static bool json_num(const cJSON *j, const char *key, double *out)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(j, key);
    if (!cJSON_IsNumber(v)) {
        return false;
    }
    *out = v->valuedouble;
    return true;
}

static bool json_bool(const cJSON *j, const char *key, bool *out)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(j, key);
    if (!cJSON_IsBool(v)) {
        return false;
    }
    *out = cJSON_IsTrue(v);
    return true;
}

static void reboot_cb(void *arg)
{
    esp_restart();
}

static void schedule_reboot(void)
{
    static esp_timer_handle_t t;
    if (!t) {
        const esp_timer_create_args_t a = { .callback = reboot_cb, .name = "reboot" };
        if (esp_timer_create(&a, &t) != ESP_OK) {
            esp_restart();
        }
    }
    esp_timer_start_once(t, 700 * 1000);   // let the HTTP response go out
}

static void key_fingerprint(const uint8_t *key, size_t len, char out[9])
{
    uint8_t h[CRYPTO_SHA256_LEN] = { 0 };
    crypto_sha256(key, len, h);
    snprintf(out, 9, "%02X%02X%02X%02X", h[0], h[1], h[2], h[3]);
}

// ---------------------------------------------------------------- sessions

static bool session_valid(httpd_req_t *req)
{
    char token[TOKEN_HEX_LEN + 1];
    size_t len = sizeof(token);
    if (httpd_req_get_cookie_val(req, "sid", token, &len) != ESP_OK || strlen(token) != TOKEN_HEX_LEN) {
        return false;
    }
    bool ok = false;
    int64_t now = esp_timer_get_time();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (s_sessions[i].expires > now) {
            uint8_t diff = 0;
            for (int k = 0; k < TOKEN_HEX_LEN; k++) {
                diff |= (uint8_t)(s_sessions[i].token[k] ^ token[k]);
            }
            if (diff == 0) {
                ok = true;
                break;
            }
        }
    }
    xSemaphoreGive(s_lock);
    return ok;
}

static void session_create(char out[TOKEN_HEX_LEN + 1])
{
    uint8_t raw[TOKEN_HEX_LEN / 2];
    esp_fill_random(raw, sizeof(raw));
    for (int i = 0; i < (int)sizeof(raw); i++) {
        sprintf(&out[i * 2], "%02x", raw[i]);
    }
    int64_t now = esp_timer_get_time();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int slot = 0;
    for (int i = 0; i < MAX_SESSIONS; i++) {   // free/expired slot, else the oldest
        if (s_sessions[i].expires <= now) {
            slot = i;
            break;
        }
        if (s_sessions[i].expires < s_sessions[slot].expires) {
            slot = i;
        }
    }
    strlcpy(s_sessions[slot].token, out, sizeof(s_sessions[slot].token));
    s_sessions[slot].expires = now + SESSION_TTL_US;
    xSemaphoreGive(s_lock);
}

void web_logout_all(void)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memset(s_sessions, 0, sizeof(s_sessions));
    xSemaphoreGive(s_lock);
}

#define REQUIRE_AUTH(req)                                                   \
    do {                                                                    \
        if (!session_valid(req)) {                                          \
            return send_error(req, "401 Unauthorized", "login required");   \
        }                                                                   \
    } while (0)

// ---------------------------------------------------------------- handlers

static esp_err_t h_index(httpd_req_t *req)
{
    set_common_headers(req);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, index_html_start, index_html_end - index_html_start - 1);
}

static esp_err_t h_login(httpd_req_t *req)
{
    int64_t now = esp_timer_get_time();
    if (now < s_lockout_until) {
        return send_error(req, "429 Too Many Requests", "too many attempts, wait 30 s");
    }
    cJSON *j = read_json(req);
    if (!j) {
        return ESP_OK;
    }
    const char *pw = json_str(j, "password");
    bool ok = pw && config_check_web_password(pw);
    cJSON_Delete(j);
    if (!ok) {
        if (++s_login_fails >= LOGIN_MAX_FAILS) {
            s_login_fails = 0;
            s_lockout_until = now + LOGIN_LOCKOUT_US;
        }
        ESP_LOGW(TAG, "login failed");
        return send_error(req, "403 Forbidden", "wrong password");
    }
    s_login_fails = 0;
    char token[TOKEN_HEX_LEN + 1];
    session_create(token);
    char cookie[96];
    snprintf(cookie, sizeof(cookie), "sid=%s; Path=/; HttpOnly; SameSite=Strict; Max-Age=43200", token);
    httpd_resp_set_hdr(req, "Set-Cookie", cookie);
    return send_ok(req, false);
}

static esp_err_t h_logout(httpd_req_t *req)
{
    char token[TOKEN_HEX_LEN + 1];
    size_t len = sizeof(token);
    if (httpd_req_get_cookie_val(req, "sid", token, &len) == ESP_OK) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        for (int i = 0; i < MAX_SESSIONS; i++) {
            if (strcmp(s_sessions[i].token, token) == 0) {
                memset(&s_sessions[i], 0, sizeof(s_sessions[i]));
            }
        }
        xSemaphoreGive(s_lock);
    }
    httpd_resp_set_hdr(req, "Set-Cookie", "sid=; Path=/; HttpOnly; SameSite=Strict; Max-Age=0");
    return send_ok(req, false);
}

static esp_err_t h_status(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    dev_status_t st;
    status_collect(&st);
    return send_json(req, status_to_json(&st));
}

static esp_err_t h_config_get(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    app_config_t c;
    config_get(&c);

    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "role", c.role == ROLE_SERVER ? "SERVER" : "CLIENT");

    cJSON *w = cJSON_AddObjectToObject(o, "wifi");
    cJSON_AddStringToObject(w, "sta_ssid", c.sta_ssid);
    cJSON_AddBoolToObject(w, "sta_pass_set", c.sta_pass[0] != '\0');
    cJSON_AddStringToObject(w, "ap_ssid", c.ap_ssid);
    cJSON_AddBoolToObject(w, "ap_pass_default", c.default_pass[0] && strcmp(c.ap_pass, c.default_pass) == 0);
    cJSON_AddNumberToObject(w, "ap_channel", c.ap_channel);
    cJSON_AddNumberToObject(w, "ap_max_conn", c.ap_max_conn);

    cJSON *l = cJSON_AddObjectToObject(o, "lora");
    cJSON_AddStringToObject(l, "profile", lora_profile_name(c.lora_profile));
    cJSON_AddNumberToObject(l, "freq_hz", c.lora.freq_hz);
    cJSON_AddNumberToObject(l, "sf", c.lora.sf);
    cJSON_AddNumberToObject(l, "bw_hz", lora_bw_hz(c.lora.bw));
    cJSON_AddNumberToObject(l, "cr", c.lora.cr);
    cJSON_AddNumberToObject(l, "sync_word", c.lora.sync_word);
    cJSON_AddNumberToObject(l, "preamble", c.lora.preamble);
    cJSON_AddNumberToObject(l, "power_dbm", c.lora.power_dbm);
    cJSON_AddBoolToObject(l, "high_power", c.lora.high_power);
    cJSON_AddNumberToObject(l, "duty_limit", c.duty_limit);

    cJSON *s = cJSON_AddObjectToObject(o, "security");
    cJSON_AddBoolToObject(s, "web_pass_default", c.web_pass_is_default);
    cJSON_AddBoolToObject(s, "net_key_set", c.net_key_set);
    if (c.net_key_set) {
        char fp[9];
        key_fingerprint(c.net_key, sizeof(c.net_key), fp);
        cJSON_AddStringToObject(s, "net_key_fp", fp);
    }
    memset(&c, 0, sizeof(c));
    return send_json(req, o);
}

static esp_err_t h_config_wifi(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    cJSON *j = read_json(req);
    if (!j) {
        return ESP_OK;
    }
    app_config_t c;
    config_get(&c);
    const char *err = NULL;

    const char *role = json_str(j, "role");
    const char *sta_ssid = json_str(j, "sta_ssid");
    const char *sta_pass = json_str(j, "sta_pass");     // absent = unchanged
    const char *ap_ssid = json_str(j, "ap_ssid");
    const char *ap_pass = json_str(j, "ap_pass");       // absent = unchanged
    double ch = c.ap_channel, maxc = c.ap_max_conn;
    json_num(j, "ap_channel", &ch);
    json_num(j, "ap_max_conn", &maxc);

    if (role) {
        if (strcmp(role, "SERVER") == 0) {
            c.role = ROLE_SERVER;
        } else if (strcmp(role, "CLIENT") == 0) {
            c.role = ROLE_CLIENT;
        } else {
            err = "role must be SERVER or CLIENT";
        }
    }
    if (!err && sta_ssid) {
        if (strlen(sta_ssid) > CFG_SSID_MAX) {
            err = "uplink SSID too long";
        } else {
            strlcpy(c.sta_ssid, sta_ssid, sizeof(c.sta_ssid));
        }
    }
    if (!err && sta_pass) {
        size_t n = strlen(sta_pass);
        if (n != 0 && (n < CFG_PASS_MIN || n > CFG_PASS_MAX)) {
            err = "uplink password must be empty (open network) or 8..64 chars";
        } else {
            strlcpy(c.sta_pass, sta_pass, sizeof(c.sta_pass));
        }
    }
    if (!err && ap_ssid) {
        size_t n = strlen(ap_ssid);
        if (n < 1 || n > CFG_SSID_MAX) {
            err = "AP SSID must be 1..32 chars";
        } else {
            strlcpy(c.ap_ssid, ap_ssid, sizeof(c.ap_ssid));
        }
    }
    if (!err && ap_pass) {
        size_t n = strlen(ap_pass);
        if (n < CFG_PASS_MIN || n > 63) {
            err = "AP password must be 8..63 chars";
        } else {
            strlcpy(c.ap_pass, ap_pass, sizeof(c.ap_pass));
        }
    }
    if (!err && (ch < 1 || ch > 13)) {
        err = "AP channel must be 1..13";
    }
    if (!err && (maxc < 1 || maxc > 8)) {
        err = "AP max clients must be 1..8";
    }
    cJSON_Delete(j);

    esp_err_t res;
    if (err) {
        res = send_error(req, "400 Bad Request", err);
    } else {
        c.ap_channel = (uint8_t)ch;
        c.ap_max_conn = (uint8_t)maxc;
        res = config_update(&c) == ESP_OK ? send_ok(req, true)
                                          : send_error(req, "500 Internal Server Error", "save failed");
    }
    memset(&c, 0, sizeof(c));
    return res;
}

static esp_err_t h_config_lora(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    cJSON *j = read_json(req);
    if (!j) {
        return ESP_OK;
    }
    app_config_t c;
    config_get(&c);
    lora_params_t p = c.lora;
    const char *err = NULL;

    const char *prof = json_str(j, "profile");
    int profile = prof ? lora_profile_from_name(prof) : c.lora_profile;
    double v;
    bool hp = p.high_power;

    if (profile < 0) {
        err = "unknown profile";
    }
    if (!err && json_num(j, "freq_hz", &v)) {
        p.freq_hz = (uint32_t)v;
    }
    if (!err && profile == LORA_PROFILE_CUSTOM) {
        if (json_num(j, "sf", &v)) {
            p.sf = (uint8_t)v;
        }
        if (json_num(j, "bw_hz", &v)) {
            int bw = lora_bw_from_hz((uint32_t)v);
            if (bw < 0) {
                err = "unsupported bandwidth";
            } else {
                p.bw = (uint8_t)bw;
            }
        }
        if (json_num(j, "cr", &v)) {
            p.cr = (uint8_t)v;
        }
        if (json_num(j, "preamble", &v)) {
            p.preamble = (uint16_t)v;
        }
    }
    if (!err && json_num(j, "sync_word", &v)) {
        if (v < 0 || v > 255) {
            err = "sync word must be 0..255";
        } else {
            p.sync_word = (uint8_t)v;
        }
    }
    json_bool(j, "high_power", &hp);
    p.high_power = hp;
    if (!err && json_num(j, "power_dbm", &v)) {
        p.power_dbm = (int8_t)v;
    }
    if (p.high_power) {
        p.power_dbm = LORA_POWER_HIGH_DBM;
    } else if (p.power_dbm > LORA_POWER_MAX_DBM) {
        p.power_dbm = LORA_POWER_MAX_DBM;   // leaving high power mode
    }
    if (!err && json_num(j, "duty_limit", &v)) {
        if (v < DUTY_LIMIT_OFF || v > DUTY_LIMIT_1) {
            err = "duty_limit must be 0 (off), 1 (10%) or 2 (1%)";
        } else {
            c.duty_limit = (uint8_t)v;
        }
    }
    cJSON_Delete(j);

    if (!err) {
        lora_profile_apply((lora_profile_t)profile, &p);
        err = lora_params_validate(&p);
    }
    if (err) {
        memset(&c, 0, sizeof(c));
        return send_error(req, "400 Bad Request", err);
    }

    c.lora_profile = (uint8_t)profile;
    c.lora = p;
    esp_err_t res;
    if (config_update(&c) != ESP_OK) {
        res = send_error(req, "500 Internal Server Error", "save failed");
    } else if (radio_ctl_apply(&c) != ESP_OK) {
        res = send_error(req, "500 Internal Server Error", "saved, but radio rejected the settings");
    } else {
        res = send_ok(req, false);
    }
    memset(&c, 0, sizeof(c));
    return res;
}

static esp_err_t h_password(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    cJSON *j = read_json(req);
    if (!j) {
        return ESP_OK;
    }
    const char *cur = json_str(j, "current");
    const char *nw = json_str(j, "new");
    esp_err_t res;
    if (!cur || !config_check_web_password(cur)) {
        res = send_error(req, "403 Forbidden", "current password is wrong");
    } else if (!nw || strlen(nw) < CFG_PASS_MIN || strlen(nw) > CFG_PASS_MAX) {
        res = send_error(req, "400 Bad Request", "new password must be 8..64 chars");
    } else if (config_set_web_password(nw) != ESP_OK) {
        res = send_error(req, "500 Internal Server Error", "save failed");
    } else {
        web_logout_all();   // every session must log in again
        res = send_ok(req, false);
    }
    cJSON_Delete(j);
    return res;
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static esp_err_t h_netkey(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    cJSON *j = read_json(req);
    if (!j) {
        return ESP_OK;
    }
    app_config_t c;
    config_get(&c);
    const char *action = json_str(j, "action");
    const char *key_hex = json_str(j, "key_hex");
    const char *err = NULL;

    if (action && strcmp(action, "generate") == 0) {
        esp_fill_random(c.net_key, sizeof(c.net_key));
        c.net_key_set = true;
    } else if (key_hex) {
        if (strlen(key_hex) != CFG_NETKEY_LEN * 2) {
            err = "key must be 64 hex characters";
        }
        for (int i = 0; !err && i < CFG_NETKEY_LEN; i++) {
            int hi = hex_nibble(key_hex[2 * i]), lo = hex_nibble(key_hex[2 * i + 1]);
            if (hi < 0 || lo < 0) {
                err = "key must be 64 hex characters";
            } else {
                c.net_key[i] = (uint8_t)(hi << 4 | lo);
            }
        }
        if (!err) {
            c.net_key_set = true;
        }
    } else {
        err = "use {\"action\":\"generate\"} or {\"key_hex\":\"...\"}";
    }
    cJSON_Delete(j);

    esp_err_t res;
    if (err) {
        res = send_error(req, "400 Bad Request", err);
    } else if (config_update(&c) != ESP_OK) {
        res = send_error(req, "500 Internal Server Error", "save failed");
    } else {
        char fp[9];
        key_fingerprint(c.net_key, sizeof(c.net_key), fp);
        cJSON *o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", true);
        cJSON_AddStringToObject(o, "net_key_fp", fp);
        res = send_json(req, o);
    }
    memset(&c, 0, sizeof(c));
    return res;
}

// Reveals the network key (to copy it to the other device). Requires the password again.
static esp_err_t h_netkey_show(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    cJSON *j = read_json(req);
    if (!j) {
        return ESP_OK;
    }
    const char *pw = json_str(j, "password");
    bool ok = pw && config_check_web_password(pw);
    cJSON_Delete(j);
    if (!ok) {
        return send_error(req, "403 Forbidden", "wrong password");
    }
    app_config_t c;
    config_get(&c);
    if (!c.net_key_set) {
        memset(&c, 0, sizeof(c));
        return send_error(req, "404 Not Found", "network key is not set");
    }
    char hex[CFG_NETKEY_LEN * 2 + 1];
    for (int i = 0; i < CFG_NETKEY_LEN; i++) {
        sprintf(&hex[2 * i], "%02X", c.net_key[i]);
    }
    memset(&c, 0, sizeof(c));
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "key_hex", hex);
    memset(hex, 0, sizeof(hex));
    return send_json(req, o);
}

static esp_err_t h_scan(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    enum { MAX_AP = 20 };
    wifi_scan_entry_t *list = calloc(MAX_AP, sizeof(*list));
    if (!list) {
        return send_error(req, "500 Internal Server Error", "no memory");
    }
    uint16_t n = 0;
    esp_err_t err = wifi_mgr_scan(list, MAX_AP, &n);
    if (err == ESP_ERR_NOT_SUPPORTED) {
        free(list);
        return send_error(req, "409 Conflict", "scan is available in SERVER role only");
    }
    if (err != ESP_OK) {
        free(list);
        return send_error(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    cJSON *arr = cJSON_CreateArray();
    for (uint16_t i = 0; i < n; i++) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "ssid", list[i].ssid);
        cJSON_AddNumberToObject(e, "rssi", list[i].rssi);
        cJSON_AddNumberToObject(e, "channel", list[i].channel);
        cJSON_AddBoolToObject(e, "secure", list[i].secure);
        cJSON_AddItemToArray(arr, e);
    }
    free(list);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddItemToObject(o, "networks", arr);
    return send_json(req, o);
}

static esp_err_t h_reboot(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    ESP_LOGW(TAG, "reboot requested from web UI");
    esp_err_t res = send_ok(req, false);
    schedule_reboot();
    return res;
}

static esp_err_t h_factory_reset(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    cJSON *j = read_json(req);
    if (!j) {
        return ESP_OK;
    }
    const char *confirm = json_str(j, "confirm");
    bool ok = confirm && strcmp(confirm, "RESET") == 0;
    cJSON_Delete(j);
    if (!ok) {
        return send_error(req, "400 Bad Request", "send {\"confirm\":\"RESET\"}");
    }
    if (config_factory_reset() != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "erase failed");
    }
    ESP_LOGW(TAG, "factory reset from web UI");
    esp_err_t res = send_ok(req, true);
    schedule_reboot();
    return res;
}

// ---------------------------------------------------------------- WebSocket

static void ws_remove_fd(int fd)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < MAX_WS_CLIENTS; i++) {
        if (s_ws_fds[i] == fd) {
            s_ws_fds[i] = -1;
        }
    }
    xSemaphoreGive(s_lock);
}

static void on_sock_close(httpd_handle_t hd, int fd)
{
    ws_remove_fd(fd);
    close(fd);
}

static esp_err_t h_ws(httpd_req_t *req)
{
    if (req->method == HTTP_GET) {
        // Handshake: cookie auth (same-origin browsers send cookies on WS upgrade).
        if (!session_valid(req)) {
            return ESP_FAIL;
        }
        int fd = httpd_req_to_sockfd(req);
        bool added = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        for (int i = 0; i < MAX_WS_CLIENTS && !added; i++) {
            if (s_ws_fds[i] < 0) {
                s_ws_fds[i] = fd;
                added = true;
            }
        }
        xSemaphoreGive(s_lock);
        return added ? ESP_OK : ESP_FAIL;
    }
    // Incoming data frames are not used; drain them.
    httpd_ws_frame_t frame = { 0 };
    esp_err_t err = httpd_ws_recv_frame(req, &frame, 0);
    if (err != ESP_OK || frame.len == 0) {
        return err;
    }
    if (frame.len > 256) {
        return ESP_FAIL;
    }
    uint8_t buf[256];
    frame.payload = buf;
    return httpd_ws_recv_frame(req, &frame, frame.len);
}

static void ws_send_work(void *arg)
{
    char *txt = arg;
    int fds[MAX_WS_CLIENTS];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(fds, s_ws_fds, sizeof(fds));
    xSemaphoreGive(s_lock);

    httpd_ws_frame_t frame = {
        .type = HTTPD_WS_TYPE_TEXT,
        .payload = (uint8_t *)txt,
        .len = strlen(txt),
        .final = true,
    };
    for (int i = 0; i < MAX_WS_CLIENTS; i++) {
        if (fds[i] < 0) {
            continue;
        }
        if (httpd_ws_get_fd_info(s_server, fds[i]) != HTTPD_WS_CLIENT_WEBSOCKET ||
            httpd_ws_send_frame_async(s_server, fds[i], &frame) != ESP_OK) {
            ws_remove_fd(fds[i]);
        }
    }
    free(txt);
}

void web_broadcast(const char *json)
{
    if (!s_server || !json) {
        return;
    }
    bool any = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < MAX_WS_CLIENTS; i++) {
        any |= s_ws_fds[i] >= 0;
    }
    xSemaphoreGive(s_lock);
    if (!any) {
        return;
    }
    char *copy = strdup(json);
    if (copy && httpd_queue_work(s_server, ws_send_work, copy) != ESP_OK) {
        free(copy);
    }
}

// ---------------------------------------------------------------- start

esp_err_t web_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        return ESP_ERR_NO_MEM;
    }
    for (int i = 0; i < MAX_WS_CLIENTS; i++) {
        s_ws_fds[i] = -1;
    }

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 8192;           // PBKDF2 + cJSON
    cfg.max_uri_handlers = 16;
    cfg.lru_purge_enable = true;
    cfg.close_fn = on_sock_close;

    esp_err_t err = httpd_start(&s_server, &cfg);
    if (err != ESP_OK) {
        return err;
    }

    const httpd_uri_t uris[] = {
        { .uri = "/",                         .method = HTTP_GET,  .handler = h_index },
        { .uri = "/api/login",                .method = HTTP_POST, .handler = h_login },
        { .uri = "/api/logout",               .method = HTTP_POST, .handler = h_logout },
        { .uri = "/api/status",               .method = HTTP_GET,  .handler = h_status },
        { .uri = "/api/config",               .method = HTTP_GET,  .handler = h_config_get },
        { .uri = "/api/config/wifi",          .method = HTTP_POST, .handler = h_config_wifi },
        { .uri = "/api/config/lora",          .method = HTTP_POST, .handler = h_config_lora },
        { .uri = "/api/security/password",    .method = HTTP_POST, .handler = h_password },
        { .uri = "/api/security/netkey",      .method = HTTP_POST, .handler = h_netkey },
        { .uri = "/api/security/netkey/show", .method = HTTP_POST, .handler = h_netkey_show },
        { .uri = "/api/wifi/scan",            .method = HTTP_GET,  .handler = h_scan },
        { .uri = "/api/system/reboot",        .method = HTTP_POST, .handler = h_reboot },
        { .uri = "/api/system/factory-reset", .method = HTTP_POST, .handler = h_factory_reset },
        { .uri = "/ws",                       .method = HTTP_GET,  .handler = h_ws, .is_websocket = true },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        err = httpd_register_uri_handler(s_server, &uris[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "register %s failed: %s", uris[i].uri, esp_err_to_name(err));
            return err;
        }
    }
    ESP_LOGI(TAG, "web UI started on port %d", cfg.server_port);
    return ESP_OK;
}
