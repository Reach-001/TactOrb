#include "audio_amp.h"
#include "board_pins.h"
#include "touch_ft6336g.h"

#include <math.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_log.h"

static const char *TAG = "audio_amp";

/* ES8311 Register Addresses */
#define ES8311_REG00_RESET      0x00
#define ES8311_REG01_CLK1       0x01
#define ES8311_REG02_CLK2       0x02
#define ES8311_REG03_CLK3       0x03
#define ES8311_REG04_CLK4       0x04
#define ES8311_REG05_CLK5       0x05
#define ES8311_REG06_CLK6       0x06
#define ES8311_REG07_CLK7       0x07
#define ES8311_REG08_CLK8       0x08
#define ES8311_REG09_SDPIN      0x09
#define ES8311_REG0A_SDPOUT     0x0A
#define ES8311_REG0D_SYS0D      0x0D
#define ES8311_REG0E_SYS0E      0x0E
#define ES8311_REG12_SYS12      0x12
#define ES8311_REG13_SYS13      0x13
#define ES8311_REG14_SYS14      0x14
#define ES8311_REG17_ADC17      0x17
#define ES8311_REG1C_ADC1C      0x1C
#define ES8311_REG31_DAC31      0x31
#define ES8311_REG32_DAC32      0x32
#define ES8311_REG37_DAC37      0x37
#define ES8311_REGFD_CHIP_ID1   0xFD
#define ES8311_REGFE_CHIP_ID2   0xFE

#define AUDIO_MCLK_MULTIPLE     I2S_MCLK_MULTIPLE_256
#define AUDIO_DEFAULT_VOLUME    78

typedef struct {
    uint32_t mclk;
    uint32_t rate;
    uint8_t pre_div;
    uint8_t pre_multi;
    uint8_t adc_div;
    uint8_t dac_div;
    uint8_t fs_mode;
    uint8_t lrck_h;
    uint8_t lrck_l;
    uint8_t bclk_div;
    uint8_t adc_osr;
    uint8_t dac_osr;
} es8311_coeff_t;

/* ES8311 clock divider table for MCLK = 256 * Fs */
static const es8311_coeff_t s_coeff_table[] = {
    { 2048000,  8000, 0x01, 0x00, 0x01, 0x01, 0x00, 0x00, 0xFF, 0x04, 0x10, 0x10},
    { 2822400, 11025, 0x01, 0x00, 0x01, 0x01, 0x00, 0x00, 0xFF, 0x04, 0x10, 0x10},
    { 3072000, 12000, 0x01, 0x00, 0x01, 0x01, 0x00, 0x00, 0xFF, 0x04, 0x10, 0x10},
    { 4096000, 16000, 0x01, 0x00, 0x01, 0x01, 0x00, 0x00, 0xFF, 0x04, 0x10, 0x10},
    { 5644800, 22050, 0x01, 0x00, 0x01, 0x01, 0x00, 0x00, 0xFF, 0x04, 0x10, 0x10},
    { 6144000, 24000, 0x01, 0x00, 0x01, 0x01, 0x00, 0x00, 0xFF, 0x04, 0x10, 0x10},
    { 8192000, 32000, 0x01, 0x00, 0x01, 0x01, 0x00, 0x00, 0xFF, 0x04, 0x10, 0x10},
    {11289600, 44100, 0x01, 0x00, 0x01, 0x01, 0x00, 0x00, 0xFF, 0x04, 0x10, 0x10},
    {12288000, 48000, 0x01, 0x00, 0x01, 0x01, 0x00, 0x00, 0xFF, 0x04, 0x10, 0x10},
};

static i2c_master_dev_handle_t s_es8311_dev = NULL;
static i2s_chan_handle_t s_tx_chan = NULL;
static SemaphoreHandle_t s_audio_mutex = NULL;
static uint32_t s_sample_rate = 44100;
static uint8_t s_volume = AUDIO_DEFAULT_VOLUME;
static bool s_ready = false;
static volatile bool s_chime_busy = false;

static esp_err_t es8311_write_reg(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = {reg, val};
    return i2c_master_transmit(s_es8311_dev, buf, sizeof(buf), 100);
}

