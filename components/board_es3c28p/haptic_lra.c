#include "haptic_lra.h"
#include "audio_amp.h"

#include <math.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"

static const char *TAG = "haptic_lra";

#define HAPTIC_QUEUE_DEPTH      8
#define HAPTIC_PA_HOLD_MS       1200  /* Keep FM8002E awake 1.2s during tuning/scrolling for <2ms latency */
#define HAPTIC_PA_WAKEUP_MS     12
#define TWO_PI_F                6.283185307f
#define PI_F                    3.141592654f

static QueueHandle_t s_haptic_queue = NULL;
static uint16_t s_f0_hz = HAPTIC_LRA_DEFAULT_FREQ_HZ;
static uint8_t s_gain_pct = HAPTIC_LRA_DEFAULT_GAIN_PCT;
static bool s_inited = false;

static void stream_silence_ms(uint32_t ms)
{
    uint32_t fs = audio_amp_get_sample_rate();
    size_t total_frames = (size_t)(((uint64_t)fs * ms) / 1000ULL);
    int16_t zeros[128 * 2] = {0};
    size_t sent = 0;
    while (sent < total_frames) {
        size_t n = total_frames - sent;
        if (n > 128) n = 128;
        audio_amp_write_pcm(zeros, n, 200);
        sent += n;
    }
}

/**
 * @brief Synthesize an unclipped, crisp LRA transient pulse with 180-deg Active Braking.
 *        Clean sine drive (no square-wave clipping) + phase-inverted cosine-tapered brake
 *        stops mass ringing immediately for mechanical-switch crispness.
 */
static void stream_lra_pulse(uint16_t freq_hz, float drive_cycles, float drive_amp,
                             float brake_cycles, float brake_amp)
{
    uint32_t fs = audio_amp_get_sample_rate();
    if (fs == 0 || freq_hz == 0) return;

    float d_peak = 31500.0f * drive_amp;
    float b_peak = 31500.0f * brake_amp;

    size_t drive_frames = (size_t)lroundf(((float)fs * drive_cycles) / (float)freq_hz);
    size_t brake_frames = (size_t)lroundf(((float)fs * brake_cycles) / (float)freq_hz);
    size_t total_frames = drive_frames + brake_frames;
    if (total_frames == 0) return;

    const float phase_step = (TWO_PI_F * (float)freq_hz) / (float)fs;
    int16_t buf[256 * 2];
    size_t idx = 0;

    while (idx < total_frames) {
        size_t n = total_frames - idx;
        if (n > 256) n = 256;

        for (size_t i = 0; i < n; i++) {
            size_t cur = idx + i;
            float val;
            if (cur < drive_frames) {
                /* Clean resonant sine drive starting at zero-crossing for maximum initial impulse */
                val = sinf(phase_step * (float)cur) * d_peak;
            } else {
                /* 180-deg phase-inverted Active Braking with smooth cosine roll-off */
                size_t b_idx = cur - drive_frames;
                float u = (float)b_idx / (float)(brake_frames + 1);
                float env = 0.5f * (1.0f + cosf(PI_F * u)); /* 1.0 -> 0.0 */
                val = sinf(phase_step * (float)cur + PI_F) * b_peak * env;
            }
            int16_t s = (int16_t)val;
            buf[2 * i] = s;
            buf[2 * i + 1] = s;
        }

        audio_amp_write_pcm(buf, n, 300);
        idx += n;
    }
}

static void execute_effect(haptic_effect_t effect)
{
    uint16_t f0 = s_f0_hz;
    switch (effect) {
    case HAPTIC_TICK:
        /* Razor-sharp 1.0-cycle snap (~5.5ms) + 0.5-cycle active brake (~2.8ms) = ~8.3ms */
        stream_lra_pulse(f0, 1.0f, 0.90f, 0.5f, 0.85f);
        stream_silence_ms(6);
        break;

    case HAPTIC_CLICK:
        /* Crisp mechanical click: 1.5 cycles (~8.3ms) + 1.0 cycle brake (~5.5ms) = ~13.8ms */
        stream_lra_pulse(f0, 1.5f, 1.00f, 1.0f, 0.90f);
        stream_silence_ms(8);
        break;

    case HAPTIC_HEAVY_CLICK:
        /* Solid thud: 2.0 cycles slightly below f0 + 1.0 cycle brake */
        stream_lra_pulse((uint16_t)(f0 > 146 ? f0 - 6 : f0), 2.0f, 1.00f, 1.0f, 0.90f);
        stream_silence_ms(12);
        break;

    case HAPTIC_DOUBLE_CLICK:
        stream_lra_pulse(f0, 1.5f, 0.92f, 0.75f, 0.85f);
        stream_silence_ms(48);
        stream_lra_pulse(f0, 1.5f, 1.00f, 1.0f, 0.92f);
        stream_silence_ms(10);
        break;

    case HAPTIC_ALERT_BUZZ:
        for (int i = 0; i < 3; i++) {
            stream_lra_pulse(f0, 4.0f, 0.95f, 1.0f, 0.85f);
            stream_silence_ms(65);
        }
        break;

    case HAPTIC_FREQ_SWEEP: {
        const uint16_t freqs[] = {150, 160, 170, 180, 190, 200, 210, 220, 230};
        for (size_t i = 0; i < sizeof(freqs) / sizeof(freqs[0]); i++) {
            ESP_LOGI(TAG, "Resonance test: %u Hz", (unsigned)freqs[i]);
            stream_lra_pulse(freqs[i], 3.0f, 0.95f, 1.0f, 0.85f);
            stream_silence_ms(180);
        }
        break;
    }

    default:
        break;
    }
}

