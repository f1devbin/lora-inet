#include "coredump.h"

#include <string.h>

#include "esp_core_dump.h"
#include "esp_flash.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "coredump";

static SemaphoreHandle_t s_lock;
static coredump_info_t   s_info;
static size_t            s_addr;

static void check_locked(void)
{
    memset(&s_info, 0, sizeof(s_info));
    s_addr = 0;
    size_t addr = 0, size = 0;
    if (esp_core_dump_image_check() != ESP_OK || esp_core_dump_image_get(&addr, &size) != ESP_OK) {
        return;
    }
    s_info.present = true;
    s_info.size = (uint32_t)size;
    s_addr = addr;
    if (esp_core_dump_get_panic_reason(s_info.reason, sizeof(s_info.reason)) != ESP_OK) {
        s_info.reason[0] = '\0';
    }
}

void coredump_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    check_locked();
    if (s_info.present) {
        ESP_LOGW(TAG, "core dump of an earlier crash stored (%lu B): %s", (unsigned long)s_info.size,
                 s_info.reason[0] ? s_info.reason : "reason unknown");
    }
    xSemaphoreGive(s_lock);
}

void coredump_get(coredump_info_t *out)
{
    if (!s_lock) {
        memset(out, 0, sizeof(*out));
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_info;
    xSemaphoreGive(s_lock);
}

esp_err_t coredump_erase(void)
{
    if (!s_lock) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = esp_core_dump_image_erase();
    check_locked();
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t coredump_read(uint32_t offset, void *buf, size_t len)
{
    if (!s_lock) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (s_info.present && offset <= s_info.size && len <= s_info.size - offset) {
        err = esp_flash_read(NULL, buf, s_addr + offset, len);
    } else if (s_info.present) {
        err = ESP_ERR_INVALID_SIZE;
    }
    xSemaphoreGive(s_lock);
    return err;
}
