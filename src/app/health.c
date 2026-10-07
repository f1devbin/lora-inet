#include "health.h"

#include <stdio.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "health";

#define HEALTH_MIN_FREE_HEAP  (40 * 1024)

static const char *const s_names[HEALTH_COUNT] = { "config", "crypto", "radio", "wifi-ap", "web" };
static volatile bool     s_ok[HEALTH_COUNT];
static const char       *s_state = "not checked";

void health_set(health_item_t item, bool ok)
{
    if (item < HEALTH_COUNT) {
        s_ok[item] = ok;
    }
}

const char *health_state(void)
{
    return s_state;
}

static bool all_ok(void)
{
    bool ok = true;
    for (int i = 0; i < HEALTH_COUNT; i++) {
        if (!s_ok[i]) {
            ESP_LOGE(TAG, "self-check failed: %s", s_names[i]);
            ok = false;
        }
    }
    if (esp_get_free_heap_size() < HEALTH_MIN_FREE_HEAP) {
        ESP_LOGE(TAG, "self-check failed: free heap %u < %u", (unsigned)esp_get_free_heap_size(),
                 HEALTH_MIN_FREE_HEAP);
        ok = false;
    }
    return ok;
}

static void health_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(HEALTH_STABLE_MS));
    if (all_ok()) {
        esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
        s_state = err == ESP_OK ? "valid (self-check passed)" : "self-check passed, mark valid FAILED";
        ESP_LOGI(TAG, "new firmware confirmed: %s", s_state);
    } else if (esp_ota_check_rollback_is_possible()) {
        s_state = "self-check failed: rolling back";
        ESP_LOGE(TAG, "self-check failed, rolling back to the previous firmware");
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_ota_mark_app_invalid_rollback_and_reboot();   // does not return on success
        s_state = "self-check failed, rollback FAILED";
    } else {
        // No valid previous image (e.g. first install by USB): keep running.
        esp_ota_mark_app_valid_cancel_rollback();
        s_state = "self-check failed, no previous image to roll back to";
        ESP_LOGE(TAG, "%s", s_state);
    }
    vTaskDelete(NULL);
}

void health_start(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t st;
    if (esp_ota_get_state_partition(running, &st) != ESP_OK || st != ESP_OTA_IMG_PENDING_VERIFY) {
        s_state = "valid";
        // Checks still run for the log/UI, without rollback consequences.
        bool ok = true;
        for (int i = 0; i < HEALTH_COUNT; i++) {
            ok &= s_ok[i];
        }
        if (!ok) {
            all_ok();   // logs which item failed
            s_state = "running with failed self-check items";
        }
        return;
    }
    s_state = "pending verify";
    ESP_LOGW(TAG, "new firmware pending verification: confirming after %d s if all checks pass",
             HEALTH_STABLE_MS / 1000);
    xTaskCreate(health_task, "health", 3072, NULL, 2, NULL);
}
