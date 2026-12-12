#include "bsp_audio.h"
#include "bsp_haptic.h"
#include "bsp_i2c.h"
#include "bsp_pins.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "bsp_audio";

#define AUDIO_SAMPLE_RATE       48000
#define AUDIO_CHANNELS          2
#define AUDIO_BITS              16
#define AUDIO_CMD_CHIME         (1 << 0)
#define AUDIO_CMD_REC_REPLAY    (1 << 1)
#define AUDIO_CMD_SET_VOL       (1 << 2)
#define AUDIO_CMD_TICK          (1 << 3)
#define AUDIO_CMD_BOUND         (1 << 4)
#define AUDIO_CMD_TIMER_DONE    (1 << 5)

#define MICRO_TICK_FRAMES       384  /* 8.0 ms @ 48 kHz (crisp 5ms impulse + 3ms silence) */
#define MICRO_TICK_VARIANTS     4    /* 4 subtle micro-pitch variants (±1.5%) */

static i2s_chan_handle_t s_tx_chan = NULL;
static i2s_chan_handle_t s_rx_chan = NULL;
static esp_codec_dev_handle_t s_spk_dev = NULL;
static esp_codec_dev_handle_t s_mic_dev = NULL;
static EventGroupHandle_t s_audio_ev = NULL;

/* Static DMA-safe buffers kept off audio_worker_task stack */
static int16_t s_mon_buf[256 * 2];
static int16_t s_chime_buf[256 * 2];
static int16_t s_tick_pcm[MICRO_TICK_VARIANTS][MICRO_TICK_FRAMES * 2];
static int16_t s_bound_pcm[MICRO_TICK_FRAMES * 2];
static uint8_t s_tick_var_idx = 0;

static volatile bool s_spk_ready = false;
static volatile bool s_mic_ready = false;
static volatile bool s_monitor_en = false;
static volatile bsp_audio_state_t s_state = BSP_AUDIO_STATE_IDLE;
static volatile uint8_t s_mic1_lvl = 0;
static volatile uint8_t s_mic2_lvl = 0;
static volatile uint8_t s_volume = 80;
static volatile uint32_t s_rec_ms = 3000;

/* Synthesize and play one sine note (fundamental + 2nd harmonic, fast
 * attack + exponential decay) through the speaker. Blocks until the note
 * has been written to the I2S DMA stream, so the caller can time a haptic
 * tap to the acoustic onset. */
static void play_note(float freq, int total_samples)
{
    const int chunk_frames = 256;
    const int atk_samples = (AUDIO_SAMPLE_RATE * 6) / 1000;
    const float inv_fs = 1.0f / (float)AUDIO_SAMPLE_RATE;

    /* Fast recursive digital oscillators (2nd-order rotation, ZERO sinf/expf per sample)
     * so I2S DMA @ 48kHz can NEVER underrun even under heavy LVGL/Wi-Fi load. */
    float w1 = 2.0f * (float)M_PI * freq * inv_fs;
    float w2 = w1 * 2.0f;
    float w3 = w1 * 3.0f;
    float c1 = cosf(w1), s1 = sinf(w1), re1 = 1.0f, im1 = 0.0f;
    float c2 = cosf(w2), s2 = sinf(w2), re2 = 1.0f, im2 = 0.0f;
    float c3 = cosf(w3), s3 = sinf(w3), re3 = 1.0f, im3 = 0.0f;

    float env_mul = expf(-4.2f / (float)(total_samples > 1 ? total_samples : 1));
    float h2_mul  = expf(-8.5f * inv_fs);
    float h3_mul  = expf(-16.0f * inv_fs);
    float env = 1.0f, h2_e = 1.0f, h3_e = 1.0f;

    int done = 0;
    while (done < total_samples) {
        int todo = total_samples - done;
        if (todo > chunk_frames) todo = chunk_frames;
        for (int i = 0; i < todo; i++) {
            int idx = done + i;
            float e = (idx < atk_samples) ? ((float)idx / (float)atk_samples) : env;
            if (idx >= atk_samples) env *= env_mul;

            float s = (0.64f * im1 + 0.24f * im2 * h2_e + 0.12f * im3 * h3_e) * e;
            int16_t pcm = (int16_t)(s * 16500.0f);
            s_chime_buf[i * 2]     = pcm;
            s_chime_buf[i * 2 + 1] = pcm;

            float nr1 = re1 * c1 - im1 * s1; im1 = re1 * s1 + im1 * c1; re1 = nr1;
            float nr2 = re2 * c2 - im2 * s2; im2 = re2 * s2 + im2 * c2; re2 = nr2;
            float nr3 = re3 * c3 - im3 * s3; im3 = re3 * s3 + im3 * c3; re3 = nr3;
            h2_e *= h2_mul;
            h3_e *= h3_mul;
        }
        esp_codec_dev_write(s_spk_dev, s_chime_buf, (int)(todo * 4));
        done += todo;
    }
}

