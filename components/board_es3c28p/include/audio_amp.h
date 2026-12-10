#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize ES8311 audio codec (I2C0 0x18), I2S0 TX (4/5/7/8),
 *        and FM8002E/SC8002B speaker power amplifier enable (GPIO1, active LOW).
 *
 *        Note: Call after touch_ft6336g_init() (or round_sim_init()) so the shared
 *        I2C0 bus is already created; if not yet created, audio_amp_init creates it.
 *
 * @param sample_rate_hz Supported rates: 8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000.
 */
esp_err_t audio_amp_init(uint32_t sample_rate_hz);

/**
 * @brief Check whether ES8311 & I2S audio amplifier initialized successfully.
 */
bool audio_amp_is_ready(void);

/**
 * @brief Get configured I2S sample rate in Hz.
 */
uint32_t audio_amp_get_sample_rate(void);

/**
 * @brief Enable or shutdown the FM8002E/SC8002B power amplifier (GPIO1: LOW=ON, HIGH=OFF).
 */
esp_err_t audio_amp_set_pa_enable(bool enable);

/**
 * @brief Set ES8311 DAC playback volume (0..100%).
 */
esp_err_t audio_amp_set_volume(uint8_t percent);

/**
 * @brief Get current volume setting (0..100%).
 */
uint8_t audio_amp_get_volume(void);

/**
 * @brief Mute or unmute ES8311 DAC output.
 */
esp_err_t audio_amp_set_mute(bool mute);

/**
 * @brief Write stereo interleaved 16-bit signed PCM frames (L, R, L, R...) to I2S TX.
 */
esp_err_t audio_amp_write_pcm(const int16_t *stereo_pcm, size_t frame_count, uint32_t timeout_ms);

/**
 * @brief Write mono 16-bit signed PCM samples (duplicated to both L/R slots).
 */
esp_err_t audio_amp_write_mono_pcm(const int16_t *mono_pcm, size_t sample_count, uint32_t timeout_ms);

/**
 * @brief Blocking playback of a click-free sine wave tone (with smooth fade-in/out envelope).
 *
 * @param freq_hz     Tone frequency in Hz (e.g. 440, 880, 1000)
 * @param duration_ms Duration in milliseconds
 * @param amplitude   Normalized amplitude 0.0f..1.0f (recommended 0.4f..0.7f)
 */
esp_err_t audio_amp_play_tone(uint32_t freq_hz, uint32_t duration_ms, float amplitude);

/**
 * @brief Trigger a non-blocking 3-note chime (C5-E5-G5) in a background task.
 *        Automatically enables FM8002E PA before playback and shuts it down afterward.
 */
esp_err_t audio_amp_play_chime_async(void);

#ifdef __cplusplus
}
#endif