static esp_err_t es8311_read_reg(uint8_t reg, uint8_t *val)
{
    return i2c_master_transmit_receive(s_es8311_dev, &reg, 1, val, 1, 100);
}

static const es8311_coeff_t *find_coeff(uint32_t mclk_hz, uint32_t rate_hz)
{
    for (size_t i = 0; i < sizeof(s_coeff_table) / sizeof(s_coeff_table[0]); i++) {
        if (s_coeff_table[i].rate == rate_hz && s_coeff_table[i].mclk == mclk_hz) {
            return &s_coeff_table[i];
        }
    }
    return NULL;
}

static esp_err_t es8311_configure(uint32_t sample_rate_hz)
{
    uint32_t mclk_hz = sample_rate_hz * AUDIO_MCLK_MULTIPLE;
    const es8311_coeff_t *c = find_coeff(mclk_hz, sample_rate_hz);
    ESP_RETURN_ON_FALSE(c != NULL, ESP_ERR_INVALID_ARG, TAG,
                        "Unsupported sample rate %lu Hz (MCLK %lu Hz)",
                        (unsigned long)sample_rate_hz, (unsigned long)mclk_hz);

    uint8_t id1 = 0, id2 = 0;
    ESP_RETURN_ON_ERROR(es8311_read_reg(ES8311_REGFD_CHIP_ID1, &id1), TAG, "Read CHIP_ID1 failed");
    ESP_RETURN_ON_ERROR(es8311_read_reg(ES8311_REGFE_CHIP_ID2, &id2), TAG, "Read CHIP_ID2 failed");
    ESP_LOGI(TAG, "ES8311 detected at 0x%02X (Chip ID: 0x%02X%02X)",
             BOARD_ES8311_I2C_ADDR, id1, id2);

    /* 1. Reset & power on */
    ESP_RETURN_ON_ERROR(es8311_write_reg(ES8311_REG00_RESET, 0x1F), TAG, "Reset failed");
    vTaskDelay(pdMS_TO_TICKS(20));
    ESP_RETURN_ON_ERROR(es8311_write_reg(ES8311_REG00_RESET, 0x00), TAG, "Clear reset failed");
    ESP_RETURN_ON_ERROR(es8311_write_reg(ES8311_REG00_RESET, 0x80), TAG, "Power-on failed");

    /* 2. Clock manager (MCLK from MCLK pin, Slave I2S mode) */
    ESP_RETURN_ON_ERROR(es8311_write_reg(ES8311_REG01_CLK1, 0x3F), TAG, "REG01 failed");

    uint8_t regv = 0;
    ESP_RETURN_ON_ERROR(es8311_read_reg(ES8311_REG02_CLK2, &regv), TAG, "Read REG02 failed");
    regv = (uint8_t)((regv & 0x07) | ((c->pre_div - 1) << 5) | (c->pre_multi << 3));
    ESP_RETURN_ON_ERROR(es8311_write_reg(ES8311_REG02_CLK2, regv), TAG, "REG02 failed");

    ESP_RETURN_ON_ERROR(es8311_write_reg(ES8311_REG03_CLK3, (uint8_t)((c->fs_mode << 6) | c->adc_osr)), TAG, "REG03 failed");
    ESP_RETURN_ON_ERROR(es8311_write_reg(ES8311_REG04_CLK4, c->dac_osr), TAG, "REG04 failed");
    ESP_RETURN_ON_ERROR(es8311_write_reg(ES8311_REG05_CLK5, (uint8_t)(((c->adc_div - 1) << 4) | (c->dac_div - 1))), TAG, "REG05 failed");

    ESP_RETURN_ON_ERROR(es8311_read_reg(ES8311_REG06_CLK6, &regv), TAG, "Read REG06 failed");
    regv &= 0xC0; /* sclk not inverted, clear bclk_div */
    regv |= (uint8_t)((c->bclk_div < 19) ? (c->bclk_div - 1) : c->bclk_div);
    ESP_RETURN_ON_ERROR(es8311_write_reg(ES8311_REG06_CLK6, regv), TAG, "REG06 failed");

    ESP_RETURN_ON_ERROR(es8311_read_reg(ES8311_REG07_CLK7, &regv), TAG, "Read REG07 failed");
    regv = (uint8_t)((regv & 0xC0) | c->lrck_h);
    ESP_RETURN_ON_ERROR(es8311_write_reg(ES8311_REG07_CLK7, regv), TAG, "REG07 failed");
    ESP_RETURN_ON_ERROR(es8311_write_reg(ES8311_REG08_CLK8, c->lrck_l), TAG, "REG08 failed");

    /* 3. Audio serial format: I2S Philips, 16-bit (3 << 2 = 0x0C), Slave mode */
    ESP_RETURN_ON_ERROR(es8311_write_reg(ES8311_REG09_SDPIN, 0x0C), TAG, "REG09 failed");
    ESP_RETURN_ON_ERROR(es8311_write_reg(ES8311_REG0A_SDPOUT, 0x0C), TAG, "REG0A failed");

    /* 4. Power up analog, DAC, and differential output drive -> FM8002E */
    ESP_RETURN_ON_ERROR(es8311_write_reg(ES8311_REG0D_SYS0D, 0x01), TAG, "REG0D failed");
    ESP_RETURN_ON_ERROR(es8311_write_reg(ES8311_REG0E_SYS0E, 0x02), TAG, "REG0E failed");
    ESP_RETURN_ON_ERROR(es8311_write_reg(ES8311_REG12_SYS12, 0x00), TAG, "REG12 failed");
    ESP_RETURN_ON_ERROR(es8311_write_reg(ES8311_REG13_SYS13, 0x10), TAG, "REG13 failed");
    ESP_RETURN_ON_ERROR(es8311_write_reg(ES8311_REG1C_ADC1C, 0x6A), TAG, "REG1C failed");
    ESP_RETURN_ON_ERROR(es8311_write_reg(ES8311_REG37_DAC37, 0x08), TAG, "REG37 failed");
    ESP_RETURN_ON_ERROR(es8311_write_reg(ES8311_REG14_SYS14, 0x1A), TAG, "REG14 failed");
    ESP_RETURN_ON_ERROR(es8311_write_reg(ES8311_REG17_ADC17, 0xA8), TAG, "REG17 failed");

    /* Unmute DAC and set default volume */
    ESP_RETURN_ON_ERROR(audio_amp_set_mute(false), TAG, "Unmute failed");
    ESP_RETURN_ON_ERROR(audio_amp_set_volume(AUDIO_DEFAULT_VOLUME), TAG, "Set volume failed");

    return ESP_OK;
}

