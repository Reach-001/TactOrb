#include "bsp_haptic.h"
#include "bsp_i2c.h"
#include "bsp_imu.h"
#include "bsp_ioexp.h"
#include "bsp_pins.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_log.h"

static const char *TAG = "bsp_haptic";

/* AW86927 Register Map (verified against upstream Linux drivers/input/misc/aw86927.c) */
#define REG_RSTCFG          0x00
#define REG_SYSST           0x01
#define REG_SYSINT          0x02
#define REG_SYSINTM         0x03
#define REG_PLAYCFG1        0x06
#define REG_PLAYCFG2        0x07
#define REG_PLAYCFG3        0x08
#define REG_PLAYCFG4        0x09
#define REG_WAVCFG1         0x0A
#define REG_WAVCFG2         0x0B
#define REG_WAVCFG9         0x12
#define REG_CONTCFG1        0x18
#define REG_CONTCFG5        0x1C
#define REG_CONTCFG10       0x21
#define REG_CONTCFG13       0x24
#define REG_BASEADDRH       0x2D
#define REG_BASEADDRL       0x2E
#define REG_GLBRD5          0x3F
#define REG_RAMADDRH        0x40
#define REG_RAMADDRL        0x41
#define REG_RAMDATA         0x42
#define REG_SYSCTRL3        0x45
#define REG_SYSCTRL4        0x46
#define REG_PWMCFG1         0x48
#define REG_PWMCFG3         0x4A
#define REG_PWMCFG4         0x4B
#define REG_VBATCTRL        0x4C
#define REG_DETCFG1         0x4D
#define REG_DETCFG2         0x4E
#define REG_CHIPIDH         0x57
#define REG_CHIPIDL         0x58
#define REG_TMCFG           0x5B
#define REG_EFCFG1          0x5C
#define REG_EFCFG6          0x61
#define REG_EFCFG7          0x62
#define REG_EFCFG8          0x63
#define REG_EFCFG9          0x64
#define REG_ANACFG2         0x67
#define REG_ANACFG11        0x70
#define REG_ANACFG12        0x71
#define REG_ANACFG13        0x72
#define REG_ANACFG15        0x74
#define REG_ANACFG16        0x75
#define REG_ANACFG20        0x79
#define REG_DETRD1          0x4F
#define REG_DETRD2          0x50

#define AW86927_CHIPID      0x9270
#define AW86938_CHIPID      0x9380
#define AW86927_RAM_BASE    0x0800
#define AW86927_SR_HZ       24000.0f

/* PLAYCFG1 BST_VOUT = 3500mV + code * 62.5mV (capped at 6.5V for 9R iPhone 16P LRA safety) */
static const uint8_t s_rail_code[] = {
    [BSP_HAPTIC_RAIL_5V0] = 0x18, /* 5000 mV */
    [BSP_HAPTIC_RAIL_5V5] = 0x20, /* 5500 mV */
    [BSP_HAPTIC_RAIL_6V0] = 0x28, /* 6000 mV */
    [BSP_HAPTIC_RAIL_6V5] = 0x30, /* 6500 mV */
};

static i2c_master_dev_handle_t s_dev = NULL;
static QueueHandle_t s_cmd_q = NULL;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

static bsp_haptic_status_t s_st = {
    .ready = false,
    .i2c_addr = BSP_I2C_ADDR_AW86927,
    .chip_id = 0,
    .freq_hz = 150, /* iPhone 16 Pro 9R wideband X-axis LRA sweet-spot start */
    .gain_pct = 65,
    .rail = BSP_HAPTIC_RAIL_6V0,
    .last_sysint = 0,
    .play_count = 0,
    .status_msg = "Not initialized",
};

/* Static PCM synthesis buffer (max ~1000 samples = ~41ms @ 24kHz) */
static uint8_t s_wave_buf[1024];

static esp_err_t aw_write(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(s_dev, buf, sizeof(buf), 50);
}

static esp_err_t aw_read(uint8_t reg, uint8_t *val)
{
    return i2c_master_transmit_receive(s_dev, &reg, 1, val, 1, 50);
}

