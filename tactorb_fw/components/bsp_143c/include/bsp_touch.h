#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool pressed;
    uint16_t x;
    uint16_t y;
    uint32_t report_hz;
    uint32_t total_samples;
} bsp_touch_state_t;

esp_err_t bsp_touch_init(void);
lv_indev_t *bsp_touch_register_lvgl(lv_disp_t *disp);
void bsp_touch_get_state(bsp_touch_state_t *out);
bool bsp_touch_is_ready(void);

#ifdef __cplusplus
}
#endif
