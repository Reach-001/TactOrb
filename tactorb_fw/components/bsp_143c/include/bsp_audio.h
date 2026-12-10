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
/* Blocking single-note player for coordinated audio+haptic sequences
 * (e.g. the boot welcome): plays one sine note through the speaker and
 * returns when the note has finished. Safe to call from any task, but
 * only one tone/chime may play at a time. */
esp_err_t bsp_audio_play_tone(uint16_t freq_hz, uint16_t dur_ms);
esp_err_t bsp_audio_record_and_replay_async(uint32_t duration_ms);
void bsp_audio_set_monitor_enabled(bool enable);
void bsp_audio_get_status(bsp_audio_status_t *out);

#ifdef __cplusplus
}
#endif
