#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 38.0mm Diameter, 466x466 Round Screen Simulator Geometry
 *
 * Host LCD: 2.8" IPS (QD2833 / ILI9341V)
 *   - Physical resolution : 240 x 320 px
 *   - Active display area : 43.20 mm x 57.60 mm
 *   - Physical pixel pitch: 0.180 mm/px (43.20 / 240 = 0.18, 57.60 / 320 = 0.18)
 *
 * Simulated Round Screen:
 *   - Physical diameter   : 38.0 mm
 *   - Mapped physical px  : 38.0 / 0.18 = 211.11 px -> 211 px (37.98 mm, -0.02 mm)
 *   - Virtual resolution  : 466 x 466 px (downscaled 2.2085:1 with 2x2 area filter)
 * ============================================================================ */

#define ROUND_SIM_DIAMETER_MM       38.0f
#define ROUND_SIM_LOGICAL_W         466
#define ROUND_SIM_LOGICAL_H         466

/* Exact 1:1 physical diameter on 2.8" 240x320 screen (211 * 0.18mm = 37.98mm) */
#define ROUND_SIM_PHY_DIAMETER      211
#define ROUND_SIM_BEZEL_PAD         2
#define ROUND_SIM_BOX_SIZE          (ROUND_SIM_PHY_DIAMETER + 2 * ROUND_SIM_BEZEL_PAD) /* 215 */

/* Centered on 240x320 portrait screen */
#define ROUND_SIM_BOX_X0            ((240 - ROUND_SIM_BOX_SIZE) / 2)   /* 12 */
#define ROUND_SIM_BOX_Y0            ((320 - ROUND_SIM_BOX_SIZE) / 2)   /* 52 */
#define ROUND_SIM_ACTIVE_X0         (ROUND_SIM_BOX_X0 + ROUND_SIM_BEZEL_PAD) /* 14 */
#define ROUND_SIM_ACTIVE_Y0         (ROUND_SIM_BOX_Y0 + ROUND_SIM_BEZEL_PAD) /* 54 */

typedef enum {
    ROUND_SIM_MODE_BEZEL = 0,   /* 38mm active circle + subtle 1px metallic bezel, black margins */
    ROUND_SIM_MODE_DEBUG,       /* Bezel + top/bottom margin debug info (spec, FPS, touch xy) */
    ROUND_SIM_MODE_CLEAN,       /* Pure black mask outside 38mm circle (no bezel, no text) */
    ROUND_SIM_MODE_COUNT
} round_sim_mode_t;

typedef struct {
    bool pressed;
    int16_t logical_x;          /* 0..465 */
    int16_t logical_y;          /* 0..465 */
    int16_t phy_x;              /* 0..239 */
    int16_t phy_y;              /* 0..319 */
    float fps;
    uint32_t last_flush_us;
} round_sim_stats_t;

/**
 * @brief Initialize LCD, Touch, LVGL, virtual 466x466 framebuffer (in PSRAM),
 *        circular mask LUTs, and register 466x466 LVGL display + touch drivers.
 */
esp_err_t round_sim_init(void);

/**
 * @brief Set/get display overlay mode (bezel / debug / clean).
 */
void round_sim_set_mode(round_sim_mode_t mode);
round_sim_mode_t round_sim_get_mode(void);
void round_sim_cycle_mode(void);

/**
 * @brief Force a full refresh of the 215x215 physical viewport from the 466x466 virtual FB.
 */
void round_sim_redraw_all(void);

/**
 * @brief Periodic service call (updates debug margin text if in DEBUG mode, polls BOOT button).
 *        Call from main loop alongside lv_timer_handler().
 */
void round_sim_poll(void);

/**
 * @brief Get latest simulator statistics (FPS, flush time, touch coords).
 */
void round_sim_get_stats(round_sim_stats_t *out);

/**
 * @brief Get registered LVGL display & input device handles.
 */
lv_disp_t *round_sim_get_disp(void);
lv_indev_t *round_sim_get_indev(void);

#ifdef __cplusplus
}
#endif
