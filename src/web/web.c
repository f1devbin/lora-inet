#include "web.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "app/config.h"
#include "app/recovery.h"
#include "app/safe_apply.h"
#include "app/status.h"
#include "cJSON.h"
#include "crypto/hash.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "net/net_plan.h"
#include "net/wifi_mgr.h"
#include "app/survey.h"
#include "app/survey_log.h"
#include "hw/sdcard.h"
#include "link/link.h"
#include <dirent.h>
#include <math.h>
#include "lwip/sockets.h"
#include <sys/stat.h>
#include <sys/time.h>
#include "radio/radio_ctl.h"
#include "app/coredump.h"

static const char *TAG = "web";

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");

#define MAX_BODY          2048
#define MAX_SESSIONS      4
#define SESSION_TTL_US    (12LL * 3600 * 1000000)
#define TOKEN_HEX_LEN     32
#define LOGIN_MAX_FAILS   5                        // per client, then a lockout
#define LOCKOUT_BASE_US   (30LL * 1000000)         // 30 s, doubled for every further lockout
#define LOCKOUT_MAX_LEVEL 5                        // up to 16 min
#define FAIL_FORGET_US    (3600LL * 1000000)       // a client without failures for 1 h starts over
#define FAIL_SLOTS        8
#define GLOBAL_FAILS      30                       // failures per minute on the whole device ...
#define GLOBAL_WINDOW_US  (60LL * 1000000)         // ... throttle clients that already failed
#define MAX_WS_CLIENTS    4
#define STA_TEST_MS       15000
#define PORTAL_URL        "http://" NET_MGMT_IP_STR "/"

typedef struct {
    char    token[TOKEN_HEX_LEN + 1];
    int64_t expires;
} session_t;

static httpd_handle_t    s_server;
static SemaphoreHandle_t s_lock;
static session_t         s_sessions[MAX_SESSIONS];
static int               s_ws_fds[MAX_WS_CLIENTS];
static char              s_ws_tok[MAX_WS_CLIENTS][TOKEN_HEX_LEN + 1];   // session of each WebSocket

// Password failures per client address: a wrong password from one device must not lock
// the owner out on another one.
typedef struct {
    uint32_t ip;
    uint8_t  fails;
    uint8_t  level;      // lockouts so far (pause doubles)
    int64_t  until;      // locked until
    int64_t  last;       // last failure
} fail_t;
static fail_t            s_fail[FAIL_SLOTS];
static int64_t           s_global_fail_us[GLOBAL_FAILS];
static int               s_global_fail_pos;

// ---------------------------------------------------------------- helpers

#define API_STR2(x) #x
#define API_STR(x)  API_STR2(x)
#define API_VERSION_STR API_STR(WEB_API_VERSION)

static void set_common_headers(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    httpd_resp_set_hdr(req, "X-Frame-Options", "DENY");
    httpd_resp_set_hdr(req, "X-API-Version", API_VERSION_STR);
}

static esp_err_t send_json_typed(httpd_req_t *req, cJSON *obj, const char *type)
{
    set_common_headers(req);
    httpd_resp_set_type(req, type);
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

static esp_err_t send_json(httpd_req_t *req, cJSON *obj)
{
    if (cJSON_IsObject(obj) && !cJSON_HasObjectItem(obj, "api")) {
        cJSON_AddNumberToObject(obj, "api", WEB_API_VERSION);
    }
    return send_json_typed(req, obj, "application/json");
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

static esp_err_t redirect_to_portal(httpd_req_t *req)
{
    set_common_headers(req);
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", PORTAL_URL);
    return httpd_resp_send(req, NULL, 0);
}

// Requests for other host names arrive here through the captive DNS.
static bool is_foreign_host(httpd_req_t *req)
{
    char host[64];
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK) {
        return false;
    }
    char *colon = strchr(host, ':');
    if (colon) {
        *colon = '\0';   // port
    }
    if (strcmp(host, NET_MGMT_IP_STR) == 0) {
        return false;
    }
    // Opened by the address the router gave the device (SERVER uplink): the web UI is
    // reachable from the home network too, not only through the device's own AP.
    wifi_status_t w;
    wifi_mgr_get_status(&w);
    if (w.sta_ip) {
        char ip[16];
        esp_ip4_addr_t a = { .addr = w.sta_ip };
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&a));
        if (strcmp(host, ip) == 0) {
            return false;
        }
    }
    return true;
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

