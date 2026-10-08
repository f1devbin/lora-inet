#include "sdcard.h"

#include <string.h>

#include "driver/gpio.h"
#include "driver/sdspi_host.h"
#include "driver/spi_common.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "ff.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "hw/board.h"
#include "sdmmc_cmd.h"

static const char *TAG = "sdcard";

#define SD_HOST      SPI2_HOST
#define SD_FREQ_KHZ  10000          // plenty for logging, tolerant of long traces / cheap cards

static SemaphoreHandle_t s_lock;
static bool              s_bus_ok;
static sdmmc_card_t     *s_card;
static sdcard_status_t   s_st;
static int64_t           s_info_us;   // last free-space query (slow on large cards)

esp_err_t sdcard_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        return ESP_ERR_NO_MEM;
    }
    // MISO (GPIO2) and MOSI (GPIO15) are strapping pins; the card's pull-ups take over once
    // powered, the internal pull-ups help when the card is missing or slow to start.
    gpio_set_pull_mode(PIN_SD_MISO, GPIO_PULLUP_ONLY);
    gpio_set_pull_mode(PIN_SD_MOSI, GPIO_PULLUP_ONLY);

    const spi_bus_config_t bus = {
        .mosi_io_num = PIN_SD_MOSI,
        .miso_io_num = PIN_SD_MISO,
        .sclk_io_num = PIN_SD_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4096,
    };
    esp_err_t err = spi_bus_initialize(SD_HOST, &bus, SPI_DMA_CH2);   // LoRa (SPI3) uses CH1
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SPI bus init failed: %s", esp_err_to_name(err));
        return err;
    }
    s_bus_ok = true;
    err = sdcard_mount();
    if (err != ESP_OK) {
        ESP_LOGI(TAG, "no SD card (%s)", esp_err_to_name(err));
    }
    return ESP_OK;
}

esp_err_t sdcard_mount(void)
{
    if (!s_bus_ok) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_card) {
        xSemaphoreGive(s_lock);
        return ESP_OK;
    }
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SD_HOST;
    host.max_freq_khz = SD_FREQ_KHZ;
    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.gpio_cs = PIN_SD_CS;
    slot.host_id = SD_HOST;
    const esp_vfs_fat_mount_config_t mcfg = {
        .format_if_mount_failed = false,   // never format the user's card
        .max_files = 3,
        .allocation_unit_size = 16 * 1024,
    };
    esp_err_t err = esp_vfs_fat_sdspi_mount(SDCARD_MOUNT, &host, &slot, &mcfg, &s_card);
    if (err != ESP_OK) {
        s_card = NULL;
        s_st.errors++;
    } else {
        s_st.mounts++;
        s_st.mounted = true;
        strlcpy(s_st.type, (s_card->ocr & (1u << 30)) ? "SDHC" : "SDSC", sizeof(s_st.type));
        ESP_LOGI(TAG, "mounted %s, %llu MB", s_st.type,
                 (unsigned long long)((uint64_t)s_card->csd.capacity * s_card->csd.sector_size / (1024 * 1024)));
    }
    xSemaphoreGive(s_lock);
    return err;
}

void sdcard_unmount(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_card) {
        esp_vfs_fat_sdcard_unmount(SDCARD_MOUNT, s_card);
        s_card = NULL;
    }
    s_st.mounted = false;
    s_st.total_bytes = s_st.free_bytes = 0;
    s_info_us = 0;
    xSemaphoreGive(s_lock);
}

bool sdcard_mounted(void)
{
    return s_card != NULL;
}

void sdcard_get_status(sdcard_status_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int64_t now = esp_timer_get_time();
    if (s_card && (s_info_us == 0 || now - s_info_us > 10000000)) {
        uint64_t total = 0, free_b = 0;
        if (esp_vfs_fat_info(SDCARD_MOUNT, &total, &free_b) == ESP_OK) {
            s_st.total_bytes = total;
            s_st.free_bytes = free_b;
        }
        s_info_us = now;
    }
    *out = s_st;
    xSemaphoreGive(s_lock);
}
