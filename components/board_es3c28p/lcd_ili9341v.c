#include "lcd_ili9341v.h"
#include "board_pins.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "lcd_ili9341v";

#define LCD_BL_LEDC_TIMER       LEDC_TIMER_0
#define LCD_BL_LEDC_MODE        LEDC_LOW_SPEED_MODE
#define LCD_BL_LEDC_CHANNEL     LEDC_CHANNEL_0
#define LCD_BL_LEDC_RES         LEDC_TIMER_10_BIT
#define LCD_BL_LEDC_MAX_DUTY    ((1 << 10) - 1)
#define LCD_BL_LEDC_FREQ_HZ     5000

/* Chunk size for SPI DMA transfers (in pixels) */
#define LCD_SPI_MAX_CHUNK_PX    (BOARD_LCD_PHY_W * 40)

static spi_device_handle_t s_spi_dev = NULL;
static uint16_t *s_fill_buf = NULL; /* DMA-capable scratch buffer for fill_rect / text */

typedef struct {
    uint8_t cmd;
    uint8_t data[16];
    uint8_t len;       /* bit7 = 120ms delay after cmd; 0xFF = end */
} ili_cmd_t;

/* Exact 2.8" IPS ILI9341V (QD2833) initialization sequence from official manual/demo */
static const ili_cmd_t s_ili9341v_init_cmds[] = {
    {0x01, {0}, 0x80},                                                           /* Software Reset + delay */
    {0xCF, {0x00, 0xC1, 0x30}, 3},
    {0xED, {0x64, 0x03, 0x12, 0x81}, 4},
    {0xE8, {0x85, 0x00, 0x78}, 3},
    {0xCB, {0x39, 0x2C, 0x00, 0x34, 0x02}, 5},
    {0xF7, {0x20}, 1},
    {0xEA, {0x00, 0x00}, 2},
    {0xC0, {0x13}, 1},                                                           /* Power control VRH */
    {0xC1, {0x13}, 1},                                                           /* Power control SAP/BT */
    {0xC5, {0x22, 0x35}, 2},                                                     /* VCM control */
    {0xC7, {0xBD}, 1},                                                           /* VCM control 2 */
    {0x21, {0}, 0},                                                              /* IPS Display Inversion ON */
    {0x36, {0x48}, 1},                                                           /* Portrait 240x320: MX=1, BGR=1 (matches FT6336G) */
    {0xB6, {0x0A, 0x82}, 2},                                                     /* Display Function Control (SS=0, matches official demo) */
    {0x3A, {0x55}, 1},                                                           /* 16-bit RGB565 */
    {0xF6, {0x01, 0x30}, 2},                                                     /* Interface Control */
    {0xB1, {0x00, 0x1B}, 2},                                                     /* Frame Rate Control */
    {0xF2, {0x00}, 1},                                                           /* 3Gamma Disable */
    {0x26, {0x01}, 1},                                                           /* Gamma Curve 1 */
    {0xE0, {0x0F, 0x35, 0x31, 0x0B, 0x0E, 0x06, 0x49, 0xA7,
            0x33, 0x07, 0x0F, 0x03, 0x0C, 0x0A, 0x00}, 15},                      /* Positive Gamma */
    {0xE1, {0x00, 0x0A, 0x0F, 0x04, 0x11, 0x08, 0x36, 0x58,
            0x4D, 0x07, 0x10, 0x0C, 0x32, 0x34, 0x0F}, 15},                      /* Negative Gamma */
    {0x11, {0}, 0x80},                                                           /* Sleep Out + delay */
    {0x29, {0}, 0x80},                                                           /* Display ON + delay */
    {0x00, {0}, 0xFF},
};

static inline uint16_t swap16(uint16_t v)
{
    return (uint16_t)((v >> 8) | (v << 8));
}

static void IRAM_ATTR lcd_spi_pre_tx_cb(spi_transaction_t *t)
{
    int dc = (int)(intptr_t)t->user;
    gpio_set_level(BOARD_PIN_LCD_DC, dc);
}

static esp_err_t lcd_send_cmd(uint8_t cmd)
{
    spi_transaction_t t = {0};
    t.length = 8;
    t.tx_data[0] = cmd;
    t.flags = SPI_TRANS_USE_TXDATA;
    t.user = (void *)0;
    return spi_device_polling_transmit(s_spi_dev, &t);
}