esp_err_t bsp_audio_play_boot_chime(void)
{
    if (!s_spk_ready || !s_spk_dev) return ESP_ERR_INVALID_STATE;
    if (s_state != BSP_AUDIO_STATE_IDLE) return ESP_ERR_INVALID_STATE;

    /* Pre-render entire 680ms polyphonic warm-glass chord into PSRAM using
     * zero-trig recursive oscillators (~8ms CPU time instead of ~1.2s of sinf/expf!),
     * then stream via pure DMA with ZERO underrun and ZERO boot delay. */
    typedef struct {
        int onset_frame;
        float gain;
        bsp_haptic_effect_t hap;
        bool fired;
        /* Recursive oscillator state: f1, f1+1.4Hz chorus, f2 octave, f1*3 sparkle */
        float c1, s1, re1, im1;
        float cc, sc, rec, imc;
        float c2, s2, re2, im2;
        float c3, s3, re3, im3;
        float env_mul, h2_mul, h3_mul;
        float env, h2_e, h3_e;
    } chord_voice_t;

    const float inv_fs = 1.0f / (float)AUDIO_SAMPLE_RATE;
    static const struct {
        int onset_ms;
        float f1, f2, gain, tau;
        bsp_haptic_effect_t hap;
    } cfg[3] = {
        {   0, 523.25f, 1046.50f, 0.38f, 0.24f, HAP_TAP     },
        { 110, 659.25f, 1318.51f, 0.36f, 0.24f, HAP_TAP     },
        { 220, 783.99f, 1046.50f, 0.44f, 0.26f, HAP_CONFIRM },
    };

    chord_voice_t voices[3];
    for (int v = 0; v < 3; v++) {
        float w1 = 2.0f * (float)M_PI * cfg[v].f1 * inv_fs;
        float wc = 2.0f * (float)M_PI * (cfg[v].f1 + 1.4f) * inv_fs;
        float w2 = 2.0f * (float)M_PI * cfg[v].f2 * inv_fs;
        float w3 = 2.0f * (float)M_PI * (cfg[v].f1 * 3.0f) * inv_fs;
        voices[v].onset_frame = (AUDIO_SAMPLE_RATE * cfg[v].onset_ms) / 1000;
        voices[v].gain = cfg[v].gain;
        voices[v].hap = cfg[v].hap;
        voices[v].fired = false;
        voices[v].c1 = cosf(w1); voices[v].s1 = sinf(w1); voices[v].re1 = 1.0f; voices[v].im1 = 0.0f;
        voices[v].cc = cosf(wc); voices[v].sc = sinf(wc); voices[v].rec = 1.0f; voices[v].imc = 0.0f;
        voices[v].c2 = cosf(w2); voices[v].s2 = sinf(w2); voices[v].re2 = 1.0f; voices[v].im2 = 0.0f;
        voices[v].c3 = cosf(w3); voices[v].s3 = sinf(w3); voices[v].re3 = 1.0f; voices[v].im3 = 0.0f;
        voices[v].env_mul = expf(-inv_fs / cfg[v].tau);
        voices[v].h2_mul  = expf(-inv_fs / 0.11f);
        voices[v].h3_mul  = expf(-inv_fs / 0.045f);
        voices[v].env = 1.0f; voices[v].h2_e = 1.0f; voices[v].h3_e = 1.0f;
    }

    const int total_frames = (AUDIO_SAMPLE_RATE * 680) / 1000;
    const int atk_frames = (AUDIO_SAMPLE_RATE * 7) / 1000;
    size_t pcm_bytes = (size_t)total_frames * 2 * sizeof(int16_t);
    int16_t *pcm = heap_caps_malloc(pcm_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!pcm) return ESP_ERR_NO_MEM;

    for (int i = 0; i < total_frames; i++) {
        float mix = 0.0f;
        for (int v = 0; v < 3; v++) {
            int di = i - voices[v].onset_frame;
            if (di < 0) continue;
            chord_voice_t *vc = &voices[v];
            float atk = (di < atk_frames) ? ((float)di / (float)atk_frames) : 1.0f;
            float body = 0.52f * vc->im1
                       + 0.18f * vc->imc
                       + 0.22f * vc->im2 * vc->h2_e
                       + 0.08f * vc->im3 * vc->h3_e;
            mix += body * (atk * vc->env) * vc->gain;

            float nr1 = vc->re1 * vc->c1 - vc->im1 * vc->s1; vc->im1 = vc->re1 * vc->s1 + vc->im1 * vc->c1; vc->re1 = nr1;
            float nrc = vc->rec * vc->cc - vc->imc * vc->sc; vc->imc = vc->rec * vc->sc + vc->imc * vc->cc; vc->rec = nrc;
            float nr2 = vc->re2 * vc->c2 - vc->im2 * vc->s2; vc->im2 = vc->re2 * vc->s2 + vc->im2 * vc->c2; vc->re2 = nr2;
            float nr3 = vc->re3 * vc->c3 - vc->im3 * vc->s3; vc->im3 = vc->re3 * vc->s3 + vc->im3 * vc->c3; vc->re3 = nr3;
            vc->env  *= vc->env_mul;
            vc->h2_e *= vc->h2_mul;
            vc->h3_e *= vc->h3_mul;
        }
        if (i > total_frames - 1920) {
            mix *= (float)(total_frames - i) / 1920.0f;
        }
        if (mix > 0.95f) mix = 0.95f;
        if (mix < -0.95f) mix = -0.95f;
        int16_t sample = (int16_t)(mix * 18000.0f);
        pcm[i * 2]     = sample;
        pcm[i * 2 + 1] = sample;
    }

    s_state = BSP_AUDIO_STATE_PLAYING_CHIME;
    const int chunk_frames = 512;
    int done = 0;
    while (done < total_frames) {
        for (int v = 0; v < 3; v++) {
            if (!voices[v].fired && done >= voices[v].onset_frame) {
                voices[v].fired = true;
                bsp_haptic_play_async(voices[v].hap);
            }
        }
        int todo = total_frames - done;
        if (todo > chunk_frames) todo = chunk_frames;
        esp_codec_dev_write(s_spk_dev, &pcm[done * 2], (int)(todo * 4));
        done += todo;
    }

    memset(s_chime_buf, 0, sizeof(s_chime_buf));
    esp_codec_dev_write(s_spk_dev, s_chime_buf, sizeof(s_chime_buf));
    heap_caps_free(pcm);
    s_state = BSP_AUDIO_STATE_IDLE;
    return ESP_OK;
}

