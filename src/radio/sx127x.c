#include "sx127x.h"

#include <string.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hw/board.h"

static const char *TAG = "sx127x";

// Registers (LoRa mode)
#define REG_FIFO            0x00
#define REG_OP_MODE         0x01
#define REG_FRF_MSB         0x06
#define REG_FRF_MID         0x07
#define REG_FRF_LSB         0x08
#define REG_PA_CONFIG       0x09
#define REG_OCP             0x0B
#define REG_LNA             0x0C
#define REG_FIFO_ADDR_PTR   0x0D
#define REG_FIFO_TX_BASE    0x0E
#define REG_FIFO_RX_BASE    0x0F
#define REG_FIFO_RX_CURRENT 0x10
#define REG_IRQ_FLAGS       0x12
#define REG_RX_NB_BYTES     0x13
#define REG_MODEM_STAT      0x18
#define REG_PKT_SNR         0x19
#define REG_PKT_RSSI        0x1A
#define REG_HOP_CHANNEL     0x1C
#define REG_MODEM_CONFIG1   0x1D
#define REG_MODEM_CONFIG2   0x1E
#define REG_PREAMBLE_MSB    0x20
#define REG_PREAMBLE_LSB    0x21
#define REG_PAYLOAD_LENGTH  0x22
#define REG_MODEM_CONFIG3   0x26
#define REG_IF_FREQ2        0x2F
#define REG_IF_FREQ1        0x30
#define REG_DETECT_OPT      0x31
#define REG_HIGH_BW_OPT1    0x36
#define REG_DETECT_THRESH   0x37
#define REG_SYNC_WORD       0x39
#define REG_HIGH_BW_OPT2    0x3A
#define REG_DIO_MAPPING1    0x40
#define REG_VERSION         0x42
#define REG_PA_DAC          0x4D

// RegOpMode
#define OPMODE_LORA         0x80
#define OPMODE_LF           0x08   // LowFrequencyModeOn: band 2/3 registers (< 525 MHz)
#define MODE_SLEEP          0x00
#define MODE_STDBY          0x01
#define MODE_TX             0x03
#define MODE_RX_CONT        0x05

// RegDioMapping1: DIO0 = 00 RxDone, 01 TxDone
#define DIO0_RX_DONE        0x00
#define DIO0_TX_DONE        0x40

#define SPI_CLOCK_HZ        8000000   // SX127x max 10 MHz

static spi_device_handle_t s_spi;
static SemaphoreHandle_t   s_lock;
static sx127x_info_t       s_info;
static uint8_t             s_burst_tx[LORA_MAX_PAYLOAD + 1];
static uint8_t             s_burst_rx[LORA_MAX_PAYLOAD + 1];

static uint8_t reg_read(uint8_t reg)
{
    spi_transaction_t t = {
        .flags = SPI_TRANS_USE_TXDATA | SPI_TRANS_USE_RXDATA,
        .length = 16,
        .tx_data = { reg & 0x7F, 0x00 },
    };
    if (spi_device_polling_transmit(s_spi, &t) != ESP_OK) {
        return 0x00;
    }
    return t.rx_data[1];
}

static void reg_write(uint8_t reg, uint8_t val)
{
    spi_transaction_t t = {
        .flags = SPI_TRANS_USE_TXDATA,
        .length = 16,
        .tx_data = { reg | 0x80, val },
    };
    spi_device_polling_transmit(s_spi, &t);
}

static void set_mode(uint8_t mode)
{
    reg_write(REG_OP_MODE, OPMODE_LORA | OPMODE_LF | mode);
}

static void hw_reset(void)
{
    gpio_set_level(PIN_LORA_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(2));
    gpio_set_level(PIN_LORA_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(10));   // datasheet: 5 ms after reset release
}

