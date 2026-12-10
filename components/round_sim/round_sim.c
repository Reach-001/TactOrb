#include "round_sim.h"
#include "board_pins.h"
#include "lcd_ili9341v.h"
#include "touch_ft6336g.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "round_sim";

/* LVGL draw buffer height in logical 466-wide lines (466 * 40 * 2 = 37,280 bytes in internal SRAM) */
#define LV_DRAW_BUF_LINES       40
/* Physical DMA output strip height (215 * 32 * 2 = 13,760 bytes in DMA RAM) */
#define PHY_DMA_STRIP_LINES     32

/* Subtle metallic dark-silver bezel color (native RGB565 -> pre-swapped BE at init) */
#define BEZEL_COLOR_RGB565      0x4228u /* ~RGB(66, 68, 66) */

static uint16_t *s_vfb = NULL;          /* 466 x 466 native RGB565 virtual framebuffer in PSRAM */
static lv_color_t *s_lv_buf = NULL;     /* LVGL render buffer in internal SRAM */
static uint16_t *s_dma_strip = NULL;    /* Physical DMA strip buffer (BE RGB565) */

static lv_disp_draw_buf_t s_draw_buf;
static lv_disp_drv_t s_disp_drv;
static lv_disp_t *s_disp = NULL;

static lv_indev_drv_t s_indev_drv;
static lv_indev_t *s_indev = NULL;

/* Precomputed downscaling LUTs: physical active coord [0..210] -> two logical samples in [0..465] */
static uint16_t s_src_x0[ROUND_SIM_PHY_DIAMETER];
static uint16_t s_src_x1[ROUND_SIM_PHY_DIAMETER];
static uint16_t s_src_y0[ROUND_SIM_PHY_DIAMETER];
static uint16_t s_src_y1[ROUND_SIM_PHY_DIAMETER];

/* Precomputed horizontal spans for each row by in [0..214] */
static int16_t s_active_xmin[ROUND_SIM_BOX_SIZE];
static int16_t s_active_xmax[ROUND_SIM_BOX_SIZE];
static int16_t s_outer_xmin[ROUND_SIM_BOX_SIZE];
static int16_t s_outer_xmax[ROUND_SIM_BOX_SIZE];

/* Dirty bounding box in physical box coordinates [0..214] */
static int s_dirty_x1 = ROUND_SIM_BOX_SIZE;
static int s_dirty_y1 = ROUND_SIM_BOX_SIZE;
static int s_dirty_x2 = -1;
static int s_dirty_y2 = -1;

static round_sim_mode_t s_mode = ROUND_SIM_MODE_BEZEL;
static round_sim_stats_t s_stats = {0};

static uint32_t s_frame_count = 0;
static int64_t s_fps_window_start_us = 0;
static int64_t s_last_debug_draw_us = 0;

/* BOOT button debounce state */
static bool s_boot_last_low = false;
static int64_t s_boot_press_us = 0;

static inline uint16_t swap16(uint16_t v)
{
    return (uint16_t)((v >> 8) | (v << 8));
}

/* Exact, overflow-free average of two native RGB565 pixels (preserves full 0xFFFF white) */
static inline uint16_t avg2_rgb565(uint16_t a, uint16_t b)
{
    return (uint16_t)((a & b) + (((a ^ b) & 0xF7DEu) >> 1));
}

static inline uint16_t avg4_rgb565(uint16_t p00, uint16_t p01, uint16_t p10, uint16_t p11)
{
    return avg2_rgb565(avg2_rgb565(p00, p01), avg2_rgb565(p10, p11));
}