static void play_pleasant_chime(void)
{
    if (!s_spk_ready || !s_spk_dev) return;

    /* 3-note ascending C5 -> E5 -> G5 harmonic chime (total ~480ms) */
    const float notes[3] = { 523.25f, 659.25f, 783.99f };
    const int samples_per_note = (AUDIO_SAMPLE_RATE * 160) / 1000;

    for (int n = 0; n < 3; n++) {
        play_note(notes[n], samples_per_note);
    }

    /* Flush brief silence so speaker doesn't pop */
    memset(s_chime_buf, 0, sizeof(s_chime_buf));
    esp_codec_dev_write(s_spk_dev, s_chime_buf, sizeof(s_chime_buf));
}

static void synth_ceramic_tick(int16_t *dst_stereo, float pitch_mul, float peak_scale)
{
    memset(dst_stereo, 0, MICRO_TICK_FRAMES * 2 * sizeof(int16_t));

    /* Dead-damped steel-ball-on-thick-ceramic click @ 48 kHz (1.8ms total):
     * - Ultra-fast decay (tau = 0.22..0.48ms, <= 1.8 cycles) eliminates any
     *   perceptible "bottle-cap / bell" ring while preserving razor-crisp
     *   ceramic-glass impact texture up to 9.6 kHz. */
    const int active = 96; /* 2.0 ms @ 48 kHz */
    const float f1 = 2950.0f * pitch_mul;
    const float f2 = 5950.0f * pitch_mul;
    const float f3 = 9600.0f * pitch_mul;

    float raw[96];
    float max_abs = 0.0001f;
    for (int i = 0; i < active; i++) {
        float t = (float)i / (float)AUDIO_SAMPLE_RATE;
        float m1 = 0.56f * sinf(2.0f * (float)M_PI * f1 * t) * expf(-t / 0.00046f);
        float m2 = 0.34f * sinf(2.0f * (float)M_PI * f2 * t) * expf(-t / 0.00030f);
        float m3 = 0.22f * sinf(2.0f * (float)M_PI * f3 * t) * expf(-t / 0.00018f);
        float tail = (i > active - 16) ? ((float)(active - i) / 16.0f) : 1.0f;
        raw[i] = (m1 + m2 + m3) * tail;
        float ab = fabsf(raw[i]);
        if (ab > max_abs) max_abs = ab;
    }

    float norm = peak_scale / max_abs;
    for (int i = 0; i < active; i++) {
        int16_t pcm = (int16_t)(raw[i] * norm);
        dst_stereo[i * 2]     = pcm;
        dst_stereo[i * 2 + 1] = pcm;
    }
}