// Integer field validated before any cast. Returns 0 if absent, 1 if valid (*out set),
// -1 if present but not an integer in [min, max]; then *err describes it for a 400 reply.
static int json_int(const cJSON *j, const char *key, long min, long max, long *out, const char **err)
{
    static char msg[96];
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(j, key);
    if (!v) {
        return 0;
    }
    double d = cJSON_IsNumber(v) ? v->valuedouble : NAN;
    if (!isfinite(d) || d != floor(d) || d < (double)min || d > (double)max) {
        snprintf(msg, sizeof(msg), "%s must be an integer %ld..%ld", key, min, max);
        *err = msg;
        return -1;
    }
    *out = (long)d;
    return 1;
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

static bool printable(const char *s)
{
    for (; *s; s++) {
        if (*s < 0x20 || *s > 0x7E) {
            return false;
        }
    }
    return true;
}

static bool ct_equal(const char *a, const char *b)
{
    size_t la = strlen(a), lb = strlen(b);
    uint8_t diff = la != lb;
    for (size_t i = 0; i < la && i < lb; i++) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0;
}

static uint32_t client_ip(httpd_req_t *req)
{
    struct sockaddr_in6 a;
    socklen_t len = sizeof(a);
    if (getpeername(httpd_req_to_sockfd(req), (struct sockaddr *)&a, &len) != 0) {
        return 0;
    }
    if (a.sin6_family == AF_INET) {
        return ((struct sockaddr_in *)&a)->sin_addr.s_addr;
    }
    return a.sin6_addr.un.u32_addr[3];   // IPv4-mapped IPv6
}

static fail_t *fail_find(uint32_t ip, bool create, int64_t now)
{
    fail_t *victim = &s_fail[0];
    for (int i = 0; i < FAIL_SLOTS; i++) {
        fail_t *f = &s_fail[i];
        if (f->ip == ip && (f->fails || f->level || f->until)) {
            if (now - f->last > FAIL_FORGET_US && now >= f->until) {
                memset(f, 0, sizeof(*f));   // forgiven
                return create ? (f->ip = ip, f) : NULL;
            }
            return f;
        }
        if (f->last < victim->last && now >= f->until) {
            victim = f;
        }
    }
    if (!create) {
        return NULL;
    }
    memset(victim, 0, sizeof(*victim));   // least recently failed, not locked
    victim->ip = ip;
    return victim;
}

// Remaining lockout for this client in seconds (0 = may try). Clients that never failed are
// never throttled, so an attacker cannot lock the owner out.
static uint32_t auth_wait_s(httpd_req_t *req)
{
    int64_t now = esp_timer_get_time();
    uint32_t ip = client_ip(req);
    uint32_t wait = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    fail_t *f = fail_find(ip, false, now);
    if (f && now < f->until) {
        wait = (uint32_t)((f->until - now) / 1000000) + 1;
    } else if (f) {
        int recent = 0;
        for (int i = 0; i < GLOBAL_FAILS; i++) {
            recent += s_global_fail_us[i] && now - s_global_fail_us[i] < GLOBAL_WINDOW_US;
        }
        if (recent >= GLOBAL_FAILS) {
            wait = 60;   // many failures device-wide: slow down clients that failed too
        }
    }
    xSemaphoreGive(s_lock);
    return wait;
}

static void auth_result(httpd_req_t *req, bool ok)
{
    int64_t now = esp_timer_get_time();
    uint32_t ip = client_ip(req);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (ok) {
        fail_t *f = fail_find(ip, false, now);
        if (f) {
            memset(f, 0, sizeof(*f));
        }
    } else {
        fail_t *f = fail_find(ip, true, now);
        f->last = now;
        if (++f->fails >= LOGIN_MAX_FAILS) {
            f->fails = 0;
            f->until = now + (LOCKOUT_BASE_US << f->level);
            if (f->level < LOCKOUT_MAX_LEVEL) {
                f->level++;
            }
        }
        s_global_fail_us[s_global_fail_pos] = now;
        s_global_fail_pos = (s_global_fail_pos + 1) % GLOBAL_FAILS;
    }
    xSemaphoreGive(s_lock);
    if (!ok) {
        esp_ip4_addr_t a = { .addr = ip };
        ESP_LOGW(TAG, "wrong password from " IPSTR, IP2STR(&a));
    }
}

static esp_err_t send_locked(httpd_req_t *req, uint32_t wait_s)
{
    char m[80];
    snprintf(m, sizeof(m), "too many wrong passwords from this device, wait %lu s", (unsigned long)wait_s);
    char ra[12];
    snprintf(ra, sizeof(ra), "%lu", (unsigned long)wait_s);
    httpd_resp_set_hdr(req, "Retry-After", ra);
    return send_error(req, "429 Too Many Requests", m);
}

static bool password_ok(const char *pw)
{
    if (!pw) {
        return false;
    }
    if (recovery_active() && ct_equal(pw, recovery_password())) {
        return true;
    }
    return config_check_web_password(pw);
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
    esp_timer_start_once(t, 1000 * 1000);   // let the HTTP response go out
}

static void key_fingerprint(const uint8_t *key, size_t len, char out[9])
{
    uint8_t h[CRYPTO_SHA256_LEN] = { 0 };
    crypto_sha256(key, len, h);
    snprintf(out, 9, "%02X%02X%02X%02X", h[0], h[1], h[2], h[3]);
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool parse_key_hex(const char *hex, uint8_t out[CFG_NETKEY_LEN])
{
    if (!hex || strlen(hex) != CFG_NETKEY_LEN * 2) {
        return false;
    }
    for (int i = 0; i < CFG_NETKEY_LEN; i++) {
        int hi = hex_nibble(hex[2 * i]), lo = hex_nibble(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out[i] = (uint8_t)(hi << 4 | lo);
    }
    return true;
}

static const char *role_name(uint8_t r)
{
    return r == ROLE_SERVER ? "SERVER" : "CLIENT";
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

static bool token_valid_locked(const char *token, int64_t now)
{
    if (strlen(token) != TOKEN_HEX_LEN) {
        return false;
    }
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (s_sessions[i].expires > now && strcmp(s_sessions[i].token, token) == 0) {
            return true;
        }
    }
    return false;
}

// Closes every WebSocket whose session no longer exists (logout, password change, expiry).
static void ws_close_invalid(void)
{
    int close_fds[MAX_WS_CLIENTS];
    int n = 0;
    int64_t now = esp_timer_get_time();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < MAX_WS_CLIENTS; i++) {
        if (s_ws_fds[i] >= 0 && !token_valid_locked(s_ws_tok[i], now)) {
            close_fds[n++] = s_ws_fds[i];
            s_ws_fds[i] = -1;
            memset(s_ws_tok[i], 0, sizeof(s_ws_tok[i]));
        }
    }
    xSemaphoreGive(s_lock);
    for (int i = 0; i < n; i++) {
        httpd_sess_trigger_close(s_server, close_fds[i]);
    }
}

void web_logout_all(void)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memset(s_sessions, 0, sizeof(s_sessions));
    xSemaphoreGive(s_lock);
    ws_close_invalid();
}

#define REQUIRE_AUTH(req)                                                   \
    do {                                                                    \
        if (!session_valid(req)) {                                          \
            return send_error(req, "401 Unauthorized", "login required");   \
        }                                                                   \
    } while (0)

// ---------------------------------------------------------------- captive portal

static esp_err_t h_index(httpd_req_t *req)
{
    if (is_foreign_host(req)) {
        return redirect_to_portal(req);
    }
    set_common_headers(req);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, index_html_start, index_html_end - index_html_start - 1);
}

// OS connectivity probes (Android, Apple, Windows, NetworkManager). The management AP has no
// Internet, so every probe is answered with a redirect: the OS shows "sign in to network".
static esp_err_t h_probe(httpd_req_t *req)
{
    return redirect_to_portal(req);
}

// RFC 8908 Captive Portal API, announced via DHCP option 114 (RFC 8910).
static esp_err_t h_portal_api(httpd_req_t *req)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "captive", true);
    cJSON_AddStringToObject(o, "user-portal-url", PORTAL_URL);
    return send_json_typed(req, o, "application/captive+json");
}

static esp_err_t h_not_found(httpd_req_t *req, httpd_err_code_t err)
{
    if (strncmp(req->uri, "/api/", 5) == 0 && !is_foreign_host(req)) {
        return send_error(req, "404 Not Found", "unknown API endpoint");
    }
    return redirect_to_portal(req);
}

// ---------------------------------------------------------------- session handlers