esp_err_t audio_amp_set_pa_enable(bool enable)
{
    /* FM8002E / SC8002B SHUTDOWN pin (GPIO1): Active LOW = Amplifier ON */
    return gpio_set_level(BOARD_PIN_AUDIO_PA_EN, enable ? 0 : 1);
}

esp_err_t audio_amp_set_volume(uint8_t percent)
{
    if (percent > 100) {
        percent = 100;
    }
    s_volume = percent;
    if (!s_es8311_dev) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t reg32 = (percent == 0) ? 0 : (uint8_t)(((int)percent * 256 / 100) - 1);
    return es8311_write_reg(ES8311_REG32_DAC32, reg32);
}

uint8_t audio_amp_get_volume(void)
{
    return s_volume;
}

esp_err_t audio_amp_set_mute(bool mute)
{
    if (!s_es8311_dev) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t reg31 = 0;
    ESP_RETURN_ON_ERROR(es8311_read_reg(ES8311_REG31_DAC31, &reg31), TAG, "Read REG31 failed");
    if (mute) {
        reg31 |= (1 << 6) | (1 << 5);
    } else {
        reg31 &= (uint8_t)~((1 << 6) | (1 << 5));
    }
    return es8311_write_reg(ES8311_REG31_DAC31, reg31);
}