static void synth_micro_ticks(void)
{
    /* 1. Four subtly varied dead-damped steel-on-ceramic clicks (5200 peak) */
    static const float pmul[MICRO_TICK_VARIANTS] = { 1.000f, 1.016f, 0.988f, 1.008f };
    for (int v = 0; v < MICRO_TICK_VARIANTS; v++) {
        synth_ceramic_tick(s_tick_pcm[v], pmul[v], 5200.0f);
    }

    /* 2. Deeper damped ceramic end-stop for bounds 1 / 120 */
    synth_ceramic_tick(s_bound_pcm, 0.55f, 6800.0f);
}

static void play_timer_done_chime(void)
{
    if (!s_spk_ready || !s_spk_dev) return;
    /* Crisp Apple-style crystalline 3-pulse timer completion chime */
    const float notes[3] = { 1046.50f, 783.99f, 1046.50f };
    const int samples_per_note = (AUDIO_SAMPLE_RATE * 120) / 1000;
    for (int n = 0; n < 3; n++) {
        play_note(notes[n], samples_per_note);
    }
    memset(s_chime_buf, 0, sizeof(s_chime_buf));
    esp_codec_dev_write(s_spk_dev, s_chime_buf, sizeof(s_chime_buf));
}

esp_err_t bsp_audio_play_tone(uint16_t freq_hz, uint16_t dur_ms)
{
    if (!s_spk_ready || !s_spk_dev) return ESP_ERR_INVALID_STATE;
    if (freq_hz < 100) freq_hz = 100;
    if (freq_hz > 4000) freq_hz = 4000;
    if (dur_ms < 40) dur_ms = 40;
    if (dur_ms > 1000) dur_ms = 1000;
    if (s_state != BSP_AUDIO_STATE_IDLE) return ESP_ERR_INVALID_STATE;

    s_state = BSP_AUDIO_STATE_PLAYING_CHIME;
    int total_samples = (AUDIO_SAMPLE_RATE * (int)dur_ms) / 1000;
    play_note((float)freq_hz, total_samples);
    s_state = BSP_AUDIO_STATE_IDLE;
    return ESP_OK;
}