static esp_err_t aw_update_bits(uint8_t reg, uint8_t mask, uint8_t val)
{
    uint8_t cur = 0;
    esp_err_t err = aw_read(reg, &cur);
    if (err != ESP_OK) return err;
    uint8_t next = (uint8_t)((cur & ~mask) | (val & mask));
    return aw_write(reg, next);
}

static esp_err_t aw_write_ram_chunk(const uint8_t *data, size_t len)
{
    /* Burst write to REG_RAMDATA (no-increment FIFO register 0x42) in 64-byte chunks */
    uint8_t tx[65];
    tx[0] = REG_RAMDATA;
    size_t off = 0;
    while (off < len) {
        size_t chunk = len - off;
        if (chunk > 64) chunk = 64;
        memcpy(&tx[1], data + off, chunk);
        esp_err_t err = i2c_master_transmit(s_dev, tx, chunk + 1, 80);
        if (err != ESP_OK) return err;
        off += chunk;
    }
    return ESP_OK;
}

static esp_err_t aw_wait_standby(uint32_t timeout_ms)
{
    for (uint32_t t = 0; t < timeout_ms; t += 2) {
        uint8_t st = 0;
        if (aw_read(REG_GLBRD5, &st) == ESP_OK && (st & 0x0F) == 0) {
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    return ESP_ERR_TIMEOUT;
}

static esp_err_t aw_force_standby(void)
{
    /* Official Awinic aw8692x_stop(): RAMINIT=1 -> PLAY_MODE=STOP(3) -> GO=1 -> RAMINIT=0 */
    aw_update_bits(REG_SYSCTRL3, 0x04, 0x04);
    vTaskDelay(pdMS_TO_TICKS(1));
    aw_update_bits(REG_PLAYCFG3, 0x03, 0x03);
    aw_write(REG_PLAYCFG4, 0x01);
    aw_update_bits(REG_SYSCTRL3, 0x04, 0x00);

    if (aw_wait_standby(60) == ESP_OK) return ESP_OK;

    /* Fallback force standby toggle */
    aw_update_bits(REG_SYSCTRL3, 0x20, 0x20);
    vTaskDelay(pdMS_TO_TICKS(2));
    aw_update_bits(REG_SYSCTRL3, 0x20, 0x00);
    return aw_wait_standby(40);
}

static esp_err_t aw_hw_configure(void)
{
    uint8_t ef[4] = {0}, ana20 = 0;
    aw_read(REG_EFCFG6, &ef[0]);
    aw_read(REG_EFCFG7, &ef[1]);
    aw_read(REG_EFCFG8, &ef[2]);
    aw_read(REG_EFCFG9, &ef[3]);
    aw_read(REG_ANACFG20, &ana20);
    ESP_LOGI(TAG, "AW EF6..9=%02X %02X %02X %02X | ANACFG20=%02X",
             ef[0], ef[1], ef[2], ef[3], ana20);

    /* Official Awinic aw8692x_check_qualify() analog/efuse unlock & ANACFG2 init! */
    ESP_RETURN_ON_ERROR(aw_write(REG_TMCFG, 0x7D), TAG, "TMCFG unlock");
    if ((ef[1] & 0x80) || (ef[2] & 0xF0)) {
        aw_update_bits(REG_SYSCTRL3, 0x04, 0x04);
        vTaskDelay(pdMS_TO_TICKS(1));
        aw_write(REG_EFCFG1, 0x09);
        vTaskDelay(pdMS_TO_TICKS(3));
        aw_update_bits(REG_SYSCTRL3, 0x04, 0x00);
    }
    ESP_RETURN_ON_ERROR(aw_write(REG_ANACFG2, 0x80), TAG, "ANACFG2");
    ESP_RETURN_ON_ERROR(aw_write(REG_ANACFG11, 0x0F), TAG, "ANACFG11");
    ESP_RETURN_ON_ERROR(aw_update_bits(REG_ANACFG12, 0x80, 0x80), TAG, "ANACFG12");
    ESP_RETURN_ON_ERROR(aw_update_bits(REG_ANACFG13, 0xF0, 0x60), TAG, "ANACFG13");
    ESP_RETURN_ON_ERROR(aw_update_bits(REG_ANACFG15, 0x80, 0x80), TAG, "ANACFG15");
    ESP_RETURN_ON_ERROR(aw_update_bits(REG_ANACFG16, 0x10, 0x00), TAG, "ANACFG16");
    ESP_RETURN_ON_ERROR(aw_write(REG_ANACFG20, 0x00), TAG, "ANACFG20 trim");
    ESP_RETURN_ON_ERROR(aw_write(REG_TMCFG, 0x00), TAG, "TMCFG lock");

    /* Standby toggle */
    aw_update_bits(REG_SYSCTRL3, 0x20, 0x20);
    vTaskDelay(pdMS_TO_TICKS(2));
    aw_update_bits(REG_SYSCTRL3, 0x20, 0x00);
    vTaskDelay(pdMS_TO_TICKS(2));

    /* 24 kHz SRAM waveform rate + gain bypass=1 (gain controlled by PLAYCFG2) */
    ESP_RETURN_ON_ERROR(aw_update_bits(REG_SYSCTRL4, 0x61, 0x01), TAG, "SYSCTRL4");

    /* Brake & BEMF config */
    ESP_RETURN_ON_ERROR(aw_update_bits(REG_CONTCFG1, 0x40, 0x00), TAG, "CONTCFG1");
    ESP_RETURN_ON_ERROR(aw_write(REG_CONTCFG5, 0x58), TAG, "CONTCFG5");
    ESP_RETURN_ON_ERROR(aw_write(REG_CONTCFG10, 0x08), TAG, "CONTCFG10");
    ESP_RETURN_ON_ERROR(aw_write(REG_CONTCFG13, 0x62), TAG, "CONTCFG13");

    /* Detection & PWM config */
    ESP_RETURN_ON_ERROR(aw_update_bits(REG_DETCFG2, 0x07, 0x04), TAG, "DETCFG2");
    ESP_RETURN_ON_ERROR(aw_update_bits(REG_PWMCFG1, 0x80, 0x00), TAG, "PWMCFG1");
    ESP_RETURN_ON_ERROR(aw_write(REG_PWMCFG3, 0xBF), TAG, "PWMCFG3");
    ESP_RETURN_ON_ERROR(aw_write(REG_PWMCFG4, 0x32), TAG, "PWMCFG4");

    /* Measure LRA resistance via internal ADC (DET_SEQ0 = RL = 3<<3 = 0x18) */
    aw_update_bits(REG_SYSCTRL3, 0x04, 0x04);
    vTaskDelay(pdMS_TO_TICKS(1));
    aw_update_bits(REG_DETCFG2, 0x78, 0x18);
    aw_update_bits(REG_DETCFG1, 0x03, 0x01);
    vTaskDelay(pdMS_TO_TICKS(4));
    aw_update_bits(REG_DETCFG1, 0x03, 0x00);
    uint8_t r1 = 0, r2 = 0;
    aw_read(REG_DETRD1, &r1);
    aw_read(REG_DETRD2, &r2);
    aw_update_bits(REG_SYSCTRL3, 0x04, 0x00);
    uint16_t rl_code = (uint16_t)(((uint16_t)(r1 & 0x03) << 8) | r2);
    ESP_LOGI(TAG, "AW LRA RL raw=%u (0x%02X %02X)", (unsigned)rl_code, r1, r2);

    /* Safe default boost voltage (6.0V), RAM mode, VBAT SW mode */
    ESP_RETURN_ON_ERROR(aw_write(REG_PLAYCFG1, (uint8_t)(0x80 | s_rail_code[BSP_HAPTIC_RAIL_6V0])), TAG, "PLAYCFG1");
    ESP_RETURN_ON_ERROR(aw_update_bits(REG_PLAYCFG3, 0x13, 0x00), TAG, "PLAYCFG3");
    ESP_RETURN_ON_ERROR(aw_update_bits(REG_VBATCTRL, 0x40, 0x00), TAG, "VBATCTRL");

    /* Clear any boot SYSINT flags */
    uint8_t dummy = 0;
    aw_read(REG_SYSINT, &dummy);
    return ESP_OK;
}

/* Upload single waveform #1 to AW86927 SRAM (0x0800) */
static esp_err_t aw_upload_sram_wave(const uint8_t *samples, size_t n_samples)
{
    if (n_samples == 0 || n_samples > sizeof(s_wave_buf)) return ESP_ERR_INVALID_ARG;

    aw_force_standby();

    /* Enable SRAM init */
    ESP_RETURN_ON_ERROR(aw_update_bits(REG_SYSCTRL3, 0x04, 0x04), TAG, "RAMINIT ON");
    vTaskDelay(pdMS_TO_TICKS(2));

    uint16_t start_addr = AW86927_RAM_BASE + 5;
    uint16_t end_addr = (uint16_t)(start_addr + n_samples - 1);
    uint8_t hdr[5] = {
        0x01,
        (uint8_t)(start_addr >> 8),
        (uint8_t)(start_addr & 0xFF),
        (uint8_t)(end_addr >> 8),
        (uint8_t)(end_addr & 0xFF),
    };

    ESP_RETURN_ON_ERROR(aw_write(REG_BASEADDRH, (uint8_t)(AW86927_RAM_BASE >> 8)), TAG, "BASEH");
    ESP_RETURN_ON_ERROR(aw_write(REG_BASEADDRL, (uint8_t)(AW86927_RAM_BASE & 0xFF)), TAG, "BASEL");
    ESP_RETURN_ON_ERROR(aw_write(REG_RAMADDRH, (uint8_t)(AW86927_RAM_BASE >> 8)), TAG, "RAMH");
    ESP_RETURN_ON_ERROR(aw_write(REG_RAMADDRL, (uint8_t)(AW86927_RAM_BASE & 0xFF)), TAG, "RAML");

    ESP_RETURN_ON_ERROR(aw_write_ram_chunk(hdr, sizeof(hdr)), TAG, "RAM hdr");
    ESP_RETURN_ON_ERROR(aw_write_ram_chunk(samples, n_samples), TAG, "RAM data");

    /* Trigger VBAT detect while RAMINIT=1 (matches official driver) */
    aw_update_bits(REG_DETCFG2, 0x78, 0x00); /* DET_SEQ0 = VBAT (0) */
    aw_update_bits(REG_DETCFG1, 0x03, 0x01); /* DET_GO = DET_SEQ0 */
    vTaskDelay(pdMS_TO_TICKS(3));
    aw_update_bits(REG_DETCFG1, 0x03, 0x00); /* DET_GO = NA */

    /* Disable SRAM init */
    ESP_RETURN_ON_ERROR(aw_update_bits(REG_SYSCTRL3, 0x04, 0x00), TAG, "RAMINIT OFF");
    return ESP_OK;
}

static size_t synth_waveform(bsp_haptic_effect_t eff, uint16_t freq_hz, bool *out_loop_inf, uint32_t *out_dur_ms)
{
    if (freq_hz < 80) freq_hz = 80;
    if (freq_hz > 240) freq_hz = 240;

    float spc = AW86927_SR_HZ / (float)freq_hz; /* Samples per cycle (~160 @ 150Hz) */
    size_t n = 0;
    *out_loop_inf = false;

    if (eff == BSP_HAPTIC_CLICK || eff == BSP_HAPTIC_DOUBLE) {
        /* 1.0 cycle punchy sine + 0.5 cycle reverse-phase active brake -> crisp Apple Taptic click */
        size_t n_drive = (size_t)(spc * 1.0f);
        size_t n_brake = (size_t)(spc * 0.5f);
        n = n_drive + n_brake;
        if (n > sizeof(s_wave_buf)) n = sizeof(s_wave_buf);
        for (size_t i = 0; i < n; i++) {
            float v = 0.0f;
            if (i < n_drive) {
                float ph = 2.0f * (float)M_PI * (float)i / spc;
                v = 115.0f * sinf(ph);
            } else {
                float ph = (float)M_PI * (float)(i - n_drive) / (float)n_brake;
                v = -68.0f * sinf(ph); /* Active brake kills residual oscillation */
            }
            int iv = (int)lroundf(v);
            if (iv > 125) iv = 125;
            if (iv < -125) iv = -125;
            s_wave_buf[i] = (uint8_t)(int8_t)iv;
        }
        *out_dur_ms = (uint32_t)((n * 1000) / 24000) + 12;
    } else if (eff == BSP_HAPTIC_TICK) {
        /* Ultra-short mechanical rotary crown detent: 1.0 cycle shaped sine */
        n = (size_t)(spc * 1.0f);
        if (n > sizeof(s_wave_buf)) n = sizeof(s_wave_buf);
        for (size_t i = 0; i < n; i++) {
            float t = (float)i / (float)n;
            float env = sinf((float)M_PI * t);
            float ph = 2.0f * (float)M_PI * t;
            int iv = (int)lroundf(88.0f * env * sinf(ph));
            s_wave_buf[i] = (uint8_t)(int8_t)iv;
        }
        *out_dur_ms = (uint32_t)((n * 1000) / 24000) + 10;
    } else if (eff == BSP_HAPTIC_THUMP) {
        /* 2.5 cycles damped impact */
        n = (size_t)(spc * 2.5f);
        if (n > sizeof(s_wave_buf)) n = sizeof(s_wave_buf);
        for (size_t i = 0; i < n; i++) {
            float t = (float)i / (float)n;
            float env = expf(-1.6f * t);
            float ph = 2.0f * (float)M_PI * (float)i / spc;
            int iv = (int)lroundf(120.0f * env * sinf(ph));
            s_wave_buf[i] = (uint8_t)(int8_t)iv;
        }
        *out_dur_ms = (uint32_t)((n * 1000) / 24000) + 15;
    } else {
        /* BSP_HAPTIC_BUZZ: 1 seamless pure sine cycle played in infinite loop for 250ms */
        n = (size_t)lroundf(spc);
        if (n < 60) n = 60;
        if (n > sizeof(s_wave_buf)) n = sizeof(s_wave_buf);
        for (size_t i = 0; i < n; i++) {
            float ph = 2.0f * (float)M_PI * (float)i / (float)n;
            /* Conservative 82% peak amplitude for continuous 250ms resonance sweep on 9R LRA */
            int iv = (int)lroundf(95.0f * sinf(ph));
            s_wave_buf[i] = (uint8_t)(int8_t)iv;
        }
        *out_loop_inf = true;
        *out_dur_ms = 250;
    }
    return n;
}

static esp_err_t aw_clear_fault_and_recover(void)
{
    uint8_t sysint = 0, sysst = 0;
    aw_read(REG_SYSINT, &sysint);
    aw_read(REG_SYSST, &sysst);
    ESP_LOGW(TAG, "Clearing AW86927 fault (SYSINT=0x%02X SYSST=0x%02X) via reset+reinit",
             sysint, sysst);

    /* Hard shutdown via AW_RSTN (25ms allows VREG/PVDD discharge to clear analog OCD latch),
     * followed by software reset + full re-configure */
    if (bsp_ioexp_is_ready()) {
        bsp_ioexp_set_pin(IOEXP_PIN_AW_RSTN, false);
        vTaskDelay(pdMS_TO_TICKS(25));
        bsp_ioexp_set_pin(IOEXP_PIN_AW_RSTN, true);
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    aw_write(REG_RSTCFG, 0xAA);
    vTaskDelay(pdMS_TO_TICKS(5));
    return aw_hw_configure();
}

static void trigger_sram_play(bsp_haptic_rail_t rail, uint8_t gain_pct, bool loop_inf, uint32_t dur_ms)
{
    uint8_t vout = (uint8_t)(0x80 | s_rail_code[rail]); /* BST_MODE=1 + VREFSET */

    aw_write(REG_PLAYCFG1, vout);
    aw_update_bits(REG_PLAYCFG3, 0x17, 0x10); /* RAM mode (0x00) + BRK=0 + AUTO_BST=1 */
    aw_update_bits(REG_WAVCFG1, 0x7F, 0x01);    /* WAVSEQ1 = wave #1 */
    aw_update_bits(REG_WAVCFG2, 0x7F, 0x00);    /* WAVSEQ2 = end */
    aw_update_bits(REG_WAVCFG9, 0xF0, loop_inf ? 0xF0 : 0x00); /* 0xF0=infinite, 0x00=1x */

    uint8_t gain_reg = (uint8_t)(((uint32_t)gain_pct * 0x80) / 100);
    if (gain_reg < 0x18) gain_reg = 0x18;
    if (gain_reg > 0x80) gain_reg = 0x80;
    aw_write(REG_PLAYCFG2, gain_reg);

    /* Clear SYSINT before firing */
    uint8_t sysint = 0;
    aw_read(REG_SYSINT, &sysint);

    /* Fire! */
    aw_write(REG_PLAYCFG4, 0x01); /* GO */

    if (loop_inf) {
        vTaskDelay(pdMS_TO_TICKS(dur_ms));
        aw_force_standby();
    } else {
        vTaskDelay(pdMS_TO_TICKS(dur_ms));
        aw_wait_standby(40);
    }

    uint8_t sysst = 0, glb = 0;
    aw_read(REG_SYSINT, &sysint);
    aw_read(REG_SYSST, &sysst);
    aw_read(REG_GLBRD5, &glb);
    portENTER_CRITICAL(&s_lock);
    s_st.last_sysint = sysint;
    portEXIT_CRITICAL(&s_lock);

    if (sysint & 0xE6) {
        ESP_LOGW(TAG, "AW86927 FAULT INT=0x%02X ST=0x%02X GLB=0x%02X (SCP=%d OVP=%d UVL=%d OCD=%d OT=%d)",
                 sysint, sysst, glb, (sysint >> 7) & 1, (sysint >> 6) & 1,
                 (sysint >> 5) & 1, (sysint >> 2) & 1, (sysint >> 1) & 1);
        /* Immediately clear & reset chip so protection does not stay latched */
        aw_clear_fault_and_recover();
    }
}

static void haptic_worker_task(void *arg)
{
    (void)arg;
    bsp_haptic_effect_t eff;

    while (1) {
        if (xQueueReceive(s_cmd_q, &eff, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (!s_dev || !s_st.ready) continue;

        uint16_t freq;
        uint8_t gain;
        bsp_haptic_rail_t rail;
        portENTER_CRITICAL(&s_lock);
        freq = s_st.freq_hz;
        gain = s_st.gain_pct;
        rail = s_st.rail;
        portEXIT_CRITICAL(&s_lock);

        bool loop_inf = false;
        uint32_t dur_ms = 20;
        size_t n = synth_waveform(eff, freq, &loop_inf, &dur_ms);

        /* Blank IMU ZUPT calibration during motor vibration */
        bsp_imu_set_vibration_blanking(true);

        /* Clear any residual latched fault before uploading SRAM waveform */
        uint8_t pre_int = 0;
        if (aw_read(REG_SYSINT, &pre_int) == ESP_OK && (pre_int & 0xE6)) {
            aw_clear_fault_and_recover();
        }

        if (aw_upload_sram_wave(s_wave_buf, n) == ESP_OK) {
            trigger_sram_play(rail, gain, loop_inf, dur_ms);
            if (eff == BSP_HAPTIC_DOUBLE) {
                vTaskDelay(pdMS_TO_TICKS(55));
                trigger_sram_play(rail, gain, false, dur_ms);
            }

            portENTER_CRITICAL(&s_lock);
            s_st.play_count++;
            snprintf(s_st.status_msg, sizeof(s_st.status_msg),
                     "Played #%lu (%uHz, INT:%02X)",
                     (unsigned long)s_st.play_count, (unsigned)freq, s_st.last_sysint);
            portEXIT_CRITICAL(&s_lock);
            ESP_LOGI(TAG, "LRA play eff=%d freq=%uHz gain=%u%% rail=%d INT=0x%02X",
                     (int)eff, (unsigned)freq, (unsigned)gain, (int)rail, s_st.last_sysint);
        }

        /* Allow mechanical ringing to settle before re-enabling IMU ZUPT */
        vTaskDelay(pdMS_TO_TICKS(60));
        bsp_imu_set_vibration_blanking(false);
    }
}

esp_err_t bsp_haptic_init(void)
{
    if (s_st.ready) return ESP_OK;

    i2c_master_bus_handle_t bus = bsp_i2c_get_bus();
    ESP_RETURN_ON_FALSE(bus != NULL, ESP_ERR_INVALID_STATE, TAG, "I2C bus not ready");

    /* Wake AW86927 via PI4IOE5V6408 P4 (AW_RSTN = 1).
     * Hardware note: R1 (0R to P4) and R2 (0R to 3.3V) must NOT both be populated. */
    if (bsp_ioexp_is_ready()) {
        bsp_ioexp_set_pin(IOEXP_PIN_AW_RSTN, false);
        vTaskDelay(pdMS_TO_TICKS(2));
        bsp_ioexp_set_pin(IOEXP_PIN_AW_RSTN, true);
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    if (i2c_master_probe(bus, BSP_I2C_ADDR_AW86927, 50) != ESP_OK) {
        ESP_LOGW(TAG, "AW86927 not responding at 0x%02X (check R1/R2/VBAT)", BSP_I2C_ADDR_AW86927);
        portENTER_CRITICAL(&s_lock);
        snprintf(s_st.status_msg, sizeof(s_st.status_msg), "AW86927 0x5A NACK");
        portEXIT_CRITICAL(&s_lock);
        return ESP_ERR_NOT_FOUND;
    }

    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = BSP_I2C_ADDR_AW86927,
        .scl_speed_hz = BSP_I2C_FREQ_HZ,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bus, &cfg, &s_dev), TAG, "add dev");

    /* Software reset (0x00 = 0xAA) and wait 4ms */
    aw_write(REG_RSTCFG, 0xAA);
    vTaskDelay(pdMS_TO_TICKS(5));

    uint8_t id_h = 0, id_l = 0;
    ESP_RETURN_ON_ERROR(aw_read(REG_CHIPIDH, &id_h), TAG, "read CHIPIDH");
    ESP_RETURN_ON_ERROR(aw_read(REG_CHIPIDL, &id_l), TAG, "read CHIPIDL");
    uint16_t chip_id = (uint16_t)(((uint16_t)id_h << 8) | id_l);
    ESP_LOGI(TAG, "AW86927 detected @ 0x%02X (CHIPID=0x%04X)", BSP_I2C_ADDR_AW86927, chip_id);

    esp_err_t err = aw_hw_configure();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "AW86927 init failed: %s", esp_err_to_name(err));
        return err;
    }

    s_cmd_q = xQueueCreate(1, sizeof(bsp_haptic_effect_t));
    ESP_RETURN_ON_FALSE(s_cmd_q != NULL, ESP_ERR_NO_MEM, TAG, "haptic queue");

    BaseType_t ok = xTaskCreatePinnedToCore(haptic_worker_task, "haptic_task",
                                            3072, NULL, 4, NULL, 0);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "haptic task");

    portENTER_CRITICAL(&s_lock);
    s_st.ready = true;
    s_st.chip_id = chip_id;
    snprintf(s_st.status_msg, sizeof(s_st.status_msg),
             "AW86927 OK (ID:%04X) 9R LRA Ready", chip_id);
    portEXIT_CRITICAL(&s_lock);

    /* Play one crisp startup click on boot to confirm LRA is alive */
    bsp_haptic_play_async(BSP_HAPTIC_CLICK);
    return ESP_OK;
}

bool bsp_haptic_is_ready(void)
{
    return s_st.ready;
}

esp_err_t bsp_haptic_play_async(bsp_haptic_effect_t effect)
{
    if (!s_st.ready || !s_cmd_q) return ESP_ERR_INVALID_STATE;
    xQueueOverwrite(s_cmd_q, &effect); /* Always play latest user tap without backlog */
    return ESP_OK;
}

void bsp_haptic_set_freq(uint16_t freq_hz)
{
    if (freq_hz < 80) freq_hz = 80;
    if (freq_hz > 240) freq_hz = 240;
    portENTER_CRITICAL(&s_lock);
    s_st.freq_hz = freq_hz;
    portEXIT_CRITICAL(&s_lock);
}

void bsp_haptic_set_gain(uint8_t gain_pct)
{
    if (gain_pct < 20) gain_pct = 20;
    if (gain_pct > 100) gain_pct = 100;
    portENTER_CRITICAL(&s_lock);
    s_st.gain_pct = gain_pct;
    portEXIT_CRITICAL(&s_lock);
}

void bsp_haptic_set_rail(bsp_haptic_rail_t rail)
{
    if (rail > BSP_HAPTIC_RAIL_6V5) rail = BSP_HAPTIC_RAIL_6V5;
    portENTER_CRITICAL(&s_lock);
    s_st.rail = rail;
    portEXIT_CRITICAL(&s_lock);
}

void bsp_haptic_get_status(bsp_haptic_status_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_lock);
    *out = s_st;
    portEXIT_CRITICAL(&s_lock);
}
