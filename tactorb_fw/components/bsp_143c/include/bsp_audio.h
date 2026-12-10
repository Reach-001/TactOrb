#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BSP_AUDIO_STATE_IDLE = 0,
    BSP_AUDIO_STATE_PLAYING_CHIME,
    BSP_AUDIO_STATE_RECORDING,
    BSP_AUDIO_STATE_PLAYING_REC,
} bsp_audio_state_t;

typedef struct {
    bool speaker_ready;
    bool mic_ready;
    bsp_audio_state_t state;
    uint8_t mic1_level; /* 0..100 */
    uint8_t mic2_level; /* 0..100 */
    uint8_t volume;     /* 0..100 */
} bsp_audio_status_t;

esp_err_t bsp_audio_init(void);
esp_err_t bsp_audio_set_volume(uint8_t percent);
esp_err_t bsp_audio_play_chime_async(void);
esp_err_t bsp_audio_record_and_replay_async(uint32_t duration_ms);
void bsp_audio_set_monitor_enabled(bool enable);
void bsp_audio_get_status(bsp_audio_status_t *out);

#ifdef __cplusplus
}
#endif