static uint8_t compute_level_pct(int32_t peak)
{
    if (peak <= 80) return 0;
    /* Logarithmic-ish scaling for responsive mic VU bar */
    float norm = (float)(peak - 80) / 14000.0f;
    if (norm > 1.0f) norm = 1.0f;
    float curved = sqrtf(norm) * 100.0f;
    if (curved > 100.0f) curved = 100.0f;
    return (uint8_t)curved;
}

static void record_and_replay(uint32_t duration_ms)
{
    if (!s_mic_ready || !s_spk_ready || !s_mic_dev || !s_spk_dev) return;

    if (duration_ms < 500) duration_ms = 500;
    if (duration_ms > 5000) duration_ms = 5000;

    size_t total_bytes = (size_t)AUDIO_SAMPLE_RATE * AUDIO_CHANNELS * sizeof(int16_t) * duration_ms / 1000;
    uint8_t *pcm = heap_caps_malloc(total_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!pcm) {
        ESP_LOGE(TAG, "Failed to allocate %u bytes PSRAM for recording", (unsigned)total_bytes);
        return;
    }

    /* 1. Record */
    s_state = BSP_AUDIO_STATE_RECORDING;
    const size_t chunk = 1024;
    size_t pos = 0;
    while (pos < total_bytes) {
        size_t todo = total_bytes - pos;
        if (todo > chunk) todo = chunk;
        if (esp_codec_dev_read(s_mic_dev, pcm + pos, (int)todo) != ESP_CODEC_DEV_OK) {
            break;
        }
        /* Update live VU meters while recording */
        const int16_t *samples = (const int16_t *)(pcm + pos);
        size_t frames = todo / 4;
        int32_t p1 = 0, p2 = 0;
        for (size_t i = 0; i < frames; i++) {
            int32_t a1 = abs((int)samples[i * 2]);
            int32_t a2 = abs((int)samples[i * 2 + 1]);
            if (a1 > p1) p1 = a1;
            if (a2 > p2) p2 = a2;
        }
        s_mic1_lvl = compute_level_pct(p1);
        s_mic2_lvl = compute_level_pct(p2);
        pos += todo;
    }

    /* 2. Replay through speaker */
    s_state = BSP_AUDIO_STATE_PLAYING_REC;
    s_mic1_lvl = 0;
    s_mic2_lvl = 0;
    pos = 0;
    while (pos < total_bytes) {
        size_t todo = total_bytes - pos;
        if (todo > chunk) todo = chunk;
        esp_codec_dev_write(s_spk_dev, pcm + pos, (int)todo);
        pos += todo;
    }

    /* Flush silence tail */
    uint8_t silence[512] = {0};
    esp_codec_dev_write(s_spk_dev, silence, sizeof(silence));

    heap_caps_free(pcm);
}