static esp_err_t h_login(httpd_req_t *req)
{
    uint32_t wait = auth_wait_s(req);
    if (wait) {
        return send_locked(req, wait);
    }
    cJSON *j = read_json(req);
    if (!j) {
        return ESP_OK;
    }
    bool ok = password_ok(json_str(j, "password"));
    cJSON_Delete(j);
    auth_result(req, ok);
    if (!ok) {
        return send_error(req, "403 Forbidden", "wrong password");
    }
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
        ws_close_invalid();   // the WebSocket of this session stops at once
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
    cJSON_AddStringToObject(o, "role", role_name(c.role));
    cJSON_AddStringToObject(o, "name", c.name);
    cJSON_AddBoolToObject(o, "setup_done", c.setup_done);
    cJSON_AddStringToObject(o, "mgmt_url", PORTAL_URL);

    cJSON *w = cJSON_AddObjectToObject(o, "wifi");
    cJSON_AddStringToObject(w, "sta_ssid", c.sta_ssid);
    cJSON_AddBoolToObject(w, "sta_pass_set", c.sta_pass[0] != '\0');
    cJSON_AddStringToObject(w, "ap_ssid", c.ap_ssid);
    cJSON_AddBoolToObject(w, "ap_pass_default", c.default_pass[0] && strcmp(c.ap_pass, c.default_pass) == 0);
    cJSON_AddNumberToObject(w, "ap_channel", c.ap_channel);
    cJSON_AddNumberToObject(w, "ap_max_conn", c.ap_max_conn);
    cJSON_AddBoolToObject(w, "ap_mgmt_off", c.ap_mgmt_off);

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
    cJSON_AddBoolToObject(l, "antenna_ok", c.antenna_ok);
    cJSON_AddNumberToObject(l, "ping_s", c.ping_interval_s);
    cJSON_AddNumberToObject(l, "beacon_s", c.beacon_interval_s);
    cJSON *sv = cJSON_AddObjectToObject(o, "survey");
    cJSON_AddBoolToObject(sv, "on", c.survey_on);
    cJSON_AddNumberToObject(sv, "interval_s", c.survey_interval_s);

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

// ---------------------------------------------------------------- safe apply

typedef struct {
    cJSON *changes;     // [{key, from, to}]
    bool   reboot;      // role / AP / management changes need a reboot
    bool   radio;       // radio parameters / TX gate changed (applied live)
    bool   lora_params; // radio parameters changed: may cut the link -> confirm + rollback
    bool   ap_pass_changed;
} change_set_t;

// Changes that can cut off access go through apply-with-rollback; the rest is saved directly.
static bool change_dangerous(const change_set_t *cs)
{
    return cs->reboot || cs->lora_params;
}

static void add_change(change_set_t *cs, const char *key, const char *from, const char *to)
{
    cJSON *c = cJSON_CreateObject();
    cJSON_AddStringToObject(c, "key", key);
    cJSON_AddStringToObject(c, "from", from);
    cJSON_AddStringToObject(c, "to", to);
    cJSON_AddItemToArray(cs->changes, c);
}

static void lora_desc(const app_config_t *c, char *out, size_t n)
{
    snprintf(out, n, "%s %.3f MHz SF%u BW%lu CR4/%u %d dBm%s, duty %s", lora_profile_name(c->lora_profile),
             c->lora.freq_hz / 1e6, c->lora.sf, (unsigned long)(lora_bw_hz(c->lora.bw) / 1000), c->lora.cr,
             c->lora.power_dbm, c->lora.high_power ? " HIGH" : "",
             c->duty_limit == DUTY_LIMIT_10 ? "10%" : c->duty_limit == DUTY_LIMIT_1 ? "1%" : "off");
}

// Builds the candidate config from a request. Only keys present in the body change.
// Returns NULL on success, else a reason.
static const char *build_candidate(const cJSON *j, const app_config_t *cur, app_config_t *cand, change_set_t *cs)
{
    *cand = *cur;
    bool b;

    const char *role = json_str(j, "role");
    if (role) {
        if (strcmp(role, "SERVER") == 0) {
            cand->role = ROLE_SERVER;
        } else if (strcmp(role, "CLIENT") == 0) {
            cand->role = ROLE_CLIENT;
        } else {
            return "role must be SERVER or CLIENT";
        }
    }
    const char *name = json_str(j, "name");
    if (name) {
        if (strlen(name) < 1 || strlen(name) > CFG_NAME_MAX || !printable(name)) {
            return "name must be 1..16 printable characters";
        }
        strlcpy(cand->name, name, sizeof(cand->name));
    }
    const char *ap_ssid = json_str(j, "ap_ssid");
    if (ap_ssid) {
        if (strlen(ap_ssid) < 1 || strlen(ap_ssid) > CFG_SSID_MAX || !printable(ap_ssid)) {
            return "AP SSID must be 1..32 printable characters";
        }
        strlcpy(cand->ap_ssid, ap_ssid, sizeof(cand->ap_ssid));
    }
    const char *ap_pass = json_str(j, "ap_pass");
    if (ap_pass && ap_pass[0]) {
        if (strlen(ap_pass) < CFG_PASS_MIN || strlen(ap_pass) > 63 || !printable(ap_pass)) {
            return "AP password must be 8..63 printable characters";
        }
        strlcpy(cand->ap_pass, ap_pass, sizeof(cand->ap_pass));
    }
    const char *nerr = NULL;
    long iv;
    switch (json_int(j, "ap_channel", 1, 13, &iv, &nerr)) {
    case -1: return nerr;
    case 1: cand->ap_channel = (uint8_t)iv; break;
    }
    switch (json_int(j, "ap_max_conn", 1, 8, &iv, &nerr)) {
    case -1: return nerr;
    case 1: cand->ap_max_conn = (uint8_t)iv; break;
    }
    if (json_bool(j, "ap_mgmt_off", &b)) {
        cand->ap_mgmt_off = b;
    }
    if (cand->ap_mgmt_off && (cand->role != ROLE_SERVER || !cand->sta_ssid[0])) {
        return "the management AP can only be turned off on a SERVER with a configured router uplink";
    }

    if (json_bool(j, "antenna_ok", &b)) {
        cand->antenna_ok = b;
    }
    const cJSON *l = cJSON_GetObjectItemCaseSensitive(j, "lora");
    if (cJSON_IsObject(l)) {
        switch (json_int(l, "ping_s", 0, 255, &iv, &nerr)) {
        case -1: return nerr;
        case 1:
            if (iv == 1) {
                return "keepalive PING interval must be 0 (off) or 2..255 s";
            }
            cand->ping_interval_s = (uint8_t)iv;
            break;
        }
        switch (json_int(l, "beacon_s", 0, 255, &iv, &nerr)) {
        case -1: return nerr;
        case 1:
            if (iv > 0 && iv < 5) {
                return "BEACON interval must be 0 (off) or 5..255 s";
            }
            cand->beacon_interval_s = (uint8_t)iv;
            break;
        }
        lora_params_t p = cand->lora;
        const char *prof = json_str(l, "profile");
        int profile = prof ? lora_profile_from_name(prof) : cand->lora_profile;
        if (profile < 0) {
            return "unknown profile";
        }
        switch (json_int(l, "freq_hz", LORA_FREQ_MIN_HZ, LORA_FREQ_MAX_HZ, &iv, &nerr)) {
        case -1: return nerr;
        case 1: p.freq_hz = (uint32_t)iv; break;
        }
        // Radio parameters of a fixed profile come from the profile: values that differ are
        // rejected instead of being dropped silently.
        lora_params_t custom = p;
        bool any_custom = false;
        switch (json_int(l, "sf", 7, 12, &iv, &nerr)) {
        case -1: return nerr;
        case 1: custom.sf = (uint8_t)iv; any_custom = true; break;
        }
        switch (json_int(l, "bw_hz", 62500, 500000, &iv, &nerr)) {
        case -1: return nerr;
        case 1: {
            int bw = lora_bw_from_hz((uint32_t)iv);
            if (bw < 0) {
                return "bw_hz must be 62500, 125000, 250000 or 500000";
            }
            custom.bw = (uint8_t)bw;
            any_custom = true;
            break;
        }
        }
        switch (json_int(l, "cr", 5, 8, &iv, &nerr)) {
        case -1: return nerr;
        case 1: custom.cr = (uint8_t)iv; any_custom = true; break;
        }
        switch (json_int(l, "preamble", 6, 65535, &iv, &nerr)) {
        case -1: return nerr;
        case 1: custom.preamble = (uint16_t)iv; any_custom = true; break;
        }
        if (profile == LORA_PROFILE_CUSTOM) {
            p = custom;
        } else if (any_custom) {
            lora_params_t preset = custom;
            lora_profile_apply((lora_profile_t)profile, &preset);
            if (preset.sf != custom.sf || preset.bw != custom.bw || preset.cr != custom.cr || preset.preamble != custom.preamble) {
                return "sf, bw_hz, cr and preamble can only be changed with profile CUSTOM";
            }
        }
        switch (json_int(l, "sync_word", 0, 255, &iv, &nerr)) {
        case -1: return nerr;
        case 1: p.sync_word = (uint8_t)iv; break;
        }
        if (json_bool(l, "high_power", &b)) {
            p.high_power = b;
        }
        // +20 dBm is the separate high_power switch; power_dbm itself is 2..17
        switch (json_int(l, "power_dbm", LORA_POWER_MIN_DBM, p.high_power ? LORA_POWER_HIGH_DBM : LORA_POWER_MAX_DBM, &iv, &nerr)) {
        case -1: return nerr;
        case 1: p.power_dbm = (int8_t)iv; break;
        }
        if (p.high_power) {
            p.power_dbm = LORA_POWER_HIGH_DBM;
        } else if (p.power_dbm > LORA_POWER_MAX_DBM) {
            p.power_dbm = LORA_POWER_MAX_DBM;   // leaving +20 dBm mode without a new power value
        }
        switch (json_int(l, "duty_limit", DUTY_LIMIT_OFF, DUTY_LIMIT_1, &iv, &nerr)) {
        case -1: return "duty_limit must be 0 (off), 1 (10%) or 2 (1%)";
        case 1: cand->duty_limit = (uint8_t)iv; break;
        }
        lora_profile_apply((lora_profile_t)profile, &p);
        const char *err = lora_params_validate(&p);
        if (err) {
            return err;
        }
        cand->lora_profile = (uint8_t)profile;
        cand->lora = p;
    }

    // Change list for the summary page (secrets are never echoed).
    char a[96], z[96];
    if (cand->role != cur->role) {
        add_change(cs, "role", role_name(cur->role), role_name(cand->role));
        cs->reboot = true;
    }
    if (strcmp(cand->name, cur->name) != 0) {
        add_change(cs, "name", cur->name, cand->name);
    }
    if (strcmp(cand->ap_ssid, cur->ap_ssid) != 0) {
        add_change(cs, "ap_ssid", cur->ap_ssid, cand->ap_ssid);
        cs->reboot = true;
    }
    if (strcmp(cand->ap_pass, cur->ap_pass) != 0) {
        add_change(cs, "ap_pass", "********", "******** (new)");
        cs->reboot = true;
        cs->ap_pass_changed = true;
    }
    if (cand->ap_channel != cur->ap_channel) {
        snprintf(a, sizeof(a), "%u", cur->ap_channel);
        snprintf(z, sizeof(z), "%u", cand->ap_channel);
        add_change(cs, "ap_channel", a, z);
        cs->reboot = true;
    }
    if (cand->ap_max_conn != cur->ap_max_conn) {
        snprintf(a, sizeof(a), "%u", cur->ap_max_conn);
        snprintf(z, sizeof(z), "%u", cand->ap_max_conn);
        add_change(cs, "ap_max_conn", a, z);
        cs->reboot = true;
    }
    if (cand->ap_mgmt_off != cur->ap_mgmt_off) {
        add_change(cs, "ap_mgmt", cur->ap_mgmt_off ? "off" : "on", cand->ap_mgmt_off ? "off" : "on");
        cs->reboot = true;
    }
    if (memcmp(&cand->lora, &cur->lora, sizeof(cand->lora)) != 0 || cand->lora_profile != cur->lora_profile ||
        cand->duty_limit != cur->duty_limit) {
        lora_desc(cur, a, sizeof(a));
        lora_desc(cand, z, sizeof(z));
        add_change(cs, "lora", a, z);
        cs->radio = true;
        cs->lora_params = true;
    }
    if (cand->antenna_ok != cur->antenna_ok) {
        add_change(cs, "antenna", cur->antenna_ok ? "confirmed (TX on)" : "not confirmed (TX off)",
                   cand->antenna_ok ? "confirmed (TX on)" : "not confirmed (TX off)");
        cs->radio = true;
    }
    if (cand->ping_interval_s != cur->ping_interval_s) {
        snprintf(a, sizeof(a), "%u s", cur->ping_interval_s);
        snprintf(z, sizeof(z), "%u s", cand->ping_interval_s);
        add_change(cs, "ping_interval", a, z);
    }
    if (cand->beacon_interval_s != cur->beacon_interval_s) {
        snprintf(a, sizeof(a), "%u s", cur->beacon_interval_s);
        snprintf(z, sizeof(z), "%u s", cand->beacon_interval_s);
        add_change(cs, "beacon_interval", a, z);
    }
    return NULL;
}

static void add_after(cJSON *o, const app_config_t *cand, const change_set_t *cs)
{
    cJSON *after = cJSON_AddObjectToObject(o, "after");
    cJSON_AddStringToObject(after, "ssid", cand->ap_ssid);
    cJSON_AddStringToObject(after, "url", PORTAL_URL);
    cJSON_AddBoolToObject(after, "ap_pass_changed", cs->ap_pass_changed);
    cJSON_AddBoolToObject(after, "ap_on", !cand->ap_mgmt_off);
    cJSON_AddStringToObject(after, "role", role_name(cand->role));
}

// Confirmation timeout of apply-with-rollback; absent = default, out of range = error.
static const char *req_timeout(const cJSON *j, uint32_t *out)
{
    const char *err = NULL;
    long v;
    *out = SAFE_APPLY_DEFAULT_S;
    if (json_int(j, "timeout_s", SAFE_APPLY_MIN_S, SAFE_APPLY_MAX_S, &v, &err) < 0) {
        return err;
    }
    if (err == NULL && cJSON_GetObjectItemCaseSensitive(j, "timeout_s")) {
        *out = (uint32_t)v;
    }
    return NULL;
}

static esp_err_t apply_common(httpd_req_t *req, bool commit)
{
    REQUIRE_AUTH(req);
    cJSON *j = read_json(req);
    if (!j) {
        return ESP_OK;
    }
    app_config_t cur, cand;
    config_get(&cur);
    change_set_t cs = { .changes = cJSON_CreateArray() };
    const char *err = build_candidate(j, &cur, &cand, &cs);
    uint32_t timeout_s;
    if (!err) {
        err = req_timeout(j, &timeout_s);
    }
    cJSON_Delete(j);

    esp_err_t res;
    if (err) {
        cJSON_Delete(cs.changes);
        res = send_error(req, "400 Bad Request", err);
    } else if (cJSON_GetArraySize(cs.changes) == 0) {
        cJSON_Delete(cs.changes);
        res = send_error(req, "400 Bad Request", "nothing to change");
    } else if (!commit) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddItemToObject(o, "changes", cs.changes);
        cJSON_AddBoolToObject(o, "reboot", cs.reboot);
        cJSON_AddBoolToObject(o, "confirm", change_dangerous(&cs));
        cJSON_AddNumberToObject(o, "timeout_s", timeout_s);
        add_after(o, &cand, &cs);
        res = send_json(req, o);
    } else if (!change_dangerous(&cs)) {
        // Name, antenna confirmation, link intervals: no rollback needed.
        if (config_update(&cand) != ESP_OK) {
            cJSON_Delete(cs.changes);
            res = send_error(req, "500 Internal Server Error", "saving failed");
        } else {
            if (cs.radio) {
                link_radio_apply(&cand);
            }
            cJSON *o = cJSON_CreateObject();
            cJSON_AddBoolToObject(o, "ok", true);
            cJSON_AddItemToObject(o, "changes", cs.changes);
            cJSON_AddBoolToObject(o, "reboot", false);
            cJSON_AddBoolToObject(o, "confirm", false);
            add_after(o, &cand, &cs);
            res = send_json(req, o);
        }
    } else if (safe_apply_begin(&cand, timeout_s) != ESP_OK) {
        cJSON_Delete(cs.changes);
        res = send_error(req, "500 Internal Server Error", "saving failed");
    } else {
        if (!cs.reboot && cs.radio) {
            link_radio_apply(&cand);
        }
        cJSON *o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", true);
        cJSON_AddItemToObject(o, "changes", cs.changes);
        cJSON_AddBoolToObject(o, "reboot", cs.reboot);
        cJSON_AddBoolToObject(o, "confirm", true);
        cJSON_AddNumberToObject(o, "timeout_s", timeout_s);
        add_after(o, &cand, &cs);
        res = send_json(req, o);
        if (cs.reboot) {
            schedule_reboot();
        }
    }
    memset(&cur, 0, sizeof(cur));
    memset(&cand, 0, sizeof(cand));
    return res;
}