static void build_luts(void)
{
    const float scale = (float)ROUND_SIM_LOGICAL_W / (float)ROUND_SIM_PHY_DIAMETER;

    for (int p = 0; p < ROUND_SIM_PHY_DIAMETER; p++) {
        int s0 = (int)floorf(((float)p + 0.25f) * scale);
        int s1 = (int)floorf(((float)p + 0.75f) * scale);
        if (s0 < 0) s0 = 0;
        if (s0 >= ROUND_SIM_LOGICAL_W) s0 = ROUND_SIM_LOGICAL_W - 1;
        if (s1 < 0) s1 = 0;
        if (s1 >= ROUND_SIM_LOGICAL_W) s1 = ROUND_SIM_LOGICAL_W - 1;
        s_src_x0[p] = (uint16_t)s0;
        s_src_x1[p] = (uint16_t)s1;
        s_src_y0[p] = (uint16_t)s0;
        s_src_y1[p] = (uint16_t)s1;
    }

    const float center = (float)(ROUND_SIM_BOX_SIZE - 1) * 0.5f;   /* 107.0f */
    const float r_active = (float)ROUND_SIM_PHY_DIAMETER * 0.5f;  /* 105.5f -> 211 px = 37.98mm */
    const float r_outer = r_active + 1.5f;                        /* ~1.5px bezel right outside 38mm */
    const float r_active_sq = r_active * r_active;
    const float r_outer_sq = r_outer * r_outer;

    for (int by = 0; by < ROUND_SIM_BOX_SIZE; by++) {
        float dy = (float)by - center;
        float dy2 = dy * dy;

        int16_t a_min = ROUND_SIM_BOX_SIZE;
        int16_t a_max = -1;
        int16_t o_min = ROUND_SIM_BOX_SIZE;
        int16_t o_max = -1;

        for (int bx = 0; bx < ROUND_SIM_BOX_SIZE; bx++) {
            float dx = (float)bx - center;
            float d2 = dx * dx + dy2;
            if (d2 <= r_outer_sq) {
                if (bx < o_min) o_min = (int16_t)bx;
                if (bx > o_max) o_max = (int16_t)bx;
            }
            if (d2 <= r_active_sq) {
                /* Ensure pixel also maps inside [0..ROUND_SIM_PHY_DIAMETER-1] */
                int px = bx - ROUND_SIM_BEZEL_PAD;
                int py = by - ROUND_SIM_BEZEL_PAD;
                if (px >= 0 && px < ROUND_SIM_PHY_DIAMETER &&
                    py >= 0 && py < ROUND_SIM_PHY_DIAMETER) {
                    if (bx < a_min) a_min = (int16_t)bx;
                    if (bx > a_max) a_max = (int16_t)bx;
                }
            }
        }
        s_active_xmin[by] = a_min;
        s_active_xmax[by] = a_max;
        s_outer_xmin[by] = o_min;
        s_outer_xmax[by] = o_max;
    }
}

