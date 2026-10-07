#include "recovery.h"

#include <string.h>

#include "bootloader_random.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs.h"

static const char *TAG = "recovery";

#define REC_NS   "recovery"
#define REC_KEY  "pass"

static char               s_pass[RECOVERY_PASS_LEN + 1];
static bool               s_active;
static int64_t            s_end_us;
static esp_timer_handle_t s_timer;

static void generate(char *out, size_t len)
{
    static const char alphabet[] = "abcdefghjkmnpqrstuvwxyz23456789";
    const size_t n = sizeof(alphabet) - 1;
    bootloader_random_enable();   // called before Wi-Fi starts
    for (size_t i = 0; i < len; i++) {
        uint32_t r;
        do {
            r = esp_random() & 0xFF;
        } while (r >= 256 - (256 % n));
        out[i] = alphabet[r % n];
    }
    bootloader_random_disable();
    out[len] = '\0';
}

esp_err_t recovery_init(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(REC_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    size_t len = sizeof(s_pass);
    if (nvs_get_str(h, REC_KEY, s_pass, &len) != ESP_OK || strlen(s_pass) != RECOVERY_PASS_LEN) {
        generate(s_pass, RECOVERY_PASS_LEN);
        err = nvs_set_str(h, REC_KEY, s_pass);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        ESP_LOGI(TAG, "new recovery password generated for this board");
    }
    nvs_close(h);
    return err;
}

static void end_cb(void *arg)
{
    ESP_LOGW(TAG, "recovery period over, rebooting into normal mode");
    esp_restart();
}

void recovery_start(void)
{
    s_active = true;
    s_end_us = esp_timer_get_time() + (int64_t)RECOVERY_DURATION_S * 1000000;
    const esp_timer_create_args_t a = { .callback = end_cb, .name = "recovery" };
    if (esp_timer_create(&a, &s_timer) == ESP_OK) {
        esp_timer_start_once(s_timer, (uint64_t)RECOVERY_DURATION_S * 1000000);
    }
    ESP_LOGW(TAG, "RECOVERY MODE for %d min: management AP with the recovery password "
                  "(OLED / serial 'appass show'), web login accepts it too", RECOVERY_DURATION_S / 60);
}

bool recovery_active(void)
{
    return s_active;
}

uint32_t recovery_remaining_s(void)
{
    if (!s_active) {
        return 0;
    }
    int64_t left = (s_end_us - esp_timer_get_time()) / 1000000;
    return left > 0 ? (uint32_t)left : 0;
}

const char *recovery_password(void)
{
    return s_pass;
}
