#include "safe_apply.h"

#include <stdlib.h>
#include <string.h>

#include "app/config_migrate.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "safe_apply";

#define NS        "apply"
#define K_LKG     "lkg"
#define K_PEND    "pend"
#define K_TMO     "tmo"
#define K_BOOTS   "boots"

static esp_timer_handle_t s_timer;
static bool               s_pending;
static int64_t            s_deadline_us;

static void set_pending(bool pending, uint32_t timeout_s, uint8_t boots)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_u8(h, K_PEND, pending);
    nvs_set_u32(h, K_TMO, timeout_s);
    nvs_set_u8(h, K_BOOTS, boots);
    nvs_commit(h);
    nvs_close(h);
}

static void timer_cb(void *arg)
{
    safe_apply_rollback("not confirmed in time");
}

static void start_timer(uint32_t timeout_s)
{
    if (!s_timer) {
        const esp_timer_create_args_t a = { .callback = timer_cb, .dispatch_method = ESP_TIMER_TASK,
                                            .name = "safe_apply" };
        if (esp_timer_create(&a, &s_timer) != ESP_OK) {
            return;
        }
    }
    esp_timer_stop(s_timer);
    esp_timer_start_once(s_timer, (uint64_t)timeout_s * 1000000);
    s_pending = true;
    s_deadline_us = esp_timer_get_time() + (int64_t)timeout_s * 1000000;
}

void safe_apply_boot(void)
{
    nvs_handle_t h;
    uint8_t pend = 0, boots = 0;
    uint32_t tmo = SAFE_APPLY_DEFAULT_S;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    nvs_get_u8(h, K_PEND, &pend);
    nvs_get_u32(h, K_TMO, &tmo);
    nvs_get_u8(h, K_BOOTS, &boots);
    nvs_close(h);
    if (!pend) {
        return;
    }
    boots++;
    if (boots > SAFE_APPLY_MAX_BOOTS) {
        safe_apply_rollback("too many reboots while waiting for confirmation");
        return;
    }
    set_pending(true, tmo, boots);
    start_timer(tmo);
    ESP_LOGW(TAG, "changes pending confirmation: rollback in %lu s unless confirmed (boot %u/%u)",
             (unsigned long)tmo, boots, SAFE_APPLY_MAX_BOOTS);
}

esp_err_t safe_apply_begin(const app_config_t *next, uint32_t timeout_s)
{
    if (timeout_s < SAFE_APPLY_MIN_S || timeout_s > SAFE_APPLY_MAX_S) {
        timeout_s = SAFE_APPLY_DEFAULT_S;
    }
    // If a change is already pending, keep the older last_known_good: it is the one that worked.
    if (!s_pending) {
        app_config_t cur;
        config_get(&cur);
        uint8_t *blob = malloc(config_blob_size());
        if (!blob) {
            memset(&cur, 0, sizeof(cur));
            return ESP_ERR_NO_MEM;
        }
        size_t len = config_encode(&cur, blob, config_blob_size());
        memset(&cur, 0, sizeof(cur));
        nvs_handle_t h;
        esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
        if (err == ESP_OK) {
            err = nvs_set_blob(h, K_LKG, blob, len);
            if (err == ESP_OK) {
                err = nvs_commit(h);
            }
            nvs_close(h);
        }
        memset(blob, 0, len);
        free(blob);
        if (err != ESP_OK) {
            return err;
        }
    }
    set_pending(true, timeout_s, 0);
    esp_err_t err = config_update(next);
    if (err != ESP_OK) {
        set_pending(false, timeout_s, 0);
        return err;
    }
    start_timer(timeout_s);
    ESP_LOGW(TAG, "settings applied, confirm within %lu s or they are rolled back", (unsigned long)timeout_s);
    return ESP_OK;
}

esp_err_t safe_apply_confirm(void)
{
    if (!s_pending) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_timer) {
        esp_timer_stop(s_timer);
    }
    s_pending = false;
    set_pending(false, SAFE_APPLY_DEFAULT_S, 0);
    ESP_LOGI(TAG, "changes confirmed (previous settings kept for 'config rollback')");
    return ESP_OK;
}

esp_err_t safe_apply_rollback(const char *reason)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }
    size_t len = 0;
    esp_err_t err = nvs_get_blob(h, K_LKG, NULL, &len);
    uint8_t *blob = err == ESP_OK && len ? malloc(len) : NULL;
    if (blob) {
        err = nvs_get_blob(h, K_LKG, blob, &len);
    }
    nvs_close(h);
    if (!blob || err != ESP_OK) {
        free(blob);
        return ESP_ERR_NOT_FOUND;
    }
    app_config_t lkg;
    cfg_decode_result_t res = config_decode(blob, len, &lkg, NULL);
    memset(blob, 0, len);
    free(blob);
    if (res != CFG_DECODE_CURRENT && res != CFG_DECODE_MIGRATED) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    ESP_LOGW(TAG, "ROLLBACK to last known good settings: %s", reason);
    err = config_replace(&lkg);
    memset(&lkg, 0, sizeof(lkg));
    if (err != ESP_OK) {
        return err;
    }
    s_pending = false;
    set_pending(false, SAFE_APPLY_DEFAULT_S, 0);
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
    return ESP_OK;
}

bool safe_apply_pending(uint32_t *remaining_s)
{
    if (remaining_s) {
        int64_t left = s_pending ? (s_deadline_us - esp_timer_get_time()) / 1000000 : 0;
        *remaining_s = left > 0 ? (uint32_t)left : 0;
    }
    return s_pending;
}

bool safe_apply_has_lkg(void)
{
    nvs_handle_t h;
    size_t len = 0;
    bool ok = false;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        ok = nvs_get_blob(h, K_LKG, NULL, &len) == ESP_OK && len > 0;
        nvs_close(h);
    }
    return ok;
}