/* Downsample and push physical box region [bx1..bx2, by1..by2] to ILI9341V */
static void push_physical_region(int bx1, int by1, int bx2, int by2)
{
    if (bx1 < 0) bx1 = 0;
    if (by1 < 0) by1 = 0;
    if (bx2 >= ROUND_SIM_BOX_SIZE) bx2 = ROUND_SIM_BOX_SIZE - 1;
    if (by2 >= ROUND_SIM_BOX_SIZE) by2 = ROUND_SIM_BOX_SIZE - 1;
    if (bx1 > bx2 || by1 > by2) {
        return;
    }

    int64_t t0 = esp_timer_get_time();

    const int width = bx2 - bx1 + 1;
    const uint16_t bezel_be = (s_mode == ROUND_SIM_MODE_CLEAN) ? 0x0000u : swap16(BEZEL_COLOR_RGB565);

    for (int strip_y = by1; strip_y <= by2; strip_y += PHY_DMA_STRIP_LINES) {
        int strip_end = strip_y + PHY_DMA_STRIP_LINES - 1;
        if (strip_end > by2) {
            strip_end = by2;
        }
        int strip_h = strip_end - strip_y + 1;

        for (int row = 0; row < strip_h; row++) {
            int by = strip_y + row;
            uint16_t *dst = s_dma_strip + row * width;

            int o_min = s_outer_xmin[by];
            int o_max = s_outer_xmax[by];
            int a_min = s_active_xmin[by];
            int a_max = s_active_xmax[by];

            /* Fast path: entire span is outside outer circle */
            if (o_min > o_max || bx2 < o_min || bx1 > o_max) {
                memset(dst, 0, (size_t)width * sizeof(uint16_t));
                continue;
            }

            /* Pre-fill row to black */
            memset(dst, 0, (size_t)width * sizeof(uint16_t));

            /* Draw bezel ring pixels if enabled */
            if (bezel_be != 0) {
                int bz_start = (o_min > bx1) ? o_min : bx1;
                int bz_end = (o_max < bx2) ? o_max : bx2;
                if (a_min > a_max) {
                    /* Top/bottom bezel cap row */
                    for (int bx = bz_start; bx <= bz_end; bx++) {
                        dst[bx - bx1] = bezel_be;
                    }
                } else {
                    int left_end = (a_min - 1 < bz_end) ? (a_min - 1) : bz_end;
                    for (int bx = bz_start; bx <= left_end; bx++) {
                        dst[bx - bx1] = bezel_be;
                    }
                    int right_start = (a_max + 1 > bz_start) ? (a_max + 1) : bz_start;
                    for (int bx = right_start; bx <= bz_end; bx++) {
                        dst[bx - bx1] = bezel_be;
                    }
                }
            }

            /* Active 38mm circular interior: 2x2 area-averaged downsampling from 466x466 VFB */
            if (a_min <= a_max) {
                int act_start = (a_min > bx1) ? a_min : bx1;
                int act_end = (a_max < bx2) ? a_max : bx2;
                if (act_start <= act_end) {
                    int py = by - ROUND_SIM_BEZEL_PAD;
                    const uint16_t *src_row0 = s_vfb + (size_t)s_src_y0[py] * ROUND_SIM_LOGICAL_W;
                    const uint16_t *src_row1 = s_vfb + (size_t)s_src_y1[py] * ROUND_SIM_LOGICAL_W;

                    for (int bx = act_start; bx <= act_end; bx++) {
                        int px = bx - ROUND_SIM_BEZEL_PAD;
                        uint16_t sx0 = s_src_x0[px];
                        uint16_t sx1 = s_src_x1[px];

                        uint16_t p00 = src_row0[sx0];
                        uint16_t p01 = src_row0[sx1];
                        uint16_t p10 = src_row1[sx0];
                        uint16_t p11 = src_row1[sx1];

                        uint16_t avg = avg4_rgb565(p00, p01, p10, p11);
                        dst[bx - bx1] = swap16(avg);
                    }
                }
            }
        }

        lcd_ili9341v_draw_bitmap_be(
            ROUND_SIM_BOX_X0 + bx1,
            ROUND_SIM_BOX_Y0 + strip_y,
            ROUND_SIM_BOX_X0 + bx2,
            ROUND_SIM_BOX_Y0 + strip_end,
            s_dma_strip
        );
    }

    s_stats.last_flush_us = (uint32_t)(esp_timer_get_time() - t0);
    s_frame_count++;
    int64_t now = esp_timer_get_time();
    if (s_fps_window_start_us == 0) {
        s_fps_window_start_us = now;
    } else if (now - s_fps_window_start_us >= 1000000) {
        s_stats.fps = (float)s_frame_count * 1000000.0f / (float)(now - s_fps_window_start_us);
        s_frame_count = 0;
        s_fps_window_start_us = now;
    }
}

static void lvgl_flush_cb(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *color_p)
{
    int x1 = area->x1;
    int y1 = area->y1;
    int x2 = area->x2;
    int y2 = area->y2;

    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 >= ROUND_SIM_LOGICAL_W) x2 = ROUND_SIM_LOGICAL_W - 1;
    if (y2 >= ROUND_SIM_LOGICAL_H) y2 = ROUND_SIM_LOGICAL_H - 1;

    int w = x2 - x1 + 1;
    if (w > 0 && y1 <= y2) {
        /* Copy LVGL rendered strip into 466x466 virtual framebuffer in PSRAM */
        const uint16_t *src = (const uint16_t *)color_p;
        for (int y = y1; y <= y2; y++) {
            memcpy(s_vfb + (size_t)y * ROUND_SIM_LOGICAL_W + x1, src, (size_t)w * sizeof(uint16_t));
            src += w;
        }

        /* Map logical dirty box -> physical box [0..214] (with 1px safety margin for 2x2 filter) */
        int px1 = (x1 * ROUND_SIM_PHY_DIAMETER) / ROUND_SIM_LOGICAL_W;
        int py1 = (y1 * ROUND_SIM_PHY_DIAMETER) / ROUND_SIM_LOGICAL_H;
        int px2 = ((x2 + 1) * ROUND_SIM_PHY_DIAMETER) / ROUND_SIM_LOGICAL_W;
        int py2 = ((y2 + 1) * ROUND_SIM_PHY_DIAMETER) / ROUND_SIM_LOGICAL_H;

        int bx1 = px1 + ROUND_SIM_BEZEL_PAD - 1;
        int by1 = py1 + ROUND_SIM_BEZEL_PAD - 1;
        int bx2 = px2 + ROUND_SIM_BEZEL_PAD + 1;
        int by2 = py2 + ROUND_SIM_BEZEL_PAD + 1;

        if (bx1 < s_dirty_x1) s_dirty_x1 = bx1;
        if (by1 < s_dirty_y1) s_dirty_y1 = by1;
        if (bx2 > s_dirty_x2) s_dirty_x2 = bx2;
        if (by2 > s_dirty_y2) s_dirty_y2 = by2;
    }

    if (lv_disp_flush_is_last(drv) && s_dirty_x1 <= s_dirty_x2 && s_dirty_y1 <= s_dirty_y2) {
        push_physical_region(s_dirty_x1, s_dirty_y1, s_dirty_x2, s_dirty_y2);
        s_dirty_x1 = ROUND_SIM_BOX_SIZE;
        s_dirty_y1 = ROUND_SIM_BOX_SIZE;
        s_dirty_x2 = -1;
        s_dirty_y2 = -1;
    }

    lv_disp_flush_ready(drv);
}

