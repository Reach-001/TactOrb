#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* iPhone 6 (4.7") LRA: default 180 Hz, clean unclipped ES8311 DAC gain (~78% = +3.5 dB) */
#define HAPTIC_LRA_DEFAULT_FREQ_HZ      180
#define HAPTIC_LRA_DEFAULT_GAIN_PCT     78

typedef enum {
    HAPTIC_TICK = 0,        /* Razor-sharp 1.0-cycle snap + 0.5-cycle active brake (~8 ms) */
    HAPTIC_CLICK,           /* Crisp 1.5-cycle Taptic click + 1.0-cycle brake (~13 ms) */
    HAPTIC_HEAVY_CLICK,     /* Solid 2.0-cycle deeper thud + 1.0-cycle brake (~17 ms) */
    HAPTIC_DOUBLE_CLICK,    /* Crisp double tap confirmation */
    HAPTIC_ALERT_BUZZ,      /* 3-pulse rhythmic notification */
    HAPTIC_FREQ_SWEEP,      /* 150..230 Hz stepped resonance sweep */
    HAPTIC_EFFECT_COUNT
} haptic_effect_t;

esp_err_t haptic_lra_init(uint16_t resonant_freq_hz);
esp_err_t haptic_lra_play(haptic_effect_t effect);

/* Runtime resonant frequency tuning (140..250 Hz) */
void haptic_lra_set_freq(uint16_t freq_hz);
uint16_t haptic_lra_get_freq(void);

/* Runtime ES8311 DAC gain tuning (60..95%, ~75% = 0 dB, 78..84% = crisp sweet spot) */
void haptic_lra_set_gain(uint8_t gain_pct);
uint8_t haptic_lra_get_gain(void);

const char *haptic_lra_effect_name(haptic_effect_t effect);

#ifdef __cplusplus
}
#endif