esp_err_t audio_amp_init(uint32_t sample_rate_hz)
{
    if (s_ready) {
        return ESP_OK;
    }

    s_sample_rate = (sample_rate_hz == 0) ? 44100 : sample_rate_hz;
    if (!s_audio_mutex) {
        s_audio_mutex = xSemaphoreCreateMutex();
        if (!s_audio_mutex) {
            return ESP_ERR_NO_MEM;
        }
    }

    /* 1. Configure FM8002E PA enable pin (keep SHUTDOWN HIGH during init to avoid pop) */
    gpio_config_t pa_cfg = {
        .pin_bit_mask = (1ULL << BOARD_PIN_AUDIO_PA_EN),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&pa_cfg), TAG, "PA GPIO config failed");
    audio_amp_set_pa_enable(false);

    /* 2. Initialize I2S0 TX in standard Philips 16-bit stereo mode with MCLK output */
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true; /* Output zeros automatically when TX DMA underflows */
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_tx_chan, NULL), TAG, "i2s_new_channel failed");

    i2s_std_config_t std_cfg = {
        .clk_cfg = {
            .sample_rate_hz = s_sample_rate,
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .mclk_multiple = AUDIO_MCLK_MULTIPLE,
        },
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = BOARD_PIN_I2S_MCLK,
            .bclk = BOARD_PIN_I2S_BCLK,
            .ws = BOARD_PIN_I2S_WS,
            .dout = BOARD_PIN_I2S_DOUT,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx_chan, &std_cfg), TAG, "i2s_channel_init_std_mode failed");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_tx_chan), TAG, "i2s_channel_enable failed");

    /* 3. Attach ES8311 to shared I2C0 bus */
    i2c_master_bus_handle_t i2c_bus = touch_ft6336g_get_i2c_bus();
    if (!i2c_bus) {
        i2c_master_bus_config_t bus_cfg = {
            .i2c_port = BOARD_I2C_PORT,
            .sda_io_num = BOARD_PIN_I2C_SDA,
            .scl_io_num = BOARD_PIN_I2C_SCL,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .flags.enable_internal_pullup = true,
        };
        ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_cfg, &i2c_bus), TAG, "Create I2C0 bus failed");
    }

    esp_err_t probe_err = i2c_master_probe(i2c_bus, BOARD_ES8311_I2C_ADDR, 100);
    if (probe_err != ESP_OK) {
        ESP_LOGE(TAG, "ES8311 not responding at I2C 0x%02X: %s",
                 BOARD_ES8311_I2C_ADDR, esp_err_to_name(probe_err));
        return probe_err;
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = BOARD_ES8311_I2C_ADDR,
        .scl_speed_hz = BOARD_I2C_FREQ_HZ,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(i2c_bus, &dev_cfg, &s_es8311_dev),
                        TAG, "Add ES8311 I2C device failed");

    /* 4. Configure ES8311 codec registers */
    ESP_RETURN_ON_ERROR(es8311_configure(s_sample_rate), TAG, "ES8311 configure failed");

    s_ready = true;
    ESP_LOGI(TAG, "Audio amp ready (ES8311 + FM8002E on GPIO%d, %lu Hz 16-bit stereo, vol=%u%%)",
             BOARD_PIN_AUDIO_PA_EN, (unsigned long)s_sample_rate, (unsigned)s_volume);
    return ESP_OK;
}

bool audio_amp_is_ready(void)
{
    return s_ready;
}

uint32_t audio_amp_get_sample_rate(void)
{
    return s_sample_rate;
}