static void lvgl_touch_read_cb(lv_indev_drv_t *drv, lv_indev_data_t *data)
{
    (void)drv;
    static int16_t last_lx = ROUND_SIM_LOGICAL_W / 2;
    static int16_t last_ly = ROUND_SIM_LOGICAL_H / 2;

    touch_point_t pt = {0};
    if (touch_ft6336g_read(&pt) == ESP_OK && pt.pressed) {
        s_stats.phy_x = pt.x;
        s_stats.phy_y = pt.y;

        /* Check if physical touch lies within 38mm circle (+4px edge tolerance) */
        const float cx = (float)ROUND_SIM_ACTIVE_X0 + (float)(ROUND_SIM_PHY_DIAMETER - 1) * 0.5f;
        const float cy = (float)ROUND_SIM_ACTIVE_Y0 + (float)(ROUND_SIM_PHY_DIAMETER - 1) * 0.5f;
        const float max_r = (float)ROUND_SIM_PHY_DIAMETER * 0.5f + 4.0f;
        float dx = (float)pt.x - cx;
        float dy = (float)pt.y - cy;

        if (dx * dx + dy * dy <= max_r * max_r) {
            int32_t lx = ((int32_t)(pt.x - ROUND_SIM_ACTIVE_X0) * ROUND_SIM_LOGICAL_W) / ROUND_SIM_PHY_DIAMETER;
            int32_t ly = ((int32_t)(pt.y - ROUND_SIM_ACTIVE_Y0) * ROUND_SIM_LOGICAL_H) / ROUND_SIM_PHY_DIAMETER;

            if (lx < 0) lx = 0;
            if (lx >= ROUND_SIM_LOGICAL_W) lx = ROUND_SIM_LOGICAL_W - 1;
            if (ly < 0) ly = 0;
            if (ly >= ROUND_SIM_LOGICAL_H) ly = ROUND_SIM_LOGICAL_H - 1;

            last_lx = (int16_t)lx;
            last_ly = (int16_t)ly;
            s_stats.pressed = true;
            s_stats.logical_x = last_lx;
            s_stats.logical_y = last_ly;

            data->state = LV_INDEV_STATE_PR;
            data->point.x = last_lx;
            data->point.y = last_ly;
            return;
        }
    }

    s_stats.pressed = false;
    data->state = LV_INDEV_STATE_REL;
    data->point.x = last_lx;
    data->point.y = last_ly;
}

static void lvgl_tick_cb(void *arg)
{
    (void)arg;
    lv_tick_inc(5);
}