static esp_err_t lcd_send_data(const uint8_t *data, size_t len)
{
    if (len == 0) {
        return ESP_OK;
    }
    spi_transaction_t t = {0};
    t.length = len * 8;
    if (len <= 4) {
        memcpy(t.tx_data, data, len);
        t.flags = SPI_TRANS_USE_TXDATA;
    } else {
        t.tx_buffer = data;
    }
    t.user = (void *)1;
    return spi_device_polling_transmit(s_spi_dev, &t);
}

static esp_err_t lcd_set_window(int x1, int y1, int x2, int y2)
{
    uint8_t col_data[4] = {
        (uint8_t)((x1 >> 8) & 0xFF), (uint8_t)(x1 & 0xFF),
        (uint8_t)((x2 >> 8) & 0xFF), (uint8_t)(x2 & 0xFF),
    };
    uint8_t row_data[4] = {
        (uint8_t)((y1 >> 8) & 0xFF), (uint8_t)(y1 & 0xFF),
        (uint8_t)((y2 >> 8) & 0xFF), (uint8_t)(y2 & 0xFF),
    };

    esp_err_t err = lcd_send_cmd(0x2A);
    if (err != ESP_OK) return err;
    err = lcd_send_data(col_data, 4);
    if (err != ESP_OK) return err;

    err = lcd_send_cmd(0x2B);
    if (err != ESP_OK) return err;
    err = lcd_send_data(row_data, 4);
    if (err != ESP_OK) return err;

    return lcd_send_cmd(0x2C);
}

