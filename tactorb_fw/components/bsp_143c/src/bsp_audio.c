#include "bsp_audio.h"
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

#define AUDIO_SAMPLE_RATE       16000
#define AUDIO_CHANNELS          2
#define AUDIO_BITS              16
#define AUDIO_CMD_CHIME         (1 << 0)
#define AUDIO_CMD_REC_REPLAY    (1 << 1)
#define AUDIO_CMD_SET_VOL       (1 << 2)

static i2s_chan_handle_t s_tx_chan = NULL;
static i2s_chan_handle_t s_rx_chan = NULL;
static esp_codec_dev_handle_t s_spk_dev = NULL;
static esp_codec_dev_handle_t s_mic_dev = NULL;
static EventGroupHandle_t s_audio_ev = NULL;

/* Static DMA-safe buffers kept off audio_worker_task stack */
static int16_t s_mon_buf[256 * 2];
static int16_t s_chime_buf[256 * 2];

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
    int done = 0;
    while (done < total_samples) {
        int todo = total_samples - done;
        if (todo > chunk_frames) todo = chunk_frames;
        for (int i = 0; i < todo; i++) {
            int idx = done + i;
            float t = (float)idx / (float)AUDIO_SAMPLE_RATE;
            float env = 1.0f;
            if (idx < 120) {
                env = (float)idx / 120.0f;
            } else {
                env = expf(-4.5f * (float)(idx - 120) / (float)total_samples);
            }
            float s = (0.75f * sinf(2.0f * (float)M_PI * freq * t) +
                       0.25f * sinf(2.0f * (float)M_PI * (freq * 2.0f) * t)) * env;
            int16_t pcm = (int16_t)(s * 18000.0f);
            s_chime_buf[i * 2]     = pcm;
            s_chime_buf[i * 2 + 1] = pcm;
        }
        esp_codec_dev_write(s_spk_dev, s_chime_buf, (int)(todo * 4));
        done += todo;
    }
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
                                               AUDIO_CMD_CHIME | AUDIO_CMD_REC_REPLAY | AUDIO_CMD_SET_VOL,
                                               pdTRUE, pdFALSE, wait_ticks);

        if (bits & AUDIO_CMD_SET_VOL) {
            if (s_spk_ready && s_spk_dev) {
                esp_codec_dev_set_out_vol(s_spk_dev, s_volume);
            }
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
    chan_cfg.dma_frame_num = 240;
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
