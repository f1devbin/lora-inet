#pragma once
// LILYGO T3 V1.6.1 (LoRa32 V2.1_1.6), ESP32-PICO-D4, SX1278 433 MHz, no TCXO.
// Pins cross-checked: Meshtastic variants/esp32/tlora_v2_1_16/variant.h + LilyGO wiki (T3 LoRa32 V1.6.1).

#define PIN_LORA_SCK   5
#define PIN_LORA_MISO  19
#define PIN_LORA_MOSI  27
#define PIN_LORA_CS    18
#define PIN_LORA_RST   23
#define PIN_LORA_DIO0  26
#define PIN_LORA_DIO1  33   // DIO1 on non-TCXO revision (TCXO-EN on TCXO revision)
#define PIN_LORA_DIO2  32

#define PIN_I2C_SDA    21
#define PIN_I2C_SCL    22
#define OLED_I2C_ADDR  0x3C

#define PIN_LED        25

// microSD on HSPI (LilyGO utilities.h, T3 V1.6: SDCARD_MOSI 15, MISO 2, SCLK 14, CS 13).
// GPIO2 and GPIO15 are strapping pins.
#define PIN_SD_CS      13
#define PIN_SD_MOSI    15
#define PIN_SD_SCK     14
#define PIN_SD_MISO    2
#define PIN_BAT_ADC    35   // ADC1_CH7, divider x2 (100k/100k)
#define BAT_DIVIDER    2

// SD card (not used): CS 13, MOSI 15, MISO 2 (strapping!), SCK 14 — remove card before flashing.
