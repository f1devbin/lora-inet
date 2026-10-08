#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#define OLED_W      128
#define OLED_H      64
#define OLED_LINES  8
#define OLED_COLS   21   // 6x8 font

esp_err_t oled_init(void);          // returns ESP_ERR_NOT_FOUND if no display answers
bool      oled_present(void);
void      oled_clear(void);
// Text at character row (0..7) and column; scale 1 or 2 (2 uses two rows).
void      oled_text(uint8_t row, uint8_t col, const char *s, uint8_t scale);
void      oled_invert_row(uint8_t row);

#define OLED_GLYPH_UP    '\x18'
#define OLED_GLYPH_DOWN  '\x19'

// Large text at a pixel position (y in pixels), scale 1..4, tight spacing; returns the end x.
int       oled_big(int x, int y, const char *s, uint8_t scale);
int       oled_big_width(const char *s, uint8_t scale);
void      oled_fill_rect(int x, int y, int w, int h, bool on);
void      oled_rect(int x, int y, int w, int h);
esp_err_t oled_flush(void);
