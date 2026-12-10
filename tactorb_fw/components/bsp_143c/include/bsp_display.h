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

bool bsp_display_lock(uint32_t timeout_ms);
void bsp_display_unlock(void);

void bsp_display_get_stats(bsp_display_stats_t *stats);
lv_disp_t *bsp_display_get_lv_disp(void);

#ifdef __cplusplus
}
#endif