static esp_err_t h_apply_preview(httpd_req_t *req)
{
    return apply_common(req, false);
}

static esp_err_t h_apply(httpd_req_t *req)
{
    return apply_common(req, true);
}

static esp_err_t h_apply_confirm(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    if (safe_apply_confirm() != ESP_OK) {
        return send_error(req, "409 Conflict", "nothing to confirm");
    }
    return send_ok(req, false);
}

static esp_err_t h_apply_rollback(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    if (!safe_apply_has_lkg()) {
        return send_error(req, "404 Not Found", "no previous settings stored");
    }
    esp_err_t r = send_ok(req, true);
    vTaskDelay(pdMS_TO_TICKS(500));
    safe_apply_rollback("requested from the web UI");
    return r;
}

// ---------------------------------------------------------------- Wi-Fi uplink (verified)

static esp_err_t h_uplink(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    cJSON *j = read_json(req);
    if (!j) {
        return ESP_OK;
    }
    app_config_t c;
    config_get(&c);
    const char *ssid = json_str(j, "ssid");
    const char *pass = json_str(j, "pass");          // absent = keep the stored one
    bool clear = false;
    json_bool(j, "clear", &clear);
    esp_err_t res;

    if (clear) {
        c.sta_ssid[0] = c.sta_pass[0] = '\0';
        c.ap_mgmt_off = false;
        res = config_update(&c) == ESP_OK ? send_ok(req, true)
                                          : send_error(req, "500 Internal Server Error", "saving failed");
    } else if (!ssid || strlen(ssid) < 1 || strlen(ssid) > CFG_SSID_MAX) {
        res = send_error(req, "400 Bad Request", "SSID must be 1..32 characters");
    } else if (pass && pass[0] && (strlen(pass) < CFG_PASS_MIN || strlen(pass) > CFG_PASS_MAX)) {
        res = send_error(req, "400 Bad Request", "password must be empty (open network) or 8..64 characters");
    } else {
        char use_pass[CFG_PASS_MAX + 1];
        strlcpy(use_pass, pass ? pass : (strcmp(ssid, c.sta_ssid) == 0 ? c.sta_pass : ""), sizeof(use_pass));
        uint8_t reason = 0;
        sta_test_result_t t = wifi_mgr_test_sta(ssid, use_pass, STA_TEST_MS, &reason);
        if (t != STA_TEST_OK) {
            char msg[80];
            snprintf(msg, sizeof(msg), "not saved: %s (reason %u)", wifi_mgr_test_result_name(t), reason);
            res = send_error(req, "422 Unprocessable Entity", msg);
        } else {
            strlcpy(c.sta_ssid, ssid, sizeof(c.sta_ssid));
            strlcpy(c.sta_pass, use_pass, sizeof(c.sta_pass));
            res = config_update(&c) == ESP_OK ? send_ok(req, c.role == ROLE_SERVER)
                                              : send_error(req, "500 Internal Server Error", "saving failed");
            if (c.role == ROLE_SERVER) {
                schedule_reboot();   // reconnect with the verified credentials
            }
        }
        memset(use_pass, 0, sizeof(use_pass));
    }
    cJSON_Delete(j);
    memset(&c, 0, sizeof(c));
    return res;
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

// ---------------------------------------------------------------- first-run setup

static esp_err_t h_setup(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    app_config_t cur, cand;
    config_get(&cur);
    if (cur.setup_done) {
        // The wizard replaces everything incl. the web password: only on a fresh device
        // (first start or after a factory reset). Later changes go through /api/apply.
        memset(&cur, 0, sizeof(cur));
        return send_error(req, "403 Forbidden", "device is already set up: use the settings pages, or a factory reset to run the setup again");
    }
    cJSON *j = read_json(req);
    if (!j) {
        memset(&cur, 0, sizeof(cur));
        return ESP_OK;
    }
    bool skip = false;
    json_bool(j, "skip", &skip);
    esp_err_t res;

    if (skip) {
        cur.setup_done = true;
        res = config_update(&cur) == ESP_OK ? send_ok(req, false)
                                            : send_error(req, "500 Internal Server Error", "saving failed");
        cJSON_Delete(j);
        memset(&cur, 0, sizeof(cur));
        return res;
    }

    change_set_t cs = { .changes = cJSON_CreateArray() };
    const char *err = build_candidate(j, &cur, &cand, &cs);
    const char *web_pass = json_str(j, "web_pass");
    if (!err && (!web_pass || strlen(web_pass) < CFG_PASS_MIN || strlen(web_pass) > CFG_PASS_MAX)) {
        err = "web password must be 8..64 characters";
    }
    if (!err && strlen(cand.ap_pass) < CFG_PASS_MIN) {
        err = "AP password must be 8..63 characters";
    }
    // Network key: generate or paste.
    bool gen = false;
    const cJSON *nk = cJSON_GetObjectItemCaseSensitive(j, "net_key");
    if (!err && cJSON_IsObject(nk)) {
        json_bool(nk, "generate", &gen);
        const char *hex = json_str(nk, "hex");
        if (gen) {
            esp_fill_random(cand.net_key, sizeof(cand.net_key));
            cand.net_key_set = true;
        } else if (hex && hex[0]) {
            if (!parse_key_hex(hex, cand.net_key)) {
                err = "network key must be 64 hex characters";
            } else {
                cand.net_key_set = true;
            }
        }
    }
    // Router uplink (SERVER): verified before anything is saved.
    const cJSON *up = cJSON_GetObjectItemCaseSensitive(j, "uplink");
    if (!err && cJSON_IsObject(up)) {
        const char *ssid = json_str(up, "ssid");
        const char *pass = json_str(up, "pass");
        if (ssid && ssid[0]) {
            uint8_t reason = 0;
            sta_test_result_t t = wifi_mgr_test_sta(ssid, pass ? pass : "", STA_TEST_MS, &reason);
            if (t != STA_TEST_OK) {
                static char msg[80];
                snprintf(msg, sizeof(msg), "router: %s (reason %u) — nothing was saved",
                         wifi_mgr_test_result_name(t), reason);
                err = msg;
            } else {
                strlcpy(cand.sta_ssid, ssid, sizeof(cand.sta_ssid));
                strlcpy(cand.sta_pass, pass ? pass : "", sizeof(cand.sta_pass));
            }
        }
    }
    uint32_t timeout_s;
    if (!err) {
        err = req_timeout(j, &timeout_s);
    }

    if (err) {
        res = send_error(req, "400 Bad Request", err);
    } else {
        config_hash_web_password(&cand, web_pass);
        cand.setup_done = true;
        if (safe_apply_begin(&cand, timeout_s) != ESP_OK) {
            res = send_error(req, "500 Internal Server Error", "saving failed");
        } else {
            config_discard_backup();
            web_logout_all();
            cJSON *o = cJSON_CreateObject();
            cJSON_AddBoolToObject(o, "ok", true);
            cJSON_AddNumberToObject(o, "timeout_s", timeout_s);
            add_after(o, &cand, &cs);
            res = send_json(req, o);
            schedule_reboot();
        }
    }
    cJSON_Delete(cs.changes);
    cJSON_Delete(j);
    memset(&cur, 0, sizeof(cur));
    memset(&cand, 0, sizeof(cand));
    return res;
}

// ---------------------------------------------------------------- link (stage 2)

static esp_err_t h_link_test(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    cJSON *j = read_json(req);
    if (!j) {
        return ESP_OK;
    }
    long count = 1, size = LINK_PING_MIN_FRAME;
    const char *nerr = NULL;
    if (json_int(j, "count", 1, 500, &count, &nerr) < 0 || json_int(j, "size", LINK_PING_MIN_FRAME, 255, &size, &nerr) < 0) {
        cJSON_Delete(j);
        return send_error(req, "400 Bad Request", nerr);
    }
    cJSON_Delete(j);
    const char *why = NULL;
    if (link_test_start((uint16_t)count, (uint16_t)size, &why) != ESP_OK) {
        // invalid count/size is a bad request; busy, no peer, TX off are conflicts
        bool bad_arg = why && strstr(why, "must be");
        return send_error(req, bad_arg ? "400 Bad Request" : "409 Conflict", why ? why : "cannot start");
    }
    return send_ok(req, false);
}

static bool parse_mac_hex(const char *s, uint8_t mac[6])
{
    if (!s || strlen(s) != 12) {
        return false;
    }
    for (int i = 0; i < 6; i++) {
        int hi = hex_nibble(s[2 * i]), lo = hex_nibble(s[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        mac[i] = (uint8_t)(hi << 4 | lo);
    }
    return true;
}

// Favorites: devices this one will relay for (relay stage). Not dangerous: saved directly.
static esp_err_t h_favorite(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    cJSON *j = read_json(req);
    if (!j) {
        return ESP_OK;
    }
    uint8_t mac[6];
    bool fav = true;
    bool ok_id = parse_mac_hex(json_str(j, "id"), mac);
    json_bool(j, "fav", &fav);
    cJSON_Delete(j);
    if (!ok_id) {
        return send_error(req, "400 Bad Request", "id must be 12 hex characters");
    }
    app_config_t c;
    config_get(&c);
    int idx = -1;
    for (int i = 0; i < c.fav_count && i < CFG_FAV_MAX; i++) {
        if (memcmp(c.favorites[i], mac, 6) == 0) {
            idx = i;
        }
    }
    esp_err_t res;
    if (fav && idx < 0 && c.fav_count >= CFG_FAV_MAX) {
        res = send_error(req, "409 Conflict", "favorites list is full (16)");
    } else {
        if (fav && idx < 0) {
            memcpy(c.favorites[c.fav_count++], mac, 6);
        } else if (!fav && idx >= 0) {
            memmove(c.favorites[idx], c.favorites[idx + 1], (size_t)(c.fav_count - idx - 1) * 6);
            c.fav_count--;
            memset(c.favorites[c.fav_count], 0, 6);
        }
        res = config_update(&c) == ESP_OK ? send_ok(req, false)
                                          : send_error(req, "500 Internal Server Error", "saving failed");
    }
    memset(&c, 0, sizeof(c));
    return res;
}

// ---------------------------------------------------------------- survey

static esp_err_t h_survey_set(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    cJSON *j = read_json(req);
    if (!j) {
        return ESP_OK;
    }
    app_config_t c;
    config_get(&c);
    bool b;
    long v;
    const char *err = NULL;
    if (json_bool(j, "on", &b)) {
        c.survey_on = b;
    }
    if (json_int(j, "interval_s", 1, 255, &v, &err) == 1) {
        c.survey_interval_s = (uint8_t)v;
    }
    cJSON_Delete(j);
    esp_err_t res = err ? send_error(req, "400 Bad Request", err)
                        : config_update(&c) == ESP_OK ? send_ok(req, false)
                                                      : send_error(req, "500 Internal Server Error", "saving failed");
    memset(&c, 0, sizeof(c));
    return res;
}

static esp_err_t h_survey_mark(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    cJSON *j = read_json(req);
    if (!j) {
        return ESP_OK;
    }
    const char *note = json_str(j, "note");
    survey_mark(note ? note : "");
    cJSON_Delete(j);
    return send_ok(req, false);
}

// The browser sends its clock; the device has no RTC battery and no Internet on a CLIENT.
static esp_err_t h_time(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    cJSON *j = read_json(req);
    if (!j) {
        return ESP_OK;
    }
    double ms = 0;
    bool ok = json_num(j, "unix_ms", &ms) && ms > 1.7e12 && ms < 4.1e12;
    cJSON_Delete(j);
    if (!ok) {
        return send_error(req, "400 Bad Request", "unix_ms missing or implausible");
    }
    struct timeval now;
    gettimeofday(&now, NULL);
    double diff = ms / 1000.0 - (double)now.tv_sec;
    if (now.tv_sec < 1700000000 || diff > 5 || diff < -5) {
        struct timeval tv = { .tv_sec = (time_t)(ms / 1000), .tv_usec = (suseconds_t)((int64_t)ms % 1000) * 1000 };
        settimeofday(&tv, NULL);
        survey_log_time_synced();
        ESP_LOGI(TAG, "clock set from the browser");
    }
    return send_ok(req, false);
}

static esp_err_t chunk_out(void *ctx, const char *s, size_t n)
{
    return httpd_resp_send_chunk((httpd_req_t *)ctx, s, (ssize_t)n);
}

static esp_err_t h_survey_flash(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    char q[32] = "", fmt[8] = "csv";
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        httpd_query_key_value(q, "fmt", fmt, sizeof(fmt));
    }
    bool json = strcmp(fmt, "json") == 0;
    set_common_headers(req);
    httpd_resp_set_type(req, json ? "application/json" : "text/csv; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Disposition", json ? "attachment; filename=\"survey_flash.json\""
                                                        : "attachment; filename=\"survey_flash.csv\"");
    esp_err_t err = survey_log_export_flash(json, chunk_out, req);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "flash export failed: %s", esp_err_to_name(err));
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t h_survey_flash_clear(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    cJSON *j = read_json(req);
    if (!j) {
        return ESP_OK;
    }
    const char *c = json_str(j, "confirm");
    bool ok = c && strcmp(c, "CLEAR") == 0;
    cJSON_Delete(j);
    if (!ok) {
        return send_error(req, "400 Bad Request", "send {\"confirm\":\"CLEAR\"}");
    }
    return survey_log_clear_flash() == ESP_OK ? send_ok(req, false)
                                              : send_error(req, "500 Internal Server Error", "erase failed");
}

// SD file names: survey_*.csv, no path components.
static bool sd_name_ok(const char *n)
{
    size_t l = n ? strlen(n) : 0;
    if (l < 5 || l > 40 || strstr(n, "..") || strchr(n, '/') || strchr(n, '\\')) {
        return false;
    }
    return strcmp(n + l - 4, ".csv") == 0;
}

static esp_err_t h_sd_files(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    if (!sdcard_mounted()) {
        sdcard_mount();
    }
    cJSON *o = cJSON_CreateObject();
    sdcard_status_t st;
    sdcard_get_status(&st);
    cJSON_AddBoolToObject(o, "mounted", st.mounted);
    cJSON_AddNumberToObject(o, "total_mb", (double)(st.total_bytes >> 20));
    cJSON_AddNumberToObject(o, "free_mb", (double)(st.free_bytes >> 20));
    cJSON *arr = cJSON_AddArrayToObject(o, "files");
    DIR *d = st.mounted ? opendir(SURVEY_SD_DIR) : NULL;
    if (d) {
        struct dirent *e;
        int count = 0;
        while ((e = readdir(d)) && count < 200) {
            if (!sd_name_ok(e->d_name)) {
                continue;
            }
            char path[sizeof(SURVEY_SD_DIR) + 1 + sizeof(e->d_name)];
            snprintf(path, sizeof(path), SURVEY_SD_DIR "/%s", e->d_name);
            struct stat sb;
            cJSON *f = cJSON_CreateObject();
            cJSON_AddStringToObject(f, "name", e->d_name);
            cJSON_AddNumberToObject(f, "size", stat(path, &sb) == 0 ? (double)sb.st_size : 0);
            cJSON_AddItemToArray(arr, f);
            count++;
        }
        closedir(d);
    }
    return send_json(req, o);
}

static esp_err_t h_sd_file(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    char q[64] = "", name[48] = "";
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, "name", name, sizeof(name)) != ESP_OK || !sd_name_ok(name)) {
        return send_error(req, "400 Bad Request", "bad file name");
    }
    char path[80];
    snprintf(path, sizeof(path), SURVEY_SD_DIR "/%s", name);
    FILE *f = fopen(path, "r");
    if (!f) {
        return send_error(req, "404 Not Found", "file not found");
    }
    set_common_headers(req);
    httpd_resp_set_type(req, "text/csv; charset=utf-8");
    char cd[80];
    snprintf(cd, sizeof(cd), "attachment; filename=\"%s\"", name);
    httpd_resp_set_hdr(req, "Content-Disposition", cd);
    char *buf = malloc(1024);
    esp_err_t err = buf ? ESP_OK : ESP_ERR_NO_MEM;
    size_t n;
    while (err == ESP_OK && (n = fread(buf, 1, 1024, f)) > 0) {
        err = httpd_resp_send_chunk(req, buf, (ssize_t)n);
    }
    free(buf);
    fclose(f);
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t h_sd_delete(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    cJSON *j = read_json(req);
    if (!j) {
        return ESP_OK;
    }
    char name[48] = "";
    const char *n = json_str(j, "name");
    if (n) {
        strlcpy(name, n, sizeof(name));
    }
    cJSON_Delete(j);
    if (!sd_name_ok(name)) {
        return send_error(req, "400 Bad Request", "bad file name");
    }
    slog_status_t ls;
    survey_log_get_status(&ls);
    if (ls.backend == SLOG_SD && strcmp(ls.sd_file, name) == 0) {
        return send_error(req, "409 Conflict", "this file is being written: stop the survey first");
    }
    char path[80];
    snprintf(path, sizeof(path), SURVEY_SD_DIR "/%s", name);
    return unlink(path) == 0 ? send_ok(req, false) : send_error(req, "404 Not Found", "file not found");
}

// ---------------------------------------------------------------- security

static esp_err_t h_password(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    cJSON *j = read_json(req);
    if (!j) {
        return ESP_OK;
    }
    uint32_t wait = auth_wait_s(req);
    if (wait) {
        cJSON_Delete(j);
        return send_locked(req, wait);
    }
    const char *cur = json_str(j, "current");
    const char *nw = json_str(j, "new");
    esp_err_t res;
    bool cur_ok = password_ok(cur);
    auth_result(req, cur_ok);
    if (!cur_ok) {
        res = send_error(req, "403 Forbidden", "current password is wrong");
    } else if (!nw || strlen(nw) < CFG_PASS_MIN || strlen(nw) > CFG_PASS_MAX || !printable(nw)) {
        res = send_error(req, "400 Bad Request", "new password must be 8..64 printable characters");
    } else if (config_set_web_password(nw) != ESP_OK) {
        res = send_error(req, "500 Internal Server Error", "save failed");
    } else {
        web_logout_all();   // every session must log in again
        res = send_ok(req, false);
    }
    cJSON_Delete(j);
    return res;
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
        if (!parse_key_hex(key_hex, c.net_key)) {
            err = "key must be 64 hex characters";
        } else {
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
    uint32_t wait = auth_wait_s(req);
    if (wait) {
        cJSON_Delete(j);
        return send_locked(req, wait);
    }
    bool ok = password_ok(json_str(j, "password"));
    cJSON_Delete(j);
    auth_result(req, ok);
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

// ---------------------------------------------------------------- system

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
    if (config_factory_reset("factory reset from the web UI") != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "erase failed");
    }
    ESP_LOGW(TAG, "factory reset from web UI");
    esp_err_t res = send_ok(req, true);
    schedule_reboot();
    return res;
}

// ---------------------------------------------------------------- settings backup

// Restores the settings kept before a factory reset. Only before the setup is done again,
// like /api/setup: on a configured device the current settings win.
static esp_err_t h_restore_backup(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    app_config_t c;
    config_get(&c);
    bool done = c.setup_done;
    memset(&c, 0, sizeof(c));
    if (done) {
        return send_error(req, "403 Forbidden", "device is already set up");
    }
    esp_err_t err = config_restore_backup();
    if (err == ESP_ERR_NOT_FOUND) {
        return send_error(req, "404 Not Found", "no settings backup stored");
    }
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "backup unreadable");
    }
    web_logout_all();
    schedule_reboot();
    return send_ok(req, true);
}