static void draw_debug_margins(bool clear_only)
{
    if (clear_only) {
        lcd_ili9341v_fill_rect(0, 0, BOARD_LCD_PHY_W - 1, ROUND_SIM_BOX_Y0 - 1, 0x0000);
        lcd_ili9341v_fill_rect(0, ROUND_SIM_BOX_Y0 + ROUND_SIM_BOX_SIZE,
                               BOARD_LCD_PHY_W - 1, BOARD_LCD_PHY_H - 1, 0x0000);
        return;
    }

    char line[48];
    const uint16_t col_title = 0x7BEF; /* light gray */
    const uint16_t col_accent = 0x07FF; /* cyan */
    const uint16_t col_dim = 0x52AA;

    /* Top margin (y = 0..51) */
    lcd_ili9341v_draw_text_5x7(12, 8, "ROUND SIM: 38.0mm (37.98mm)", col_accent, 0x0000);
    snprintf(line, sizeof(line), "466x466 -> %dpx | %.1f FPS  ",
             ROUND_SIM_PHY_DIAMETER, (double)s_stats.fps);
    lcd_ili9341v_draw_text_5x7(12, 22, line, col_title, 0x0000);

    /* Subtle 38mm horizontal ruler ticks right above circle (x = 14..224 -> 211px = 38mm) */
    lcd_ili9341v_fill_rect(ROUND_SIM_ACTIVE_X0, 40,
                           ROUND_SIM_ACTIVE_X0 + ROUND_SIM_PHY_DIAMETER - 1, 40, col_dim);
    lcd_ili9341v_fill_rect(ROUND_SIM_ACTIVE_X0, 37, ROUND_SIM_ACTIVE_X0, 43, col_accent);
    lcd_ili9341v_fill_rect(ROUND_SIM_ACTIVE_X0 + ROUND_SIM_PHY_DIAMETER - 1, 37,
                           ROUND_SIM_ACTIVE_X0 + ROUND_SIM_PHY_DIAMETER - 1, 43, col_accent);

    /* Bottom margin (y = 267..319) */
    if (s_stats.pressed) {
        snprintf(line, sizeof(line), "TP: (%3d,%3d)  Flush:%2lu.%lums ",
                 s_stats.logical_x, s_stats.logical_y,
                 (unsigned long)(s_stats.last_flush_us / 1000),
                 (unsigned long)((s_stats.last_flush_us % 1000) / 100));
    } else {
        snprintf(line, sizeof(line), "TP: ---  Flush:%2lu.%lums      ",
                 (unsigned long)(s_stats.last_flush_us / 1000),
                 (unsigned long)((s_stats.last_flush_us % 1000) / 100));
    }
    lcd_ili9341v_draw_text_5x7(12, 278, line, col_title, 0x0000);
    lcd_ili9341v_draw_text_5x7(12, 296, "BOOT btn: Bezel/Debug/Clean", col_dim, 0x0000);
}

static void boot_btn_init(void)
{
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << BOARD_PIN_BOOT_BTN),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&cfg);
}