static void haptic_worker_task(void *arg)
{
    (void)arg;
    bool pa_awake = false;
    haptic_effect_t effect;

    while (1) {
        TickType_t wait_ticks = pa_awake ? pdMS_TO_TICKS(HAPTIC_PA_HOLD_MS) : portMAX_DELAY;
        if (xQueueReceive(s_haptic_queue, &effect, wait_ticks) == pdTRUE) {
            if (!pa_awake) {
                audio_amp_set_pa_enable(true);
                vTaskDelay(pdMS_TO_TICKS(HAPTIC_PA_WAKEUP_MS));
                pa_awake = true;
            }
            execute_effect(effect);
        } else {
            if (pa_awake) {
                stream_silence_ms(12);
                audio_amp_set_pa_enable(false);
                pa_awake = false;
            }
        }
    }
}

esp_err_t haptic_lra_init(uint16_t resonant_freq_hz)
{
    if (s_inited) {
        return ESP_OK;
    }

    if (!audio_amp_is_ready()) {
        esp_err_t err = audio_amp_init(44100);
        if (err != ESP_OK) {
            return err;
        }
    }

    if (resonant_freq_hz >= 140 && resonant_freq_hz <= 250) {
        s_f0_hz = resonant_freq_hz;
    } else {
        s_f0_hz = HAPTIC_LRA_DEFAULT_FREQ_HZ;
    }

    s_gain_pct = HAPTIC_LRA_DEFAULT_GAIN_PCT;
    audio_amp_set_volume(s_gain_pct);

    s_haptic_queue = xQueueCreate(HAPTIC_QUEUE_DEPTH, sizeof(haptic_effect_t));
    if (!s_haptic_queue) {
        return ESP_ERR_NO_MEM;
    }

    BaseType_t ok = xTaskCreatePinnedToCore(haptic_worker_task, "haptic_lra", 4096, NULL, 5, NULL, 1);
    if (ok != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    s_inited = true;
    ESP_LOGI(TAG, "Crisp Taptic LRA engine ready (f0=%u Hz, ES8311 gain=%u%%)",
             (unsigned)s_f0_hz, (unsigned)s_gain_pct);
    return ESP_OK;
}

esp_err_t haptic_lra_play(haptic_effect_t effect)
{
    if (!s_inited || !s_haptic_queue || effect >= HAPTIC_EFFECT_COUNT) {
        return ESP_ERR_INVALID_STATE;
    }

    if (uxQueueSpacesAvailable(s_haptic_queue) == 0) {
        haptic_effect_t dropped;
        xQueueReceive(s_haptic_queue, &dropped, 0);
    }
    return (xQueueSend(s_haptic_queue, &effect, 0) == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}

void haptic_lra_set_freq(uint16_t freq_hz)
{
    if (freq_hz < 140) freq_hz = 140;
    if (freq_hz > 250) freq_hz = 250;
    s_f0_hz = freq_hz;
    ESP_LOGI(TAG, "LRA f0 -> %u Hz", (unsigned)s_f0_hz);
}

uint16_t haptic_lra_get_freq(void)
{
    return s_f0_hz;
}

void haptic_lra_set_gain(uint8_t gain_pct)
{
    if (gain_pct < 60) gain_pct = 60;
    if (gain_pct > 95) gain_pct = 95;
    s_gain_pct = gain_pct;
    audio_amp_set_volume(s_gain_pct);
    ESP_LOGI(TAG, "LRA ES8311 gain -> %u%%", (unsigned)s_gain_pct);
}

uint8_t haptic_lra_get_gain(void)
{
    return s_gain_pct;
}

const char *haptic_lra_effect_name(haptic_effect_t effect)
{
    switch (effect) {
    case HAPTIC_TICK:         return "SNAP";
    case HAPTIC_CLICK:        return "CLICK";
    case HAPTIC_HEAVY_CLICK:  return "THUD";
    case HAPTIC_DOUBLE_CLICK: return "2xCLK";
    case HAPTIC_ALERT_BUZZ:   return "ALERT";
    case HAPTIC_FREQ_SWEEP:   return "SWEEP";
    default:                  return "VIB";
    }
}