// Discards a backup / a rescued raw copy of the settings storage (re-enables the flash journal).
static esp_err_t h_discard_backup(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    bool rescued = config_nvs_rescued();
    if (config_discard_backup() != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "discard failed");
    }
    if (rescued) {
        schedule_reboot();   // the survey journal takes its partition back
    }
    return send_ok(req, rescued);
}

// ---------------------------------------------------------------- core dump

static esp_err_t h_coredump(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    coredump_info_t cd;
    coredump_get(&cd);
    if (!cd.present) {
        return send_error(req, "404 Not Found", "no core dump stored");
    }
    set_common_headers(req);
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"coredump.elf\"");
    static uint8_t buf[1024];   // httpd handlers run one at a time
    for (uint32_t off = 0; off < cd.size;) {
        size_t n = cd.size - off > sizeof(buf) ? sizeof(buf) : cd.size - off;
        if (coredump_read(off, buf, n) != ESP_OK || httpd_resp_send_chunk(req, (const char *)buf, n) != ESP_OK) {
            httpd_resp_send_chunk(req, NULL, 0);
            return ESP_FAIL;
        }
        off += n;
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t h_coredump_erase(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    return coredump_erase() == ESP_OK ? send_ok(req, false) : send_error(req, "500 Internal Server Error", "erase failed");
}

// ---------------------------------------------------------------- WebSocket

static void ws_remove_fd(int fd)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < MAX_WS_CLIENTS; i++) {
        if (s_ws_fds[i] == fd) {
            s_ws_fds[i] = -1;
            memset(s_ws_tok[i], 0, sizeof(s_ws_tok[i]));
        }
    }
    xSemaphoreGive(s_lock);
}