static void audio_worker_task(void *arg)
{
    (void)arg;
    bool err_logged = false;

    while (1) {
        TickType_t wait_ticks = (s_monitor_en && s_mic_ready) ? pdMS_TO_TICKS(10) : pdMS_TO_TICKS(50);
        EventBits_t bits = xEventGroupWaitBits(s_audio_ev,
                                               AUDIO_CMD_CHIME | AUDIO_CMD_REC_REPLAY | AUDIO_CMD_SET_VOL |
                                               AUDIO_CMD_TICK | AUDIO_CMD_BOUND | AUDIO_CMD_TIMER_DONE,
                                               pdTRUE, pdFALSE, wait_ticks);

        if (bits & AUDIO_CMD_SET_VOL) {
            if (s_spk_ready && s_spk_dev) {
                esp_codec_dev_set_out_vol(s_spk_dev, s_volume);
            }
        }

        if (bits & AUDIO_CMD_TICK) {
            if (s_spk_ready && s_spk_dev && s_volume > 0) {
                int16_t *buf = s_tick_pcm[s_tick_var_idx];
                s_tick_var_idx = (uint8_t)((s_tick_var_idx + 1) % MICRO_TICK_VARIANTS);
                esp_codec_dev_write(s_spk_dev, buf, MICRO_TICK_FRAMES * 2 * sizeof(int16_t));
            }
            continue;
        }

        if (bits & AUDIO_CMD_BOUND) {
            if (s_spk_ready && s_spk_dev && s_volume > 0) {
                esp_codec_dev_write(s_spk_dev, s_bound_pcm, sizeof(s_bound_pcm));
            }
            continue;
        }

        if (bits & AUDIO_CMD_TIMER_DONE) {
            s_state = BSP_AUDIO_STATE_PLAYING_CHIME;
            play_timer_done_chime();
            s_state = BSP_AUDIO_STATE_IDLE;
            continue;
        }

        if (bits & AUDIO_CMD_CHIME) {
            s_state = BSP_AUDIO_STATE_PLAYING_CHIME;
            play_pleasant_chime();
            s_state = BSP_AUDIO_STATE_IDLE;
            continue;
        }

        if (bits & AUDIO_CMD_REC_REPLAY) {
            record_and_replay(s_rec_ms);
            s_state = BSP_AUDIO_STATE_IDLE;
            continue;
        }

        if (s_monitor_en && s_mic_ready && s_mic_dev) {
            int ret = esp_codec_dev_read(s_mic_dev, s_mon_buf, sizeof(s_mon_buf));
            if (ret == ESP_CODEC_DEV_OK) {
                err_logged = false;
                int32_t p1 = 0, p2 = 0;
                for (int i = 0; i < 256; i++) {
                    int32_t a1 = abs((int)s_mon_buf[i * 2]);
                    int32_t a2 = abs((int)s_mon_buf[i * 2 + 1]);
                    if (a1 > p1) p1 = a1;
                    if (a2 > p2) p2 = a2;
                }
                uint8_t l1 = compute_level_pct(p1);
                uint8_t l2 = compute_level_pct(p2);
                /* Smooth decay for clean VU meter look */
                s_mic1_lvl = (l1 > s_mic1_lvl) ? l1 : (uint8_t)((s_mic1_lvl * 3 + l1) / 4);
                s_mic2_lvl = (l2 > s_mic2_lvl) ? l2 : (uint8_t)((s_mic2_lvl * 3 + l2) / 4);
            } else {
                if (!err_logged) {
                    ESP_LOGW(TAG, "Mic monitor read failed: %d", ret);
                    err_logged = true;
                }
                vTaskDelay(pdMS_TO_TICKS(50));
            }
        } else {
            s_mic1_lvl = 0;
            s_mic2_lvl = 0;
        }
    }
}

