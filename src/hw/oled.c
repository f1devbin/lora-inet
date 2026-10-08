#include "oled.h"

#include <string.h>

#include "driver/i2c_master.h"
#include "esp_log.h"
#include "hw/board.h"
#include "hw/oled_font.h"

static const char *TAG = "oled";

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;
static bool                    s_present;
static uint8_t                 s_fb[OLED_LINES][OLED_W];

static esp_err_t send_cmds(const uint8_t *cmds, size_t n)
{
    uint8_t buf[32];
    if (n + 1 > sizeof(buf)) {
        return ESP_ERR_INVALID_SIZE;
    }
    buf[0] = 0x00;   // control byte: command stream
    memcpy(&buf[1], cmds, n);
    return i2c_master_transmit(s_dev, buf, n + 1, 50);
}

esp_err_t oled_init(void)
{
    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = PIN_I2C_SDA,
        .scl_io_num = PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t err = i2c_new_master_bus(&bus_cfg, &s_bus);
    if (err != ESP_OK) {
        return err;
    }
    if (i2c_master_probe(s_bus, OLED_I2C_ADDR, 50) != ESP_OK) {
        ESP_LOGW(TAG, "SSD1306 not found at 0x%02X", OLED_I2C_ADDR);
        return ESP_ERR_NOT_FOUND;
    }
    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = OLED_I2C_ADDR,
        .scl_speed_hz = 400000,
    };
    err = i2c_master_bus_add_device(s_bus, &dev_cfg, &s_dev);
    if (err != ESP_OK) {
        return err;
    }

    static const uint8_t init_seq[] = {
        0xAE,             // display off
        0xD5, 0x80,       // clock divide
        0xA8, 0x3F,       // multiplex 64
        0xD3, 0x00,       // display offset
        0x40,             // start line 0
        0x8D, 0x14,       // charge pump on
        0x20, 0x00,       // horizontal addressing
        0xA1,             // segment remap
        0xC8,             // COM scan descending
        0xDA, 0x12,       // COM pins
        0x81, 0xFF,       // max contrast (readability)
        0xD9, 0xF1,       // pre-charge
        0xDB, 0x40,       // VCOMH
        0xA4,             // resume from RAM
        0xA6,             // normal (not inverted)
        0x2E,             // scroll off
        0xAF,             // display on
    };
    err = send_cmds(init_seq, sizeof(init_seq));
    if (err != ESP_OK) {
        return err;
    }
    s_present = true;
    oled_clear();
    return oled_flush();
}

bool oled_present(void)
{
    return s_present;
}

void oled_clear(void)
{
    memset(s_fb, 0, sizeof(s_fb));
}

// Extra glyphs (CP437 positions): 0x18 arrow up, 0x19 arrow down.
static const uint8_t s_arrow_up[6]   = { 0x08, 0x04, 0x7E, 0x04, 0x08, 0x00 };
static const uint8_t s_arrow_down[6] = { 0x10, 0x20, 0x7E, 0x20, 0x10, 0x00 };

static const uint8_t *glyph(char c)
{
    if (c == OLED_GLYPH_UP) {
        return s_arrow_up;
    }
    if (c == OLED_GLYPH_DOWN) {
        return s_arrow_down;
    }
    if (c < OLED_FONT_FIRST || c > OLED_FONT_LAST) {
        c = '?';
    }
    return oled_font6x8[c - OLED_FONT_FIRST];
}

static void set_px(int x, int y, bool on)
{
    if (x < 0 || x >= OLED_W || y < 0 || y >= OLED_H) {
        return;
    }
    uint8_t m = (uint8_t)(1u << (y & 7));
    if (on) {
        s_fb[y >> 3][x] |= m;
    } else {
        s_fb[y >> 3][x] &= (uint8_t)~m;
    }
}

void oled_fill_rect(int x, int y, int w, int h, bool on)
{
    for (int yy = y; yy < y + h; yy++) {
        for (int xx = x; xx < x + w; xx++) {
            set_px(xx, yy, on);
        }
    }
}

void oled_rect(int x, int y, int w, int h)
{
    oled_fill_rect(x, y, w, 1, true);
    oled_fill_rect(x, y + h - 1, w, 1, true);
    oled_fill_rect(x, y, 1, h, true);
    oled_fill_rect(x + w - 1, y, 1, h, true);
}

// Any scale 1..4, any pixel position. Returns the x after the glyph (tight: 5 columns + 1 gap).
static int put_big(int x, int y, char c, uint8_t scale)
{
    const uint8_t *g = glyph(c);
    for (int i = 0; i < 5; i++) {
        for (int b = 0; b < 8; b++) {
            if (g[i] & (1u << b)) {
                oled_fill_rect(x + i * scale, y + b * scale, scale, scale, true);
            }
        }
    }
    return x + 5 * scale + (scale > 1 ? scale / 2 + 1 : 1);
}

int oled_big_width(const char *s, uint8_t scale)
{
    int w = 0;
    for (; *s; s++) {
        w += 5 * scale + (scale > 1 ? scale / 2 + 1 : 1);
    }
    return w;
}

int oled_big(int x, int y, const char *s, uint8_t scale)
{
    if (scale < 1) {
        scale = 1;
    }
    if (scale > 4) {
        scale = 4;
    }
    for (; *s && x < OLED_W; s++) {
        x = put_big(x, y, *s, scale);
    }
    return x;
}

static void put_char(uint8_t row, uint16_t x, char c, uint8_t scale)
{
    const uint8_t *g = glyph(c);
    for (int i = 0; i < OLED_FONT_W; i++) {
        if (scale == 1) {
            if (x + i < OLED_W) {
                s_fb[row][x + i] = g[i];
            }
            continue;
        }
        // scale 2: double each bit vertically and each column horizontally
        uint16_t wide = 0;
        for (int b = 0; b < 8; b++) {
            if (g[i] & (1 << b)) {
                wide |= 3u << (2 * b);
            }
        }
        for (int dx = 0; dx < 2; dx++) {
            uint16_t px = x + 2 * i + dx;
            if (px < OLED_W && row + 1 < OLED_LINES) {
                s_fb[row][px] = (uint8_t)wide;
                s_fb[row + 1][px] = (uint8_t)(wide >> 8);
            }
        }
    }
}

void oled_text(uint8_t row, uint8_t col, const char *s, uint8_t scale)
{
    if (row >= OLED_LINES || !s) {
        return;
    }
    scale = scale == 2 ? 2 : 1;
    uint16_t x = col * OLED_FONT_W;
    for (; *s && x < OLED_W; s++, x += OLED_FONT_W * scale) {
        put_char(row, x, *s, scale);
    }
}

void oled_invert_row(uint8_t row)
{
    if (row >= OLED_LINES) {
        return;
    }
    for (int x = 0; x < OLED_W; x++) {
        s_fb[row][x] ^= 0xFF;
    }
}

esp_err_t oled_flush(void)
{
    if (!s_present) {
        return ESP_ERR_INVALID_STATE;
    }
    static const uint8_t window[] = { 0x21, 0x00, 0x7F, 0x22, 0x00, 0x07 };
    esp_err_t err = send_cmds(window, sizeof(window));
    if (err != ESP_OK) {
        return err;
    }
    uint8_t buf[1 + OLED_W];
    buf[0] = 0x40;   // control byte: data stream
    for (int page = 0; page < OLED_LINES; page++) {
        memcpy(&buf[1], s_fb[page], OLED_W);
        err = i2c_master_transmit(s_dev, buf, sizeof(buf), 50);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}