static esp_err_t lcd_backlight_init(void)
{
    ledc_timer_config_t timer_cfg = {
        .speed_mode = LCD_BL_LEDC_MODE,
        .duty_resolution = LCD_BL_LEDC_RES,
        .timer_num = LCD_BL_LEDC_TIMER,
        .freq_hz = LCD_BL_LEDC_FREQ_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    esp_err_t err = ledc_timer_config(&timer_cfg);
    if (err != ESP_OK) return err;

    ledc_channel_config_t ch_cfg = {
        .gpio_num = BOARD_PIN_LCD_BL,
        .speed_mode = LCD_BL_LEDC_MODE,
        .channel = LCD_BL_LEDC_CHANNEL,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LCD_BL_LEDC_TIMER,
        .duty = 0, /* Start OFF until screen is cleared */
        .hpoint = 0,
    };
    return ledc_channel_config(&ch_cfg);
}

esp_err_t lcd_ili9341v_set_backlight(uint8_t percent)
{
    if (percent > 100) {
        percent = 100;
    }
    uint32_t duty = (LCD_BL_LEDC_MAX_DUTY * percent) / 100;
    esp_err_t err = ledc_set_duty(LCD_BL_LEDC_MODE, LCD_BL_LEDC_CHANNEL, duty);
    if (err != ESP_OK) return err;
    return ledc_update_duty(LCD_BL_LEDC_MODE, LCD_BL_LEDC_CHANNEL);
}

esp_err_t lcd_ili9341v_init(void)
{
    esp_err_t err;

    /* Configure DC pin */
    gpio_config_t dc_cfg = {
        .pin_bit_mask = (1ULL << BOARD_PIN_LCD_DC),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    err = gpio_config(&dc_cfg);
    if (err != ESP_OK) return err;
    gpio_set_level(BOARD_PIN_LCD_DC, 1);

    /* Configure backlight PWM (initially OFF) */
    err = lcd_backlight_init();
    if (err != ESP_OK) return err;

    /* Initialize SPI2 bus */
    spi_bus_config_t bus_cfg = {
        .mosi_io_num = BOARD_PIN_LCD_MOSI,
        .miso_io_num = BOARD_PIN_LCD_MISO,
        .sclk_io_num = BOARD_PIN_LCD_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_SPI_MAX_CHUNK_PX * sizeof(uint16_t) + 16,
    };
    err = spi_bus_initialize(BOARD_LCD_SPI_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) return err;

    spi_device_interface_config_t dev_cfg = {
        .clock_speed_hz = BOARD_LCD_SPI_CLOCK_HZ,
        .mode = 0,
        .spics_io_num = BOARD_PIN_LCD_CS,
        .queue_size = 7,
        .pre_cb = lcd_spi_pre_tx_cb,
        .flags = SPI_DEVICE_NO_DUMMY,
    };
    err = spi_bus_add_device(BOARD_LCD_SPI_HOST, &dev_cfg, &s_spi_dev);
    if (err != ESP_OK) return err;

    /* Allocate DMA scratch buffer (16 rows of 240px = 7680 bytes) */
    s_fill_buf = heap_caps_malloc(BOARD_LCD_PHY_W * 16 * sizeof(uint16_t), MALLOC_CAP_DMA);
    if (!s_fill_buf) {
        return ESP_ERR_NO_MEM;
    }

    /* Execute ILI9341V IPS init table */
    for (int i = 0; s_ili9341v_init_cmds[i].len != 0xFF; i++) {
        uint8_t dlen = s_ili9341v_init_cmds[i].len & 0x7F;
        err = lcd_send_cmd(s_ili9341v_init_cmds[i].cmd);
        if (err != ESP_OK) return err;
        if (dlen > 0) {
            err = lcd_send_data(s_ili9341v_init_cmds[i].data, dlen);
            if (err != ESP_OK) return err;
        }
        if (s_ili9341v_init_cmds[i].len & 0x80) {
            vTaskDelay(pdMS_TO_TICKS(120));
        }
    }

    /* Clear screen to pure black before turning backlight on */
    err = lcd_ili9341v_fill_screen(0x0000);
    if (err != ESP_OK) return err;

    err = lcd_ili9341v_set_backlight(90);
    if (err != ESP_OK) return err;

    ESP_LOGI(TAG, "ILI9341V 2.8\" IPS initialized (%dx%d @ %d MHz)",
             BOARD_LCD_PHY_W, BOARD_LCD_PHY_H, BOARD_LCD_SPI_CLOCK_HZ / 1000000);
    return ESP_OK;
}

esp_err_t lcd_ili9341v_draw_bitmap_be(int x1, int y1, int x2, int y2, const uint16_t *be_pixels)
{
    if (!be_pixels || x1 > x2 || y1 > y2) {
        return ESP_ERR_INVALID_ARG;
    }
    if (x1 < 0 || y1 < 0 || x2 >= BOARD_LCD_PHY_W || y2 >= BOARD_LCD_PHY_H) {
        return ESP_ERR_INVALID_ARG;
    }

    spi_device_acquire_bus(s_spi_dev, portMAX_DELAY);

    esp_err_t err = lcd_set_window(x1, y1, x2, y2);
    if (err != ESP_OK) {
        spi_device_release_bus(s_spi_dev);
        return err;
    }

    size_t total_px = (size_t)(x2 - x1 + 1) * (size_t)(y2 - y1 + 1);
    size_t sent_px = 0;

    while (sent_px < total_px) {
        size_t chunk_px = total_px - sent_px;
        if (chunk_px > LCD_SPI_MAX_CHUNK_PX) {
            chunk_px = LCD_SPI_MAX_CHUNK_PX;
        }
        spi_transaction_t t = {0};
        t.length = chunk_px * 16;
        t.tx_buffer = be_pixels + sent_px;
        t.user = (void *)1;
        err = spi_device_transmit(s_spi_dev, &t);
        if (err != ESP_OK) {
            break;
        }
        sent_px += chunk_px;
    }

    spi_device_release_bus(s_spi_dev);
    return err;
}

esp_err_t lcd_ili9341v_fill_rect(int x1, int y1, int x2, int y2, uint16_t rgb565)
{
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 >= BOARD_LCD_PHY_W) x2 = BOARD_LCD_PHY_W - 1;
    if (y2 >= BOARD_LCD_PHY_H) y2 = BOARD_LCD_PHY_H - 1;
    if (x1 > x2 || y1 > y2) {
        return ESP_OK;
    }

    uint16_t color_be = swap16(rgb565);
    size_t buf_cap_px = BOARD_LCD_PHY_W * 16;
    size_t total_px = (size_t)(x2 - x1 + 1) * (size_t)(y2 - y1 + 1);
    size_t fill_n = total_px < buf_cap_px ? total_px : buf_cap_px;

    for (size_t i = 0; i < fill_n; i++) {
        s_fill_buf[i] = color_be;
    }

    spi_device_acquire_bus(s_spi_dev, portMAX_DELAY);
    esp_err_t err = lcd_set_window(x1, y1, x2, y2);
    if (err == ESP_OK) {
        size_t sent_px = 0;
        while (sent_px < total_px) {
            size_t chunk_px = total_px - sent_px;
            if (chunk_px > buf_cap_px) {
                chunk_px = buf_cap_px;
            }
            spi_transaction_t t = {0};
            t.length = chunk_px * 16;
            t.tx_buffer = s_fill_buf;
            t.user = (void *)1;
            err = spi_device_transmit(s_spi_dev, &t);
            if (err != ESP_OK) {
                break;
            }
            sent_px += chunk_px;
        }
    }
    spi_device_release_bus(s_spi_dev);
    return err;
}

esp_err_t lcd_ili9341v_fill_screen(uint16_t rgb565)
{
    return lcd_ili9341v_fill_rect(0, 0, BOARD_LCD_PHY_W - 1, BOARD_LCD_PHY_H - 1, rgb565);
}

/* Minimal 5x7 ASCII font (0x20..0x7E) for debug overlay outside the simulated circle */
static const uint8_t s_font5x7[][5] = {
    {0x00,0x00,0x00,0x00,0x00}, /* ' ' */
    {0x00,0x00,0x5F,0x00,0x00}, /* ! */
    {0x00,0x07,0x00,0x07,0x00}, /* " */
    {0x14,0x7F,0x14,0x7F,0x14}, /* # */
    {0x24,0x2A,0x7F,0x2A,0x12}, /* $ */
    {0x23,0x13,0x08,0x64,0x62}, /* % */
    {0x36,0x49,0x55,0x22,0x50}, /* & */
    {0x00,0x05,0x03,0x00,0x00}, /* ' */
    {0x00,0x1C,0x22,0x41,0x00}, /* ( */
    {0x00,0x41,0x22,0x1C,0x00}, /* ) */
    {0x14,0x08,0x3E,0x08,0x14}, /* * */
    {0x08,0x08,0x3E,0x08,0x08}, /* + */
    {0x00,0x50,0x30,0x00,0x00}, /* , */
    {0x08,0x08,0x08,0x08,0x08}, /* - */
    {0x00,0x60,0x60,0x00,0x00}, /* . */
    {0x20,0x10,0x08,0x04,0x02}, /* / */
    {0x3E,0x51,0x49,0x45,0x3E}, /* 0 */
    {0x00,0x42,0x7F,0x40,0x00}, /* 1 */
    {0x42,0x61,0x51,0x49,0x46}, /* 2 */
    {0x21,0x41,0x45,0x4B,0x31}, /* 3 */
    {0x18,0x14,0x12,0x7F,0x10}, /* 4 */
    {0x27,0x45,0x45,0x45,0x39}, /* 5 */
    {0x3C,0x4A,0x49,0x49,0x30}, /* 6 */
    {0x01,0x71,0x09,0x05,0x03}, /* 7 */
    {0x36,0x49,0x49,0x49,0x36}, /* 8 */
    {0x06,0x49,0x49,0x29,0x1E}, /* 9 */
    {0x00,0x36,0x36,0x00,0x00}, /* : */
    {0x00,0x56,0x36,0x00,0x00}, /* ; */
    {0x08,0x14,0x22,0x41,0x00}, /* < */
    {0x14,0x14,0x14,0x14,0x14}, /* = */
    {0x00,0x41,0x22,0x14,0x08}, /* > */
    {0x02,0x01,0x51,0x09,0x06}, /* ? */
    {0x32,0x49,0x79,0x41,0x3E}, /* @ */
    {0x7E,0x11,0x11,0x11,0x7E}, /* A */
    {0x7F,0x49,0x49,0x49,0x36}, /* B */
    {0x3E,0x41,0x41,0x41,0x22}, /* C */
    {0x7F,0x41,0x41,0x22,0x1C}, /* D */
    {0x7F,0x49,0x49,0x49,0x41}, /* E */
    {0x7F,0x09,0x09,0x09,0x01}, /* F */
    {0x3E,0x41,0x49,0x49,0x7A}, /* G */
    {0x7F,0x08,0x08,0x08,0x7F}, /* H */
    {0x00,0x41,0x7F,0x41,0x00}, /* I */
    {0x20,0x40,0x41,0x3F,0x01}, /* J */
    {0x7F,0x08,0x14,0x22,0x41}, /* K */
    {0x7F,0x40,0x40,0x40,0x40}, /* L */
    {0x7F,0x02,0x0C,0x02,0x7F}, /* M */
    {0x7F,0x04,0x08,0x10,0x7F}, /* N */
    {0x3E,0x41,0x41,0x41,0x3E}, /* O */
    {0x7F,0x09,0x09,0x09,0x06}, /* P */
    {0x3E,0x41,0x51,0x21,0x5E}, /* Q */
    {0x7F,0x09,0x19,0x29,0x46}, /* R */
    {0x46,0x49,0x49,0x49,0x31}, /* S */
    {0x01,0x01,0x7F,0x01,0x01}, /* T */
    {0x3F,0x40,0x40,0x40,0x3F}, /* U */
    {0x1F,0x20,0x40,0x20,0x1F}, /* V */
    {0x3F,0x40,0x38,0x40,0x3F}, /* W */
    {0x63,0x14,0x08,0x14,0x63}, /* X */
    {0x07,0x08,0x70,0x08,0x07}, /* Y */
    {0x61,0x51,0x49,0x45,0x43}, /* Z */
    {0x00,0x7F,0x41,0x41,0x00}, /* [ */
    {0x02,0x04,0x08,0x10,0x20}, /* \ */
    {0x00,0x41,0x41,0x7F,0x00}, /* ] */
    {0x04,0x02,0x01,0x02,0x04}, /* ^ */
    {0x40,0x40,0x40,0x40,0x40}, /* _ */
    {0x00,0x01,0x02,0x04,0x00}, /* ` */
    {0x20,0x54,0x54,0x54,0x78}, /* a */
    {0x7F,0x48,0x44,0x44,0x38}, /* b */
    {0x38,0x44,0x44,0x44,0x20}, /* c */
    {0x38,0x44,0x44,0x48,0x7F}, /* d */
    {0x38,0x54,0x54,0x54,0x18}, /* e */
    {0x08,0x7E,0x09,0x01,0x02}, /* f */
    {0x0C,0x52,0x52,0x52,0x3E}, /* g */
    {0x7F,0x08,0x04,0x04,0x78}, /* h */
    {0x00,0x44,0x7D,0x40,0x00}, /* i */
    {0x20,0x40,0x44,0x3D,0x00}, /* j */
    {0x7F,0x10,0x28,0x44,0x00}, /* k */
    {0x00,0x41,0x7F,0x40,0x00}, /* l */
    {0x7C,0x04,0x18,0x04,0x78}, /* m */
    {0x7C,0x08,0x04,0x04,0x78}, /* n */
    {0x38,0x44,0x44,0x44,0x38}, /* o */
    {0x7C,0x14,0x14,0x14,0x08}, /* p */
    {0x08,0x14,0x14,0x18,0x7C}, /* q */
    {0x7C,0x08,0x04,0x04,0x08}, /* r */
    {0x48,0x54,0x54,0x54,0x20}, /* s */
    {0x04,0x3F,0x44,0x40,0x20}, /* t */
    {0x3C,0x40,0x40,0x20,0x7C}, /* u */
    {0x1C,0x20,0x40,0x20,0x1C}, /* v */
    {0x3C,0x40,0x30,0x40,0x3C}, /* w */
    {0x44,0x28,0x10,0x28,0x44}, /* x */
    {0x0C,0x50,0x50,0x50,0x3C}, /* y */
    {0x44,0x64,0x54,0x4C,0x44}, /* z */
    {0x00,0x08,0x36,0x41,0x00}, /* { */
    {0x00,0x00,0x7F,0x00,0x00}, /* | */
    {0x00,0x41,0x36,0x08,0x00}, /* } */
    {0x10,0x08,0x08,0x10,0x08}, /* ~ */
};

void lcd_ili9341v_draw_text_5x7(int x, int y, const char *text, uint16_t fg_rgb565, uint16_t bg_rgb565)
{
    if (!text || !s_fill_buf || y < 0 || y + 7 >= BOARD_LCD_PHY_H) {
        return;
    }

    size_t len = strlen(text);
    int max_chars = (BOARD_LCD_PHY_W - x) / 6;
    if (max_chars <= 0 || len == 0) {
        return;
    }
    if ((int)len > max_chars) {
        len = (size_t)max_chars;
    }

    int w = (int)len * 6;
    int h = 8;
    uint16_t fg_be = swap16(fg_rgb565);
    uint16_t bg_be = swap16(bg_rgb565);

    for (int row = 0; row < h; row++) {
        uint16_t *dst = s_fill_buf + row * w;
        for (size_t ci = 0; ci < len; ci++) {
            unsigned char ch = (unsigned char)text[ci];
            const uint8_t *glyph = (ch >= 0x20 && ch <= 0x7E) ? s_font5x7[ch - 0x20] : s_font5x7[0];
            for (int col = 0; col < 5; col++) {
                bool on = (row < 7) && ((glyph[col] >> row) & 0x01);
                dst[ci * 6 + col] = on ? fg_be : bg_be;
            }
            dst[ci * 6 + 5] = bg_be;
        }
    }

    lcd_ili9341v_draw_bitmap_be(x, y, x + w - 1, y + h - 1, s_fill_buf);
}