esp_err_t bsp_audio_init(void)
{
    if (s_audio_ev != NULL) return ESP_OK;

    ESP_RETURN_ON_ERROR(bsp_i2c_init(), TAG, "I2C init failed");
    i2c_master_bus_handle_t i2c_bus = bsp_i2c_get_bus();

    /* Enable shared audio LDO (GPIO18) BEFORE probing ES8311 (0x18) & ES7210 (0x40) */
    gpio_config_t ldo_cfg = {
        .pin_bit_mask = 1ULL << BSP_AUDIO_LDO_EN_PIN,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&ldo_cfg), TAG, "Audio LDO GPIO config failed");
    gpio_set_level(BSP_AUDIO_LDO_EN_PIN, 1);
    vTaskDelay(pdMS_TO_TICKS(20));

    /* Full-duplex I2S0 (16kHz, 16-bit stereo Philips) */
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(BSP_I2S_PORT, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 6;
    chan_cfg.dma_frame_num = 480; /* 10ms per DMA descriptor @ 48 kHz */
    chan_cfg.auto_clear_after_cb = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_tx_chan, &s_rx_chan), TAG, "I2S channel alloc");

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = BSP_I2S_MCLK_PIN,
            .bclk = BSP_I2S_BCLK_PIN,
            .ws = BSP_I2S_LRCLK_PIN,
            .dout = BSP_I2S_DOUT_PIN,
            .din = BSP_I2S_DIN_PIN,
            .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx_chan, &std_cfg), TAG, "I2S TX init");
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_rx_chan, &std_cfg), TAG, "I2S RX init");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_tx_chan), TAG, "I2S TX enable");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_rx_chan), TAG, "I2S RX enable");

    audio_codec_i2s_cfg_t i2s_data_cfg = {
        .port = BSP_I2S_PORT,
        .tx_handle = s_tx_chan,
        .rx_handle = s_rx_chan,
    };
    const audio_codec_data_if_t *data_if = audio_codec_new_i2s_data(&i2s_data_cfg);
    ESP_RETURN_ON_FALSE(data_if != NULL, ESP_ERR_NO_MEM, TAG, "I2S data_if failed");

    esp_codec_dev_sample_info_t fs = {
        .sample_rate = AUDIO_SAMPLE_RATE,
        .channel = AUDIO_CHANNELS,
        .bits_per_sample = AUDIO_BITS,
    };

    /* 1. ES8311 Speaker DAC (0x18) */
    if (i2c_master_probe(i2c_bus, BSP_I2C_ADDR_ES8311, 50) == ESP_OK) {
        audio_codec_i2c_cfg_t ctrl_cfg = {
            .port = BSP_I2C_PORT,
            .addr = ES8311_CODEC_DEFAULT_ADDR,
            .bus_handle = i2c_bus,
        };
        const audio_codec_ctrl_if_t *ctrl_if = audio_codec_new_i2c_ctrl(&ctrl_cfg);
        const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();
        es8311_codec_cfg_t es8311_cfg = {
            .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
            .ctrl_if = ctrl_if,
            .gpio_if = gpio_if,
            .pa_pin = BSP_AUDIO_PA_PIN,
            .use_mclk = true,
            .master_mode = false,
            .hw_gain = { .pa_voltage = 5.0f, .codec_dac_voltage = 3.3f },
        };
        const audio_codec_if_t *codec_if = es8311_codec_new(&es8311_cfg);
        esp_codec_dev_cfg_t dev_cfg = {
            .dev_type = ESP_CODEC_DEV_TYPE_OUT,
            .codec_if = codec_if,
            .data_if = data_if,
        };
        s_spk_dev = esp_codec_dev_new(&dev_cfg);
        if (s_spk_dev && esp_codec_dev_open(s_spk_dev, &fs) == ESP_CODEC_DEV_OK) {
            esp_codec_dev_set_out_vol(s_spk_dev, s_volume);
            s_spk_ready = true;
            ESP_LOGI(TAG, "ES8311 Speaker DAC ready (0x%02X, PA=GPIO%d)", BSP_I2C_ADDR_ES8311, BSP_AUDIO_PA_PIN);
        }
    } else {
        ESP_LOGW(TAG, "ES8311 not detected at 0x%02X", BSP_I2C_ADDR_ES8311);
    }

    /* 2. ES7210 Dual-Mic ADC (0x40) */
    if (i2c_master_probe(i2c_bus, BSP_I2C_ADDR_ES7210, 50) == ESP_OK) {
        audio_codec_i2c_cfg_t mic_ctrl_cfg = {
            .port = BSP_I2C_PORT,
            .addr = ES7210_CODEC_DEFAULT_ADDR,
            .bus_handle = i2c_bus,
        };
        const audio_codec_ctrl_if_t *mic_ctrl_if = audio_codec_new_i2c_ctrl(&mic_ctrl_cfg);
        es7210_codec_cfg_t es7210_cfg = {
            .ctrl_if = mic_ctrl_if,
            .mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2,
        };
        const audio_codec_if_t *mic_codec_if = es7210_codec_new(&es7210_cfg);
        esp_codec_dev_cfg_t mic_dev_cfg = {
            .dev_type = ESP_CODEC_DEV_TYPE_IN,
            .codec_if = mic_codec_if,
            .data_if = data_if,
        };
        s_mic_dev = esp_codec_dev_new(&mic_dev_cfg);
        if (s_mic_dev && esp_codec_dev_open(s_mic_dev, &fs) == ESP_CODEC_DEV_OK) {
            esp_codec_dev_set_in_gain(s_mic_dev, 30.0f);
            s_mic_ready = true;
            ESP_LOGI(TAG, "ES7210 Dual-Mic ADC ready (0x%02X, MIC1+MIC2)", BSP_I2C_ADDR_ES7210);
        }
    } else {
        ESP_LOGW(TAG, "ES7210 not detected at 0x%02X", BSP_I2C_ADDR_ES7210);
    }

    synth_micro_ticks();

    s_audio_ev = xEventGroupCreate();
    ESP_RETURN_ON_FALSE(s_audio_ev != NULL, ESP_ERR_NO_MEM, TAG, "EventGroup failed");

    BaseType_t ok = xTaskCreatePinnedToCore(audio_worker_task, "audio_task",
                                            6144, NULL, 4, NULL, 0);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "audio_task failed");

    return ESP_OK;
}