esp_err_t sx127x_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        return ESP_ERR_NO_MEM;
    }

    const gpio_config_t rst = {
        .pin_bit_mask = 1ULL << PIN_LORA_RST,
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&rst));
    const gpio_config_t dio = {
        .pin_bit_mask = (1ULL << PIN_LORA_DIO0) | (1ULL << PIN_LORA_DIO1) | (1ULL << PIN_LORA_DIO2),
        .mode = GPIO_MODE_INPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&dio));

    const spi_bus_config_t bus = {
        .sclk_io_num = PIN_LORA_SCK,
        .miso_io_num = PIN_LORA_MISO,
        .mosi_io_num = PIN_LORA_MOSI,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 260,
    };
    esp_err_t err = spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH1);   // ESP32 classic: 2 SPI DMA channels, SD card uses CH2
    if (err != ESP_OK) {
        return err;
    }
    const spi_device_interface_config_t dev = {
        .clock_speed_hz = SPI_CLOCK_HZ,
        .mode = 0,
        .spics_io_num = PIN_LORA_CS,
        .queue_size = 2,
    };
    err = spi_bus_add_device(SPI3_HOST, &dev, &s_spi);
    if (err != ESP_OK) {
        return err;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    hw_reset();
    s_info.version = reg_read(REG_VERSION);
    s_info.present = s_info.version == SX127X_EXPECTED_VERSION;
    if (s_info.present) {
        // LoRa mode bit can only be changed in SLEEP.
        reg_write(REG_OP_MODE, MODE_SLEEP);
        vTaskDelay(pdMS_TO_TICKS(2));
        set_mode(MODE_SLEEP);
        vTaskDelay(pdMS_TO_TICKS(2));
        set_mode(MODE_STDBY);
    }
    xSemaphoreGive(s_lock);

    if (!s_info.present) {
        ESP_LOGE(TAG, "RegVersion=0x%02X, expected 0x%02X: radio not found", s_info.version,
                 SX127X_EXPECTED_VERSION);
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGI(TAG, "SX127x found, RegVersion=0x%02X", s_info.version);
    return ESP_OK;
}

esp_err_t sx127x_configure(const lora_params_t *p)
{
    if (!s_info.present) {
        return ESP_ERR_INVALID_STATE;
    }
    if (lora_params_validate(p) != NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    const uint64_t frf = ((uint64_t)p->freq_hz << 19) / 32000000ULL;
    const bool bw500 = p->bw == LORA_BW_500K;

    const uint8_t pa_config = 0x80 /* PA_BOOST */ | 0x70 /* MaxPower */ |
                              (p->high_power ? 0x0F : (uint8_t)(p->power_dbm - 2));
    const uint8_t pa_dac = p->high_power ? 0x87 : 0x84;
    // OCP: 140 mA for +20 dBm (Imax = -30 + 10*trim), 100 mA otherwise (Imax = 45 + 5*trim)
    const uint8_t ocp = p->high_power ? (0x20 | 17) : (0x20 | 11);

    const uint8_t cfg1 = (uint8_t)((p->bw << 4) | ((p->cr - 4) << 1));   // explicit header
    const uint8_t cfg2 = (uint8_t)((p->sf << 4) | 0x04);                  // RxPayloadCrcOn
    const uint8_t cfg3 = (lora_ldro_required(p) ? 0x08 : 0x00) | 0x04;   // LDRO, AgcAutoOn

    // Errata 2.3 (spurious reception): automatic IF only at 500 kHz, fixed IF otherwise.
    const uint8_t detect_opt = (bw500 ? 0x80 : 0x00) | 0x43;              // 0x?3 = SF7..12

    xSemaphoreTake(s_lock, portMAX_DELAY);
    set_mode(MODE_STDBY);

    reg_write(REG_FRF_MSB, (uint8_t)(frf >> 16));
    reg_write(REG_FRF_MID, (uint8_t)(frf >> 8));
    reg_write(REG_FRF_LSB, (uint8_t)frf);

    reg_write(REG_PA_CONFIG, pa_config);
    reg_write(REG_PA_DAC, pa_dac);
    reg_write(REG_OCP, ocp);
    reg_write(REG_LNA, 0x20);           // G1; LnaBoostHf must stay off on the LF port

    reg_write(REG_MODEM_CONFIG1, cfg1);
    reg_write(REG_MODEM_CONFIG2, cfg2);
    reg_write(REG_MODEM_CONFIG3, cfg3);
    reg_write(REG_PREAMBLE_MSB, (uint8_t)(p->preamble >> 8));
    reg_write(REG_PREAMBLE_LSB, (uint8_t)p->preamble);
    reg_write(REG_SYNC_WORD, p->sync_word);

    reg_write(REG_DETECT_OPT, detect_opt);
    reg_write(REG_DETECT_THRESH, 0x0A);
    if (bw500) {
        // Errata 2.1: 500 kHz sensitivity optimisation, 410–525 MHz values.
        reg_write(REG_HIGH_BW_OPT1, 0x02);
        reg_write(REG_HIGH_BW_OPT2, 0x7F);
    } else {
        reg_write(REG_HIGH_BW_OPT1, 0x03);
        reg_write(REG_IF_FREQ2, 0x40);  // 62.5–250 kHz
        reg_write(REG_IF_FREQ1, 0x00);
    }

    reg_write(REG_FIFO_TX_BASE, 0x00);
    reg_write(REG_FIFO_RX_BASE, 0x00);
    reg_write(REG_DIO_MAPPING1, 0x00);
    reg_write(REG_IRQ_FLAGS, 0xFF);

    const struct { uint8_t reg, val; } verify[] = {
        { REG_OP_MODE, OPMODE_LORA | OPMODE_LF | MODE_STDBY },
        { REG_FRF_MSB, (uint8_t)(frf >> 16) },
        { REG_FRF_MID, (uint8_t)(frf >> 8) },
        { REG_FRF_LSB, (uint8_t)frf },
        { REG_PA_CONFIG, pa_config },
        { REG_PA_DAC, pa_dac },
        { REG_OCP, ocp },
        { REG_MODEM_CONFIG1, cfg1 },
        { REG_MODEM_CONFIG2, cfg2 },
        { REG_MODEM_CONFIG3, cfg3 },
        { REG_SYNC_WORD, p->sync_word },
        { REG_PREAMBLE_LSB, (uint8_t)p->preamble },
    };
    bool ok = true;
    for (size_t i = 0; i < sizeof(verify) / sizeof(verify[0]); i++) {
        uint8_t got = reg_read(verify[i].reg);
        // RegPaDac keeps reserved upper bits; compare only PaDac[2:0].
        uint8_t mask = verify[i].reg == REG_PA_DAC ? 0x07 : 0xFF;
        if ((got & mask) != (verify[i].val & mask)) {
            ESP_LOGE(TAG, "readback reg 0x%02X: wrote 0x%02X, read 0x%02X",
                     verify[i].reg, verify[i].val, got);
            ok = false;
        }
    }
    s_info.configured = ok;
    s_info.freq_hz_set = (uint32_t)((frf * 32000000ULL) >> 19);
    xSemaphoreGive(s_lock);

    return ok ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

esp_err_t sx127x_standby(void)
{
    if (!s_info.present) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    set_mode(MODE_STDBY);
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t sx127x_sleep(void)
{
    if (!s_info.present) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    set_mode(MODE_SLEEP);
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

void sx127x_get_info(sx127x_info_t *out)
{
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    *out = s_info;
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
}

// ---------------------------------------------------------------- TX / RX

// Burst access: one address byte followed by n data bytes (FIFO).
static void fifo_write(const uint8_t *data, uint8_t n)
{
    s_burst_tx[0] = REG_FIFO | 0x80;
    memcpy(&s_burst_tx[1], data, n);
    spi_transaction_t t = { .length = 8 * (1 + (size_t)n), .tx_buffer = s_burst_tx };
    spi_device_polling_transmit(s_spi, &t);
}

static void fifo_read(uint8_t *data, uint8_t n)
{
    memset(s_burst_tx, 0, 1 + (size_t)n);
    s_burst_tx[0] = REG_FIFO & 0x7F;
    spi_transaction_t t = { .length = 8 * (1 + (size_t)n), .tx_buffer = s_burst_tx, .rx_buffer = s_burst_rx };
    spi_device_polling_transmit(s_spi, &t);
    memcpy(data, &s_burst_rx[1], n);
}

esp_err_t sx127x_set_dio0_isr(void (*isr)(void *), void *arg)
{
    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {   // already installed is fine
        return err;
    }
    err = gpio_set_intr_type(PIN_LORA_DIO0, GPIO_INTR_POSEDGE);
    if (err != ESP_OK) {
        return err;
    }
    return gpio_isr_handler_add(PIN_LORA_DIO0, isr, arg);
}

bool sx127x_dio0_level(void)
{
    return gpio_get_level(PIN_LORA_DIO0) != 0;
}

esp_err_t sx127x_start_rx(void)
{
    if (!s_info.present || !s_info.configured) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    set_mode(MODE_STDBY);
    reg_write(REG_DIO_MAPPING1, DIO0_RX_DONE);
    reg_write(REG_FIFO_RX_BASE, 0x00);
    reg_write(REG_FIFO_ADDR_PTR, 0x00);
    reg_write(REG_IRQ_FLAGS, 0xFF);
    set_mode(MODE_RX_CONT);
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t sx127x_start_tx(const uint8_t *data, uint8_t len)
{
    if (!s_info.present || !s_info.configured) {
        return ESP_ERR_INVALID_STATE;
    }
    if (len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    set_mode(MODE_STDBY);
    reg_write(REG_DIO_MAPPING1, DIO0_TX_DONE);
    reg_write(REG_FIFO_TX_BASE, 0x00);
    reg_write(REG_FIFO_ADDR_PTR, 0x00);
    fifo_write(data, len);
    reg_write(REG_PAYLOAD_LENGTH, len);
    reg_write(REG_IRQ_FLAGS, 0xFF);
    set_mode(MODE_TX);
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

uint8_t sx127x_take_irq_flags(void)
{
    if (!s_info.present) {
        return 0;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint8_t f = reg_read(REG_IRQ_FLAGS);
    reg_write(REG_IRQ_FLAGS, f);
    xSemaphoreGive(s_lock);
    return f;
}

esp_err_t sx127x_read_packet(sx127x_packet_t *out)
{
    if (!s_info.present) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint8_t len = reg_read(REG_RX_NB_BYTES);
    uint8_t start = reg_read(REG_FIFO_RX_CURRENT);
    int8_t snr = (int8_t)reg_read(REG_PKT_SNR);
    uint8_t rssi_raw = reg_read(REG_PKT_RSSI);
    bool crc_on = (reg_read(REG_HOP_CHANNEL) & 0x40) != 0;   // CrcOnPayload from the received header
    reg_write(REG_FIFO_ADDR_PTR, start);
    if (len) {
        fifo_read(out->data, len);
    }
    xSemaphoreGive(s_lock);

    out->len = len;
    out->crc_on = crc_on;
    out->snr_q4 = snr;
    // Datasheet 5.5.5, LF port (band 2/3): -164 dBm offset. Below the noise floor the SNR term applies;
    // above it 16/15 * PacketRssi corrects the linearity.
    if (snr < 0) {
        out->rssi_dbm = (int16_t)(-164 + rssi_raw + snr / 4);
    } else {
        out->rssi_dbm = (int16_t)(-164 + (rssi_raw * 16) / 15);
    }
    return len ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

bool sx127x_channel_busy(void)
{
    if (!s_info.present) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint8_t st = reg_read(REG_MODEM_STAT);
    xSemaphoreGive(s_lock);
    // bit0 signal detected, bit1 signal synchronized, bit3 header info valid
    return (st & 0x0B) != 0;
}
