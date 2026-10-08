#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "radio/lora_params.h"

#define SX127X_EXPECTED_VERSION 0x12   // SX1276/77/78 silicon (RegVersion 0x42)

// RegIrqFlags bits
#define SX127X_IRQ_RX_TIMEOUT   0x80
#define SX127X_IRQ_RX_DONE      0x40
#define SX127X_IRQ_CRC_ERROR    0x20
#define SX127X_IRQ_VALID_HEADER 0x10
#define SX127X_IRQ_TX_DONE      0x08

typedef struct {
    bool     present;      // SPI responds with expected version
    uint8_t  version;
    bool     configured;   // last configure() passed register readback
    uint32_t freq_hz_set;  // frequency actually programmed (after FRF rounding)
} sx127x_info_t;

typedef struct {
    uint8_t  len;
    bool     crc_on;       // the sender used a payload CRC (explicit header flag)
    int16_t  rssi_dbm;     // packet strength
    int8_t   snr_q4;       // SNR in 0.25 dB steps
    uint8_t  data[LORA_MAX_PAYLOAD];
} sx127x_packet_t;

esp_err_t sx127x_init(void);                          // SPI bus, reset, version check, LoRa standby
esp_err_t sx127x_configure(const lora_params_t *p);   // standby, program + verify by readback
esp_err_t sx127x_standby(void);
esp_err_t sx127x_sleep(void);
void      sx127x_get_info(sx127x_info_t *out);

// DIO0 rising edge calls isr(arg) from interrupt context (RxDone in RX, TxDone in TX).
esp_err_t sx127x_set_dio0_isr(void (*isr)(void *), void *arg);
bool      sx127x_dio0_level(void);

// Continuous receive; DIO0 = RxDone.
esp_err_t sx127x_start_rx(void);
// Loads the FIFO and starts one transmission; DIO0 = TxDone. Returns to standby after TxDone.
esp_err_t sx127x_start_tx(const uint8_t *data, uint8_t len);
// Reads and clears RegIrqFlags.
uint8_t   sx127x_take_irq_flags(void);
// Reads the last received packet (call after RxDone without CRC error).
esp_err_t sx127x_read_packet(sx127x_packet_t *out);
// Preamble / header of another transmission currently being received (listen before talk).
bool      sx127x_channel_busy(void);