esp_err_t audio_amp_write_pcm(const int16_t *stereo_pcm, size_t frame_count, uint32_t timeout_ms)
{
    if (!s_ready || !s_tx_chan || !stereo_pcm || frame_count == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    size_t bytes_to_write = frame_count * 2 * sizeof(int16_t);
    size_t bytes_written = 0;
    return i2s_channel_write(s_tx_chan, stereo_pcm, bytes_to_write, &bytes_written,
                             pdMS_TO_TICKS(timeout_ms));
}

esp_err_t audio_amp_write_mono_pcm(const int16_t *mono_pcm, size_t sample_count, uint32_t timeout_ms)
{
    if (!s_ready || !s_tx_chan || !mono_pcm || sample_count == 0) {
        return ESP_ERR_INVALID_STATE;
    }

    int16_t stereo_buf[256 * 2];
    size_t offset = 0;
    while (offset < sample_count) {
        size_t n = sample_count - offset;
        if (n > 256) n = 256;
        for (size_t i = 0; i < n; i++) {
            int16_t s = mono_pcm[offset + i];
            stereo_buf[2 * i] = s;
            stereo_buf[2 * i + 1] = s;
        }
        esp_err_t err = audio_amp_write_pcm(stereo_buf, n, timeout_ms);
        if (err != ESP_OK) return err;
        offset += n;
    }
    return ESP_OK;
}

static void write_silence_ms(uint32_t ms)
{
    int16_t zeros[128 * 2] = {0};
    size_t total_frames = (size_t)(((uint64_t)s_sample_rate * ms) / 1000ULL);
    size_t sent = 0;
    while (sent < total_frames) {
        size_t n = total_frames - sent;
        if (n > 128) n = 128;
        audio_amp_write_pcm(zeros, n, 200);
        sent += n;
    }
}

static esp_err_t play_tone_unlocked(uint32_t freq_hz, uint32_t duration_ms, float amplitude)
{
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    if (amplitude < 0.0f) amplitude = 0.0f;
    if (amplitude > 0.95f) amplitude = 0.95f;

    const size_t total_frames = (size_t)(((uint64_t)s_sample_rate * duration_ms) / 1000ULL);
    if (total_frames == 0) return ESP_OK;

    /* 8ms fade-in and fade-out envelope for click-free audio */
    size_t fade_frames = (size_t)(((uint64_t)s_sample_rate * 8ULL) / 1000ULL);
    if (fade_frames * 2 > total_frames) {
        fade_frames = total_frames / 2;
    }

    const float phase_step = (2.0f * 3.14159265f * (float)freq_hz) / (float)s_sample_rate;
    const float peak = 32767.0f * amplitude;

    int16_t buf[256 * 2];
    size_t idx = 0;
    float phase = 0.0f;

    while (idx < total_frames) {
        size_t n = total_frames - idx;
        if (n > 256) n = 256;

        for (size_t i = 0; i < n; i++) {
            size_t cur = idx + i;
            float env = 1.0f;
            if (cur < fade_frames) {
                env = (float)cur / (float)fade_frames;
            } else if (cur >= total_frames - fade_frames) {
                env = (float)(total_frames - 1 - cur) / (float)fade_frames;
            }
            int16_t sample = (int16_t)(sinf(phase) * peak * env);
            buf[2 * i] = sample;
            buf[2 * i + 1] = sample;

            phase += phase_step;
            if (phase >= 6.28318530f) {
                phase -= 6.28318530f;
            }
        }

        esp_err_t err = audio_amp_write_pcm(buf, n, 500);
        if (err != ESP_OK) return err;
        idx += n;
    }

    return ESP_OK;
}

esp_err_t audio_amp_play_tone(uint32_t freq_hz, uint32_t duration_ms, float amplitude)
{
    if (!s_ready || !s_audio_mutex) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_audio_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    audio_amp_set_pa_enable(true);
    vTaskDelay(pdMS_TO_TICKS(25)); /* Allow FM8002E bypass cap to settle cleanly */
    esp_err_t err = play_tone_unlocked(freq_hz, duration_ms, amplitude);
    write_silence_ms(30);
    audio_amp_set_pa_enable(false);

    xSemaphoreGive(s_audio_mutex);
    return err;
}

static void chime_task(void *arg)
{
    (void)arg;
    if (xSemaphoreTake(s_audio_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
        audio_amp_set_pa_enable(true);
        vTaskDelay(pdMS_TO_TICKS(25));
        /* Pleasant C-major triad chime: C5 (523Hz) -> E5 (659Hz) -> G5 (784Hz) */
        play_tone_unlocked(523, 110, 0.55f);
        write_silence_ms(15);
        play_tone_unlocked(659, 110, 0.55f);
        write_silence_ms(15);
        play_tone_unlocked(784, 180, 0.60f);
        write_silence_ms(35);
        audio_amp_set_pa_enable(false);
        xSemaphoreGive(s_audio_mutex);
    }
    s_chime_busy = false;
    vTaskDelete(NULL);
}

esp_err_t audio_amp_play_chime_async(void)
{
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    if (s_chime_busy) return ESP_OK;

    s_chime_busy = true;
    BaseType_t ok = xTaskCreatePinnedToCore(chime_task, "audio_chime", 4096, NULL, 4, NULL, 1);
    if (ok != pdPASS) {
        s_chime_busy = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