esp_err_t bsp_audio_set_volume(uint8_t percent)
{
    if (percent > 100) percent = 100;
    s_volume = percent;
    /* Defer I2C codec write to audio_worker_task so LVGL never blocks on I2C */
    if (s_audio_ev && s_spk_ready) {
        xEventGroupSetBits(s_audio_ev, AUDIO_CMD_SET_VOL);
    }
    return ESP_OK;
}

esp_err_t bsp_audio_play_chime_async(void)
{
    if (!s_audio_ev || !s_spk_ready) return ESP_ERR_INVALID_STATE;
    if (s_state != BSP_AUDIO_STATE_IDLE) return ESP_ERR_INVALID_STATE;
    xEventGroupSetBits(s_audio_ev, AUDIO_CMD_CHIME);
    return ESP_OK;
}

esp_err_t bsp_audio_play_tick_async(void)
{
    if (!s_audio_ev || !s_spk_ready || s_volume == 0) return ESP_ERR_INVALID_STATE;
    if (s_state != BSP_AUDIO_STATE_IDLE) return ESP_ERR_INVALID_STATE;
    xEventGroupSetBits(s_audio_ev, AUDIO_CMD_TICK);
    return ESP_OK;
}

esp_err_t bsp_audio_play_bound_async(void)
{
    if (!s_audio_ev || !s_spk_ready || s_volume == 0) return ESP_ERR_INVALID_STATE;
    if (s_state != BSP_AUDIO_STATE_IDLE) return ESP_ERR_INVALID_STATE;
    xEventGroupSetBits(s_audio_ev, AUDIO_CMD_BOUND);
    return ESP_OK;
}

esp_err_t bsp_audio_play_timer_done_async(void)
{
    if (!s_audio_ev || !s_spk_ready || s_volume == 0) return ESP_ERR_INVALID_STATE;
    if (s_state != BSP_AUDIO_STATE_IDLE) return ESP_ERR_INVALID_STATE;
    xEventGroupSetBits(s_audio_ev, AUDIO_CMD_TIMER_DONE);
    return ESP_OK;
}

esp_err_t bsp_audio_record_and_replay_async(uint32_t duration_ms)
{
    if (!s_audio_ev || !s_mic_ready || !s_spk_ready) return ESP_ERR_INVALID_STATE;
    if (s_state != BSP_AUDIO_STATE_IDLE) return ESP_ERR_INVALID_STATE;
    s_rec_ms = duration_ms;
    xEventGroupSetBits(s_audio_ev, AUDIO_CMD_REC_REPLAY);
    return ESP_OK;
}

void bsp_audio_set_monitor_enabled(bool enable)
{
    s_monitor_en = enable;
}

void bsp_audio_get_status(bsp_audio_status_t *out)
{
    if (!out) return;
    out->speaker_ready = s_spk_ready;
    out->mic_ready = s_mic_ready;
    out->state = s_state;
    out->mic1_level = s_mic1_lvl;
    out->mic2_level = s_mic2_lvl;
    out->volume = s_volume;
}
