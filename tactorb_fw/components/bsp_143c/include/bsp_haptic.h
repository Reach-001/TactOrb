#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BSP_HAPTIC_GAIN_MIN 15
#define BSP_HAPTIC_GAIN_MAX 100

typedef enum {
    BSP_HAPTIC_CLICK = 0,   /* Single balanced confirmation pulse */
    BSP_HAPTIC_DOUBLE,      /* Crisp double-tap (two clicks with a 65ms gap) */
    BSP_HAPTIC_TICK,        /* Ultra-short mechanical rotary crown micro-detent */
    BSP_HAPTIC_THUMP,       /* Heavy damped low-end impact */
    BSP_HAPTIC_BUZZ,        /* 250ms pure sine at current freq_hz (for F0 resonance sweep) */
    /* Semantic effects (UIFeedbackGenerator-style). UI code should prefer these. */
    BSP_HAPTIC_TAP,         /* Button press: TICK waveform at 60% of master gain */
    BSP_HAPTIC_SUCCESS,     /* Result OK: Soft TICK then CLICK (rising) */
    BSP_HAPTIC_ERROR,       /* Rejected: three fading TICKs */
    BSP_HAPTIC_ALARM,       /* Pomodoro / timer alert: strong resonant double-burst */
} bsp_haptic_effect_t;

/* Semantic aliases used by the UI layer. */
#define HAP_SELECTION  BSP_HAPTIC_TICK    /* wheel detent, slider step, preview change */
#define HAP_TAP        BSP_HAPTIC_TAP     /* any button press */
#define HAP_CONFIRM    BSP_HAPTIC_CLICK   /* start, apply, confirm */
#define HAP_SUCCESS    BSP_HAPTIC_SUCCESS /* operation completed */
#define HAP_ERROR      BSP_HAPTIC_ERROR   /* operation failed */
#define HAP_IMPACT     BSP_HAPTIC_THUMP   /* heavy physical impact */
#define HAP_ALARM      BSP_HAPTIC_ALARM   /* strong resonant tabletop timer alarm */

typedef enum {
    BSP_HAPTIC_RAIL_5V0 = 0,   /* Legacy value, unavailable on AW86927 */
    BSP_HAPTIC_RAIL_5V5,       /* Legacy value, unavailable on AW86927 */
    BSP_HAPTIC_RAIL_6V0,       /* 6.0V Auto-Boost (safe default for 9R iPhone 16P LRA) */
    BSP_HAPTIC_RAIL_6V5,       /* 6.5V Auto-Boost (max safe rail for 9R LRA; avoids >=7.5V OCD latch) */
} bsp_haptic_rail_t;

typedef struct {
    bool ready;
    uint8_t i2c_addr;
    uint16_t chip_id;
    uint16_t freq_hz;          /* Active drive frequency (80..240 Hz) */
    uint8_t gain_pct;          /* Master gain, 20..100 % */
    bsp_haptic_rail_t rail;
    uint8_t last_sysint;       /* Last read SYSINT (0x02) fault/done flags */
    uint32_t play_count;
    /* F0 auto-calibration (AW86927 CONT-mode BEMF detection, datasheet §CONT) */
    uint16_t f0_hz;            /* Measured LRA resonance, 0 = not measured yet */
    bool f0_valid;             /* True when f0_hz passed the spread check */
    bool f0_calibrating;       /* True while a calibration run is in progress */
    uint16_t f0_code;          /* Raw CONTRD14/15 code: F0 = 384000 / code */
    uint32_t fault_count;      /* Total real-fault (SCP/UVL/OCD/OT) events seen */
    bool fault_locked;         /* Paused until a successful recheck. */
    bool checking;
    uint32_t rl_mohm;
    char status_msg[64];
} bsp_haptic_status_t;

esp_err_t bsp_haptic_init(void);
bool bsp_haptic_is_ready(void);
esp_err_t bsp_haptic_recheck_async(void);

/* Non-blocking playback request (safe to call from LVGL UI thread) */
esp_err_t bsp_haptic_play_async(bsp_haptic_effect_t effect);

/* F0 auto-calibration: runs the chip-native BEMF detection 3x in a
 * background task, takes the median, sets freq_hz to the measured F0
 * and saves it to NVS. Safe to call from the LVGL thread; returns
 * ESP_ERR_INVALID_STATE if a calibration is already running. */
esp_err_t bsp_haptic_calibrate_f0_async(void);

/* Live tuning setters for LRA resonance exploration */
void bsp_haptic_set_freq(uint16_t freq_hz);
void bsp_haptic_set_gain(uint8_t gain_pct);
void bsp_haptic_set_rail(bsp_haptic_rail_t rail);

void bsp_haptic_get_status(bsp_haptic_status_t *out);

#ifdef __cplusplus
}
#endif