static void on_sock_close(httpd_handle_t hd, int fd)
{
    ws_remove_fd(fd);
    close(fd);
}

// Runs before the 101 answer: without a valid session the upgrade is refused with 401.
static esp_err_t ws_pre_handshake(httpd_req_t *req)
{
    if (!session_valid(req)) {
        send_error(req, "401 Unauthorized", "login required");
        return ESP_FAIL;
    }
    return ESP_OK;
}

// After the 101 answer (ESP-IDF 6 does not call the URI handler for the handshake):
// remember the socket and its session for the status push.
static esp_err_t ws_post_handshake(httpd_req_t *req)
{
    char token[TOKEN_HEX_LEN + 1] = { 0 };
    size_t tlen = sizeof(token);
    if (httpd_req_get_cookie_val(req, "sid", token, &tlen) != ESP_OK) {
        return ESP_FAIL;
    }
    int fd = httpd_req_to_sockfd(req);
    bool added = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < MAX_WS_CLIENTS && !added; i++) {
        if (s_ws_fds[i] < 0) {
            s_ws_fds[i] = fd;
            strlcpy(s_ws_tok[i], token, sizeof(s_ws_tok[i]));
            added = true;
        }
    }
    xSemaphoreGive(s_lock);
    return added ? ESP_OK : ESP_FAIL;
}

