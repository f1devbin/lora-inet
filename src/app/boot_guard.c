#include "boot_guard.h"

#include "app/config.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs.h"

static const char *TAG = "boot_guard";

#define GUARD_NS  "guard"
#define GUARD_KEY "rapid"

static esp_timer_handle_t s_timer;

static void write_count(uint8_t v)
{
    nvs_handle_t h;
    if (nvs_open(GUARD_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    if (nvs_set_u8(h, GUARD_KEY, v) == ESP_OK) {
        nvs_commit(h);
    }
    nvs_close(h);
}

static uint8_t read_count(void)
{
    nvs_handle_t h;
    uint8_t v = 0;
    if (nvs_open(GUARD_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, GUARD_KEY, &v);
        nvs_close(h);
    }
    return v;
}

boot_mode_t boot_guard_check(uint32_t bat_mv)
{
    esp_reset_reason_t reason = esp_reset_reason();
    // Only user-triggered resets count: power cycling or the EN/RESET button.
    // Crash loops (panic/WDT) and software restarts do not.
    if (reason != ESP_RST_POWERON && reason != ESP_RST_EXT) {
        write_count(0);
        return BOOT_NORMAL;
    }

    // Battery present (2.5..4.3 V reads as a cell) and low: power-ons come from the battery,
    // not from the user. Without a battery the charger output (~4.2 V) is measured.
    if (bat_mv >= 2500 && bat_mv < BOOT_GUARD_MIN_MV) {
        write_count(0);
        ESP_LOGW(TAG, "power-on with low battery (%lu mV): not counted as a quick reset", (unsigned long)bat_mv);
        return BOOT_NORMAL;
    }
    uint8_t count = read_count() + 1;
    ESP_LOGI(TAG, "quick reset %u (recovery at %u, factory reset at %u)", count, BOOT_GUARD_RECOVERY,
             BOOT_GUARD_RESETS);
    if (count >= BOOT_GUARD_RESETS) {
        write_count(0);
        ESP_LOGW(TAG, "%u quick resets: FACTORY RESET", count);
        char why[80];
        if (bat_mv >= 2500 && bat_mv <= 4300) {
            snprintf(why, sizeof(why), "%u quick power-on / RESET presses (battery %.2f V)", count, bat_mv / 1000.0);
        } else {
            snprintf(why, sizeof(why), "%u quick power-on / RESET presses", count);
        }
        esp_err_t err = config_factory_reset(why);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "factory reset failed: %s", esp_err_to_name(err));
        }
        return BOOT_FACTORY_RESET;
    }
    write_count(count);   // keeps counting: two more quick resets lead to a factory reset
    if (count == BOOT_GUARD_RECOVERY || count == BOOT_GUARD_RECOVERY + 1) {
        ESP_LOGW(TAG, "%u quick resets: RECOVERY MODE", count);
        return BOOT_RECOVERY;
    }
    return BOOT_NORMAL;
}

static void clear_cb(void *arg)
{
    write_count(0);
    ESP_LOGI(TAG, "uptime stable, quick-reset counter cleared");
}

void boot_guard_arm_clear(void)
{
    const esp_timer_create_args_t args = {
        .callback = clear_cb,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "boot_guard",
    };
    if (esp_timer_create(&args, &s_timer) == ESP_OK) {
        esp_timer_start_once(s_timer, (uint64_t)BOOT_GUARD_STABLE_MS * 1000);
    }
}
