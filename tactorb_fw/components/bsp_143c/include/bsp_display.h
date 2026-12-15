#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t fps;
    uint32_t last_frame_us;
    uint32_t max_frame_us;
    uint32_t total_frames;
    uint32_t flush_cnt;
    uint32_t isr_cnt;
    int stage;
} bsp_display_stats_t;

esp_err_t bsp_display_init(void);
esp_err_t bsp_display_set_brightness(uint8_t percent);
uint8_t bsp_display_get_brightness(void);
esp_err_t bsp_display_sleep(void);

bool bsp_display_lock(uint32_t timeout_ms);
void bsp_display_unlock(void);

void bsp_display_get_stats(bsp_display_stats_t *stats);
lv_disp_t *bsp_display_get_lv_disp(void);

/** Optional zero-copy post-render band compositor invoked on Core 1 right before
 * QSPI DMA flush (used by System Liquid Aura to Screen-blend over any live UI). */
typedef void (*bsp_display_post_blend_cb_t)(const lv_area_t *area, lv_color_t *color_map);
void bsp_display_set_post_blend_cb(bsp_display_post_blend_cb_t cb);

/** Ultra-fast direct ping-pong QSPI DMA frame streamer (bypasses LVGL widget
 * re-rasterization on Core 1 for locked 60FPS full-circle 2D Liquid Aura!).
 * Must be called from Core 1 LVGL task (holding bsp_display_lock). */
typedef void (*bsp_display_band_fill_cb_t)(int y1, int y2, int x1, int x2, lv_color_t *dst);
void bsp_display_stream_frame(bsp_display_band_fill_cb_t fill_cb, bool full_circle, int margin_px);

#ifdef __cplusplus
}
#endif