esp_err_t round_sim_init(void)
{
    esp_err_t err;

    err = lcd_ili9341v_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "LCD init failed: %s", esp_err_to_name(err));
        return err;
    }

    err = touch_ft6336g_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Touch init warning: %s", esp_err_to_name(err));
    }

    boot_btn_init();
    build_luts();

    /* Allocate 466x466 virtual framebuffer in 8MB OPI PSRAM */
    size_t vfb_bytes = (size_t)ROUND_SIM_LOGICAL_W * ROUND_SIM_LOGICAL_H * sizeof(uint16_t);
    s_vfb = heap_caps_calloc(1, vfb_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_vfb) {
        ESP_LOGE(TAG, "Failed to allocate %u-byte virtual FB in PSRAM", (unsigned)vfb_bytes);
        return ESP_ERR_NO_MEM;
    }

    /* Allocate LVGL draw buffer in fast internal SRAM */
    size_t lv_buf_px = (size_t)ROUND_SIM_LOGICAL_W * LV_DRAW_BUF_LINES;
    s_lv_buf = heap_caps_malloc(lv_buf_px * sizeof(lv_color_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_lv_buf) {
        s_lv_buf = heap_caps_malloc(lv_buf_px * sizeof(lv_color_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!s_lv_buf) {
        return ESP_ERR_NO_MEM;
    }

    /* Allocate physical SPI DMA strip buffer */
    s_dma_strip = heap_caps_malloc((size_t)ROUND_SIM_BOX_SIZE * PHY_DMA_STRIP_LINES * sizeof(uint16_t),
                                   MALLOC_CAP_DMA);
    if (!s_dma_strip) {
        return ESP_ERR_NO_MEM;
    }

    /* Initialize LVGL */
    lv_init();

    const esp_timer_create_args_t tick_args = {
        .callback = lvgl_tick_cb,
        .name = "lvgl_tick",
    };
    esp_timer_handle_t tick_timer = NULL;
    err = esp_timer_create(&tick_args, &tick_timer);
    if (err != ESP_OK) return err;
    err = esp_timer_start_periodic(tick_timer, 5000); /* 5 ms tick */
    if (err != ESP_OK) return err;

    /* Register 466x466 virtual display driver */
    lv_disp_draw_buf_init(&s_draw_buf, s_lv_buf, NULL, lv_buf_px);
    lv_disp_drv_init(&s_disp_drv);
    s_disp_drv.hor_res = ROUND_SIM_LOGICAL_W;
    s_disp_drv.ver_res = ROUND_SIM_LOGICAL_H;
    s_disp_drv.flush_cb = lvgl_flush_cb;
    s_disp_drv.draw_buf = &s_draw_buf;
    s_disp = lv_disp_drv_register(&s_disp_drv);

    /* Register mapped circular touch input driver */
    lv_indev_drv_init(&s_indev_drv);
    s_indev_drv.type = LV_INDEV_TYPE_POINTER;
    s_indev_drv.read_cb = lvgl_touch_read_cb;
    s_indev = lv_indev_drv_register(&s_indev_drv);

    ESP_LOGI(TAG, "Round Screen Simulator ready: logical %dx%d -> physical %dpx (%.2f mm @ %.2f mm/px), origin=(%d,%d)",
             ROUND_SIM_LOGICAL_W, ROUND_SIM_LOGICAL_H,
             ROUND_SIM_PHY_DIAMETER,
             (double)ROUND_SIM_PHY_DIAMETER * (double)BOARD_LCD_PIXEL_PITCH_MM,
             (double)BOARD_LCD_PIXEL_PITCH_MM,
             ROUND_SIM_ACTIVE_X0, ROUND_SIM_ACTIVE_Y0);
    return ESP_OK;
}

void round_sim_redraw_all(void)
{
    push_physical_region(0, 0, ROUND_SIM_BOX_SIZE - 1, ROUND_SIM_BOX_SIZE - 1);
}

void round_sim_set_mode(round_sim_mode_t mode)
{
    if (mode >= ROUND_SIM_MODE_COUNT) {
        mode = ROUND_SIM_MODE_BEZEL;
    }
    s_mode = mode;
    if (s_mode == ROUND_SIM_MODE_DEBUG) {
        draw_debug_margins(false);
    } else {
        draw_debug_margins(true);
    }
    round_sim_redraw_all();
    ESP_LOGI(TAG, "Overlay mode switched to %d", (int)s_mode);
}

round_sim_mode_t round_sim_get_mode(void)
{
    return s_mode;
}

void round_sim_cycle_mode(void)
{
    round_sim_set_mode((round_sim_mode_t)((s_mode + 1) % ROUND_SIM_MODE_COUNT));
}

void round_sim_poll(void)
{
    int64_t now = esp_timer_get_time();

    /* Debounced BOOT button (GPIO0) cycles Bezel -> Debug -> Clean */
    bool low = (gpio_get_level(BOARD_PIN_BOOT_BTN) == 0);
    if (low && !s_boot_last_low) {
        s_boot_press_us = now;
    } else if (!low && s_boot_last_low) {
        if (now - s_boot_press_us >= 30000) { /* >= 30ms click */
            round_sim_cycle_mode();
        }
    }
    s_boot_last_low = low;

    /* Refresh debug margin metrics at ~5 Hz */
    if (s_mode == ROUND_SIM_MODE_DEBUG && (now - s_last_debug_draw_us >= 200000)) {
        s_last_debug_draw_us = now;
        draw_debug_margins(false);
    }
}

void round_sim_get_stats(round_sim_stats_t *out)
{
    if (out) {
        *out = s_stats;
    }
}

lv_disp_t *round_sim_get_disp(void)
{
    return s_disp;
}

lv_indev_t *round_sim_get_indev(void)
{
    return s_indev;
}