static esp_err_t h_ws(httpd_req_t *req)
{
    if (req->method == HTTP_GET) {
        return ESP_OK;   // not called for the handshake in ESP-IDF 6; kept for older versions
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
    ws_close_invalid();   // expired / logged-out sessions get nothing more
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
    cfg.max_uri_handlers = 56;
    cfg.lru_purge_enable = true;
    cfg.close_fn = on_sock_close;
    cfg.recv_wait_timeout = 10;
    cfg.send_wait_timeout = 10;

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
        { .uri = "/api/apply/preview",        .method = HTTP_POST, .handler = h_apply_preview },
        { .uri = "/api/apply",                .method = HTTP_POST, .handler = h_apply },
        { .uri = "/api/apply/confirm",        .method = HTTP_POST, .handler = h_apply_confirm },
        { .uri = "/api/apply/rollback",       .method = HTTP_POST, .handler = h_apply_rollback },
        { .uri = "/api/wifi/uplink",          .method = HTTP_POST, .handler = h_uplink },
        { .uri = "/api/wifi/scan",            .method = HTTP_GET,  .handler = h_scan },
        { .uri = "/api/setup",                .method = HTTP_POST, .handler = h_setup },
        { .uri = "/api/security/password",    .method = HTTP_POST, .handler = h_password },
        { .uri = "/api/security/netkey",      .method = HTTP_POST, .handler = h_netkey },
        { .uri = "/api/security/netkey/show", .method = HTTP_POST, .handler = h_netkey_show },
        { .uri = "/api/system/reboot",        .method = HTTP_POST, .handler = h_reboot },
        { .uri = "/api/system/factory-reset", .method = HTTP_POST, .handler = h_factory_reset },
        { .uri = "/api/system/coredump",     .method = HTTP_GET,  .handler = h_coredump },
        { .uri = "/api/setup/restore",       .method = HTTP_POST, .handler = h_restore_backup },
        { .uri = "/api/system/backup/discard", .method = HTTP_POST, .handler = h_discard_backup },
        { .uri = "/api/system/coredump/erase", .method = HTTP_POST, .handler = h_coredump_erase },
        { .uri = "/api/link/test",            .method = HTTP_POST, .handler = h_link_test },
        { .uri = "/api/neighbours/favorite",  .method = HTTP_POST, .handler = h_favorite },
        { .uri = "/api/survey",               .method = HTTP_POST, .handler = h_survey_set },
        { .uri = "/api/survey/mark",          .method = HTTP_POST, .handler = h_survey_mark },
        { .uri = "/api/survey/flash",         .method = HTTP_GET,  .handler = h_survey_flash },
        { .uri = "/api/survey/flash/clear",   .method = HTTP_POST, .handler = h_survey_flash_clear },
        { .uri = "/api/sd/files",             .method = HTTP_GET,  .handler = h_sd_files },
        { .uri = "/api/sd/file",              .method = HTTP_GET,  .handler = h_sd_file },
        { .uri = "/api/sd/delete",            .method = HTTP_POST, .handler = h_sd_delete },
        { .uri = "/api/time",                 .method = HTTP_POST, .handler = h_time },
        { .uri = "/ws",                       .method = HTTP_GET,  .handler = h_ws, .is_websocket = true,
          .ws_pre_handshake_cb = ws_pre_handshake, .ws_post_handshake_cb = ws_post_handshake },
        // Captive portal
        { .uri = "/captive-portal/api",       .method = HTTP_GET,  .handler = h_portal_api },
        { .uri = "/generate_204",             .method = HTTP_GET,  .handler = h_probe },   // Android
        { .uri = "/gen_204",                  .method = HTTP_GET,  .handler = h_probe },   // Android
        { .uri = "/hotspot-detect.html",      .method = HTTP_GET,  .handler = h_probe },   // Apple
        { .uri = "/library/test/success.html",.method = HTTP_GET,  .handler = h_probe },   // Apple
        { .uri = "/connecttest.txt",          .method = HTTP_GET,  .handler = h_probe },   // Windows
        { .uri = "/ncsi.txt",                 .method = HTTP_GET,  .handler = h_probe },   // Windows
        { .uri = "/redirect",                 .method = HTTP_GET,  .handler = h_probe },   // Windows
        { .uri = "/check_network_status.txt", .method = HTTP_GET,  .handler = h_probe },   // GNOME/NM
        { .uri = "/canonical.html",           .method = HTTP_GET,  .handler = h_probe },   // Firefox
        { .uri = "/success.txt",              .method = HTTP_GET,  .handler = h_probe },   // Firefox
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        err = httpd_register_uri_handler(s_server, &uris[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "register %s failed: %s", uris[i].uri, esp_err_to_name(err));
            return err;
        }
    }
    httpd_register_err_handler(s_server, HTTPD_404_NOT_FOUND, h_not_found);
    ESP_LOGI(TAG, "web UI started on port %d, captive portal on", cfg.server_port);
    return ESP_OK;
}
