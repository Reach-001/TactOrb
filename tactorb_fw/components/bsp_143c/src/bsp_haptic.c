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
#include "nvs.h"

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
#define REG_CONTCFG2        0x19 /* F_PRE: F0 = 24000 / code (preset for CONT drive) */
#define REG_CONTCFG3        0x1A /* DRV_WIDTH: half-cycle brake width, code/48000 s */
#define REG_CONTCFG5        0x1C
#define REG_CONTCFG6        0x1D /* bit7 TRACK_EN, bits6:0 DRV1_LVL */
#define REG_CONTCFG7        0x1E /* DRV2_LVL */
#define REG_CONTCFG8        0x1F /* DRV1_TIME: half-cycles, first CONT drive */
#define REG_CONTCFG9        0x20 /* DRV2_TIME: half-cycles, second CONT drive */
#define REG_CONTCFG10       0x21
#define REG_CONTCFG11       0x22 /* TRACK_MARGIN */
#define REG_CONTCFG13       0x24
#define REG_CONTRD14        0x25 /* F_LRA_F0_H: F0 = 384000 / code (detection mode) */
#define REG_CONTRD15        0x26 /* F_LRA_F0_L */
#define REG_CONTRD16        0x27 /* CONT_F0_H (continuous tracking mode) */
#define REG_CONTRD17        0x28 /* CONT_F0_L */
#define REG_CONTRD18        0x29 /* Acceleration readback in CONT mode */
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
/* Fault policy: a persistent short must not spin reset+reinit forever.
 * Lock out after 3 consecutive failed recoveries, or 10 faults total. */
#define HAP_FAULT_MAX_CONSEC 3
#define HAP_FAULT_MAX_TOTAL  10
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
    .f0_hz = 0,
    .f0_valid = false,
    .f0_calibrating = false,
    .f0_code = 0,
    .fault_count = 0,
    .fault_locked = false,
    .status_msg = "Not initialized",
};

/* Consecutive failed fault recoveries (reset on a successful one) */
static uint32_t s_consec_fault_fails = 0;

/* F0 calibration state. s_f0_busy is checked by the playback worker so a
 * CLICK cannot start mid-detection and corrupt the BEMF readback. */
static volatile bool s_f0_busy = false;

#define HAP_NVS_NS  "hap_cal"
#define HAP_NVS_KEY_F0 "f0_hz"

static void hap_f0_load_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open(HAP_NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    uint16_t saved = 0;
    if (nvs_get_u16(h, HAP_NVS_KEY_F0, &saved) == ESP_OK &&
        saved >= 100 && saved <= 240) {
        s_st.f0_hz = saved;
        s_st.f0_valid = true;
        s_st.freq_hz = saved;
        ESP_LOGI(TAG, "Loaded saved F0=%uHz from NVS", (unsigned)saved);
    }
    nvs_close(h);
}

static void hap_f0_save_nvs(uint16_t f0_hz)
{
    nvs_handle_t h;
    if (nvs_open(HAP_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "NVS open failed, F0=%uHz not saved", (unsigned)f0_hz);
        return;
    }
    if (nvs_set_u16(h, HAP_NVS_KEY_F0, f0_hz) == ESP_OK) {
        nvs_commit(h);
    }
    nvs_close(h);
}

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

/* Forward: defined below; the library uploader synthesizes each wave. */
static size_t synth_waveform(bsp_haptic_effect_t eff, uint16_t freq_hz,
                             bool *out_loop_inf, uint32_t *out_dur_ms);

/* Preloaded waveform library (AW86927 datasheet V0.9 §Waveform SRAM, Fig.11):
 *   [version 0x01][wave#1 hdr 4B][wave#2 hdr 4B][wave#3 hdr 4B][wave#4 hdr 4B][data...]
 * Each 4-byte header is [start_h, start_l, end_h, end_l]; wave IDs are
 * 1=CLICK/DOUBLE, 2=TICK, 3=THUMP, 4=BUZZ. Uploading once at boot (and on
 * freq change / fault recovery) means a tap is just WAVSEQ + GO, with no
 * per-tap SRAM upload latency. */
#define HAP_LIB_WAVES 4
static const bsp_haptic_effect_t s_lib_effects[HAP_LIB_WAVES] = {
    BSP_HAPTIC_CLICK, BSP_HAPTIC_TICK, BSP_HAPTIC_THUMP, BSP_HAPTIC_BUZZ,
};
static volatile bool s_lib_dirty = true; /* rebuild library before next play */

static uint8_t hap_wave_id(bsp_haptic_effect_t eff)
{
    switch (eff) {
        case BSP_HAPTIC_TICK:  return 2;
        case BSP_HAPTIC_THUMP: return 3;
        case BSP_HAPTIC_BUZZ:  return 4;
        case BSP_HAPTIC_CLICK:
        case BSP_HAPTIC_DOUBLE:
        default:               return 1;
    }
}

static esp_err_t aw_upload_waveform_library(uint16_t freq_hz)
{
    /* Pass 1: synthesize each wave once to learn its length. */
    size_t len[HAP_LIB_WAVES];
    for (int i = 0; i < HAP_LIB_WAVES; i++) {
        bool loop_inf = false;
        uint32_t dur_ms = 0;
        len[i] = synth_waveform(s_lib_effects[i], freq_hz, &loop_inf, &dur_ms);
        if (len[i] == 0) return ESP_ERR_INVALID_ARG;
    }
    uint16_t addr = (uint16_t)(AW86927_RAM_BASE + 1 + HAP_LIB_WAVES * 4);
    uint16_t start[HAP_LIB_WAVES], end[HAP_LIB_WAVES];
    for (int i = 0; i < HAP_LIB_WAVES; i++) {
        start[i] = addr;
        end[i] = (uint16_t)(addr + len[i] - 1);
        addr = (uint16_t)(end[i] + 1);
    }

    aw_force_standby();

    /* Enable SRAM init */
    ESP_RETURN_ON_ERROR(aw_update_bits(REG_SYSCTRL3, 0x04, 0x04), TAG, "RAMINIT ON");
    vTaskDelay(pdMS_TO_TICKS(2));

    ESP_RETURN_ON_ERROR(aw_write(REG_BASEADDRH, (uint8_t)(AW86927_RAM_BASE >> 8)), TAG, "BASEH");
    ESP_RETURN_ON_ERROR(aw_write(REG_BASEADDRL, (uint8_t)(AW86927_RAM_BASE & 0xFF)), TAG, "BASEL");
    ESP_RETURN_ON_ERROR(aw_write(REG_RAMADDRH, (uint8_t)(AW86927_RAM_BASE >> 8)), TAG, "RAMH");
    ESP_RETURN_ON_ERROR(aw_write(REG_RAMADDRL, (uint8_t)(AW86927_RAM_BASE & 0xFF)), TAG, "RAML");

    /* Version byte + one 4-byte [start_h, start_l, end_h, end_l] header per wave */
    uint8_t hdr[1 + HAP_LIB_WAVES * 4];
    hdr[0] = 0x01;
    for (int i = 0; i < HAP_LIB_WAVES; i++) {
        hdr[1 + i * 4 + 0] = (uint8_t)(start[i] >> 8);
        hdr[1 + i * 4 + 1] = (uint8_t)(start[i] & 0xFF);
        hdr[1 + i * 4 + 2] = (uint8_t)(end[i] >> 8);
        hdr[1 + i * 4 + 3] = (uint8_t)(end[i] & 0xFF);
    }
    ESP_RETURN_ON_ERROR(aw_write_ram_chunk(hdr, sizeof(hdr)), TAG, "LIB hdr");

    /* Pass 2: re-synthesize each wave (deterministic) and stream its data. */
    for (int i = 0; i < HAP_LIB_WAVES; i++) {
        bool loop_inf = false;
        uint32_t dur_ms = 0;
        size_t n = synth_waveform(s_lib_effects[i], freq_hz, &loop_inf, &dur_ms);
        if (n != len[i]) return ESP_ERR_INVALID_STATE; /* synth must be deterministic */
        ESP_RETURN_ON_ERROR(aw_write_ram_chunk(s_wave_buf, n), TAG, "LIB data");
    }

    /* Trigger VBAT detect while RAMINIT=1 (matches official driver) */
    aw_update_bits(REG_DETCFG2, 0x78, 0x00); /* DET_SEQ0 = VBAT (0) */
    aw_update_bits(REG_DETCFG1, 0x03, 0x01); /* DET_GO = DET_SEQ0 */
    vTaskDelay(pdMS_TO_TICKS(3));
    aw_update_bits(REG_DETCFG1, 0x03, 0x00); /* DET_GO = NA */

    /* Disable SRAM init */
    ESP_RETURN_ON_ERROR(aw_update_bits(REG_SYSCTRL3, 0x04, 0x00), TAG, "RAMINIT OFF");
    ESP_LOGI(TAG, "Waveform library uploaded: %d waves, %u bytes @ %uHz",
             HAP_LIB_WAVES, (unsigned)(addr - AW86927_RAM_BASE), (unsigned)freq_hz);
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
    esp_err_t err = aw_hw_configure();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "AW86927 re-configure failed after fault: %s", esp_err_to_name(err));
        return err;
    }

    /* Confirm the fault actually cleared: a latched SCP/OCD re-asserts
     * SYSINT within milliseconds if the short is still present. */
    vTaskDelay(pdMS_TO_TICKS(5));
    uint8_t check = 0;
    if (aw_read(REG_SYSINT, &check) != ESP_OK) return ESP_ERR_INVALID_RESPONSE;
    if (check & 0xA6) {
        ESP_LOGE(TAG, "AW86927 fault persists after recovery (SYSINT=0x%02X)", check);
        return ESP_ERR_INVALID_RESPONSE;
    }
    /* RSTN power-down wipes the SRAM, so reload the preloaded library
     * before the next tap (uses the current freq). */
    uint16_t freq = 0;
    portENTER_CRITICAL(&s_lock);
    freq = s_st.freq_hz;
    portEXIT_CRITICAL(&s_lock);
    if (aw_upload_waveform_library(freq) != ESP_OK) {
        ESP_LOGE(TAG, "AW86927 library reload failed after fault recovery");
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

/* Fault accounting: every real-fault event goes through here so a persistent
 * short cannot spin the reset+reinit loop forever. Returns true when the
 * chip is usable again, false when recovery failed or the driver is locked. */
static bool aw_recover_from_fault(void)
{
    portENTER_CRITICAL(&s_lock);
    s_st.fault_count++;
    uint32_t total = s_st.fault_count;
    portEXIT_CRITICAL(&s_lock);

    if (aw_clear_fault_and_recover() == ESP_OK) {
        s_consec_fault_fails = 0;
        ESP_LOGI(TAG, "AW86927 fault recovered (total faults=%lu)", (unsigned long)total);
        return true;
    }

    s_consec_fault_fails++;
    ESP_LOGE(TAG, "AW86927 recovery failed (%lu consecutive, %lu total)",
             (unsigned long)s_consec_fault_fails, (unsigned long)total);
    if (s_consec_fault_fails >= HAP_FAULT_MAX_CONSEC || total >= HAP_FAULT_MAX_TOTAL) {
        portENTER_CRITICAL(&s_lock);
        s_st.fault_locked = true;
        snprintf(s_st.status_msg, sizeof(s_st.status_msg),
                 "HAPTIC FAULT LOCKOUT (%lu) - reboot to retry", (unsigned long)total);
        portEXIT_CRITICAL(&s_lock);
        ESP_LOGE(TAG, "AW86927 locked out after %lu faults; playback disabled until reboot",
                 (unsigned long)total);
    }
    return false;
}

/* ================= F0 auto-calibration (chip-native BEMF) ================
 * AW86927 datasheet (V0.9 §CONT Mode, V1.2 §CONT Mode):
 *  - F0 detection: EN_F0_DET=1 (CONTCFG1 0x18 bit5) + BRK_EN=1
 *    (PLAYCFG3 0x08 bit2), PLAY_MODE=2 (CONT), GO=1.
 *  - F_PRE (CONTCFG2 0x19): preset drive, F0 = 24000 / code.
 *  - After GLB_STATE returns to standby (0x3F low nibble == 0), read
 *    CONTRD14/15 (0x25/0x26): F0 = 384000 / code. Accuracy ±2 Hz.
 *  - Auto-brake does NOT work while EN_F0_DET=1, so detection runs as a
 *    standalone pass and every register it touches is restored after.
 *  - Drive level is kept moderate (DRV1_LVL 0x60 = 75% of the 6.0V
 *    PVDD rail, ~4.5V) so the 9R iPhone LRA is never over-driven.
 * ======================================================================= */
typedef struct {
    uint8_t playcfg1, playcfg3;
    uint8_t contcfg1, contcfg2, contcfg6, contcfg7;
    uint8_t contcfg8, contcfg9, contcfg10, contcfg11, contcfg13;
} aw_f0_saved_regs_t;

static esp_err_t aw_f0_detect_once(uint16_t preset_hz, uint16_t *out_f0_hz,
                                   uint16_t *out_code)
{
    if (!s_dev || !out_f0_hz || !out_code) return ESP_ERR_INVALID_STATE;
    if (preset_hz < 120) preset_hz = 120;
    if (preset_hz > 220) preset_hz = 220;

    aw_force_standby();

    aw_f0_saved_regs_t sv = {0};
    uint8_t *regs[] = { &sv.playcfg1, &sv.playcfg3, &sv.contcfg1, &sv.contcfg2,
                        &sv.contcfg6, &sv.contcfg7, &sv.contcfg8, &sv.contcfg9,
                        &sv.contcfg10, &sv.contcfg11, &sv.contcfg13 };
    uint8_t addrs[] = { REG_PLAYCFG1, REG_PLAYCFG3, REG_CONTCFG1, REG_CONTCFG2,
                        REG_CONTCFG6, REG_CONTCFG7, REG_CONTCFG8, REG_CONTCFG9,
                        REG_CONTCFG10, REG_CONTCFG11, REG_CONTCFG13 };
    for (size_t i = 0; i < sizeof(addrs); i++) {
        if (aw_read(addrs[i], regs[i]) != ESP_OK) return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = ESP_OK;
    uint16_t f0_hz = 0, code = 0;
    bsp_imu_set_vibration_blanking(true);
    do {
        /* Preset drive frequency for the CONT sweep */
        uint8_t fpre = (uint8_t)(24000 / preset_hz);
        err = aw_write(REG_CONTCFG2, fpre);
        if (err != ESP_OK) break;
        /* TRACK_EN=0 (detection only, no live tracking), DRV1_LVL 0x60 */
        err = aw_write(REG_CONTCFG6, 0x60);
        if (err != ESP_OK) break;
        err = aw_write(REG_CONTCFG7, 0x50); /* DRV2_LVL */
        if (err != ESP_OK) break;
        err = aw_write(REG_CONTCFG8, 0x04); /* DRV1_TIME: 4 half-cycles */
        if (err != ESP_OK) break;
        err = aw_write(REG_CONTCFG9, 0x06); /* DRV2_TIME: 6 half-cycles */
        if (err != ESP_OK) break;
        err = aw_write(REG_CONTCFG10, 0x08); /* BRK_TIME: 8 half-cycles */
        if (err != ESP_OK) break;
        err = aw_write(REG_CONTCFG11, 0x0C); /* TRACK_MARGIN default */
        if (err != ESP_OK) break;
        /* EN_F0_DET=1 + SIN_MODE=1 (cos) */
        err = aw_update_bits(REG_CONTCFG1, 0x30, 0x30);
        if (err != ESP_OK) break;
        /* AUTO_BST=1 + BRK_EN=1 + PLAY_MODE=2 (CONT) */
        err = aw_update_bits(REG_PLAYCFG3, 0x17, 0x16);
        if (err != ESP_OK) break;

        uint8_t dummy = 0;
        aw_read(REG_SYSINT, &dummy);
        err = aw_write(REG_PLAYCFG4, 0x01); /* GO */
        if (err != ESP_OK) break;

        /* Wait for GLB_STATE == STANDBY (detection done, ~60ms typical) */
        bool done = false;
        for (uint32_t t = 0; t < 800; t += 5) {
            uint8_t glb = 0;
            if (aw_read(REG_GLBRD5, &glb) == ESP_OK && (glb & 0x0F) == 0) {
                done = true;
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(5));
        }
        if (!done) { err = ESP_ERR_TIMEOUT; break; }

        uint8_t hi = 0, lo = 0, acc = 0;
        if (aw_read(REG_CONTRD14, &hi) != ESP_OK ||
            aw_read(REG_CONTRD15, &lo) != ESP_OK) {
            err = ESP_ERR_INVALID_RESPONSE;
            break;
        }
        aw_read(REG_CONTRD18, &acc);
        code = (uint16_t)(((uint16_t)hi << 8) | lo);
        if (code == 0) { err = ESP_ERR_INVALID_RESPONSE; break; }
        f0_hz = (uint16_t)(384000 / code);
        ESP_LOGI(TAG, "F0 detect: code=%u -> %uHz (preset %uHz, ACC 0x%02X)",
                 (unsigned)code, (unsigned)f0_hz, (unsigned)preset_hz, acc);
        if (f0_hz < 100 || f0_hz > 240) { err = ESP_ERR_INVALID_RESPONSE; break; }
    } while (0);
    bsp_imu_set_vibration_blanking(false);

    /* Restore every register touched, back to RAM playback mode */
    aw_write(REG_PLAYCFG1, sv.playcfg1);
    aw_write(REG_PLAYCFG3, sv.playcfg3);
    aw_write(REG_CONTCFG1, sv.contcfg1);
    aw_write(REG_CONTCFG2, sv.contcfg2);
    aw_write(REG_CONTCFG6, sv.contcfg6);
    aw_write(REG_CONTCFG7, sv.contcfg7);
    aw_write(REG_CONTCFG8, sv.contcfg8);
    aw_write(REG_CONTCFG9, sv.contcfg9);
    aw_write(REG_CONTCFG10, sv.contcfg10);
    aw_write(REG_CONTCFG11, sv.contcfg11);
    aw_write(REG_CONTCFG13, sv.contcfg13);
    aw_force_standby();

    if (err == ESP_OK) {
        *out_f0_hz = f0_hz;
        *out_code = code;
    }
    return err;
}

static void aw_f0_calibrate_task(void *arg)
{
    bool auto_run = (bool)(intptr_t)arg;
    if (auto_run) {
        /* Give the boot sequence (display, UI, welcome) time to settle
         * before driving the LRA for detection. The welcome task waits
         * for calibration to finish, so the two never overlap. */
        vTaskDelay(pdMS_TO_TICKS(600));
        if (s_f0_busy) vTaskDelete(NULL);
        s_f0_busy = true;
        portENTER_CRITICAL(&s_lock);
        s_st.f0_calibrating = true;
        snprintf(s_st.status_msg, sizeof(s_st.status_msg),
                 "F0 calibrating... keep flat");
        portEXIT_CRITICAL(&s_lock);
    }
    if (!s_st.ready) {
        s_f0_busy = false;
        portENTER_CRITICAL(&s_lock);
        s_st.f0_calibrating = false;
        portEXIT_CRITICAL(&s_lock);
        vTaskDelete(NULL);
        return;
    }

    uint16_t vals[3] = {0};
    int n_valid = 0;
    for (int i = 0; i < 3; i++) {
        uint16_t f0 = 0, code = 0;
        uint16_t preset;
        portENTER_CRITICAL(&s_lock);
        preset = s_st.freq_hz;
        portEXIT_CRITICAL(&s_lock);
        if (aw_f0_detect_once(preset, &f0, &code) == ESP_OK) {
            vals[n_valid++] = f0;
            ESP_LOGI(TAG, "F0 detect #%d: %uHz", i + 1, (unsigned)f0);
        } else {
            ESP_LOGW(TAG, "F0 detect #%d failed", i + 1);
        }
        vTaskDelay(pdMS_TO_TICKS(120)); /* let residual ringing settle */
    }

    /* Median + spread check (datasheet accuracy is ±2 Hz) */
    uint16_t median = 0, spread = 0;
    if (n_valid > 0) {
        for (int i = 0; i < n_valid; i++) {
            for (int j = i + 1; j < n_valid; j++) {
                if (vals[j] < vals[i]) {
                    uint16_t t = vals[i]; vals[i] = vals[j]; vals[j] = t;
                }
            }
        }
        median = vals[n_valid / 2];
        spread = (uint16_t)(vals[n_valid - 1] - vals[0]);
    }

    portENTER_CRITICAL(&s_lock);
    s_st.f0_calibrating = false;
    if (n_valid >= 2 && spread <= 6) {
        s_st.f0_hz = median;
        s_st.f0_valid = true;
        s_st.f0_code = (uint16_t)(384000 / median);
        s_st.freq_hz = median;
        s_lib_dirty = true; /* new freq: rebuild the preloaded library on next tap */
        snprintf(s_st.status_msg, sizeof(s_st.status_msg),
                 "F0=%uHz (%d/3, spread %uHz) saved", (unsigned)median,
                 n_valid, (unsigned)spread);
    } else if (n_valid == 0) {
        snprintf(s_st.status_msg, sizeof(s_st.status_msg),
                 "F0 cal failed (no BEMF readback)");
    } else {
        snprintf(s_st.status_msg, sizeof(s_st.status_msg),
                 "F0 unstable %u-%uHz, kept %uHz", (unsigned)vals[0],
                 (unsigned)vals[n_valid - 1], (unsigned)s_st.freq_hz);
    }
    portEXIT_CRITICAL(&s_lock);

    if (n_valid >= 2 && spread <= 6) {
        hap_f0_save_nvs(median);
        ESP_LOGI(TAG, "F0 calibrated: %uHz (%d/3, spread %uHz), freq set + NVS saved",
                 (unsigned)median, n_valid, (unsigned)spread);
    } else {
        ESP_LOGW(TAG, "F0 calibration rejected: n_valid=%d median=%u spread=%u",
                 n_valid, (unsigned)median, (unsigned)spread);
    }
    s_f0_busy = false;
    vTaskDelete(NULL);
}

esp_err_t bsp_haptic_calibrate_f0_async(void)
{
    if (!s_st.ready || !s_dev || s_st.fault_locked) return ESP_ERR_INVALID_STATE;
    if (s_f0_busy) return ESP_ERR_INVALID_STATE;
    s_f0_busy = true;
    portENTER_CRITICAL(&s_lock);
    s_st.f0_calibrating = true;
    snprintf(s_st.status_msg, sizeof(s_st.status_msg),
             "F0 calibrating... keep flat");
    portEXIT_CRITICAL(&s_lock);
    BaseType_t ok = xTaskCreatePinnedToCore(aw_f0_calibrate_task, "hap_f0_cal",
                                            4096, (void *)(intptr_t)0, 5, NULL, 0);
    if (ok != pdPASS) {
        s_f0_busy = false;
        portENTER_CRITICAL(&s_lock);
        s_st.f0_calibrating = false;
        portEXIT_CRITICAL(&s_lock);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static void trigger_sram_play(uint8_t wave_id, bsp_haptic_rail_t rail, uint8_t gain_pct, bool loop_inf, uint32_t dur_ms)
{
    uint8_t vout = (uint8_t)(0x80 | s_rail_code[rail]); /* BST_MODE=1 + VREFSET */

    aw_write(REG_PLAYCFG1, vout);
    aw_update_bits(REG_PLAYCFG3, 0x17, 0x10); /* RAM mode (0x00) + BRK=0 + AUTO_BST=1 */
    aw_update_bits(REG_WAVCFG1, 0x7F, wave_id); /* WAVSEQ1 = preloaded wave */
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

    /* Real fault mask matches official Awinic aw8692x.c (BST_OVPM_OFF):
     * SCP(0x80) | UVL(0x20) | OCD(0x04) | OT(0x02) = 0xA6.
     * Transient BST_OVPI (0x40) on active brake / DOUBLE tap is normal BEMF kickback. */
    if (sysint & 0xA6) {
        ESP_LOGW(TAG, "AW86927 FAULT INT=0x%02X ST=0x%02X GLB=0x%02X (SCP=%d OVP=%d UVL=%d OCD=%d OT=%d)",
                 sysint, sysst, glb, (sysint >> 7) & 1, (sysint >> 6) & 1,
                 (sysint >> 5) & 1, (sysint >> 2) & 1, (sysint >> 1) & 1);
        /* Immediately clear & reset chip so protection does not stay latched.
         * Return value is now accounted: repeated failures lock the driver out. */
        aw_recover_from_fault();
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
        if (s_f0_busy) continue; /* F0 detection owns the chip; drop the tap */
        if (s_st.fault_locked) continue; /* locked out after repeated faults */

        uint16_t freq;
        uint8_t gain;
        bsp_haptic_rail_t rail;
        portENTER_CRITICAL(&s_lock);
        freq = s_st.freq_hz;
        gain = s_st.gain_pct;
        rail = s_st.rail;
        portEXIT_CRITICAL(&s_lock);

        /* Rebuild the preloaded library when the freq changed (UI tuner /
         * F0 calibration) since the last upload. A tap is then just GO. */
        if (s_lib_dirty) {
            if (aw_upload_waveform_library(freq) != ESP_OK) {
                ESP_LOGW(TAG, "Waveform library rebuild failed, tap dropped");
                continue;
            }
            s_lib_dirty = false;
        }

        bool loop_inf = false;
        uint32_t dur_ms = 20;
        synth_waveform(eff, freq, &loop_inf, &dur_ms); /* timing only; samples already in SRAM */

        /* Blank IMU ZUPT calibration during motor vibration */
        bsp_imu_set_vibration_blanking(true);

        /* Clear any residual latched fault before playing */
        uint8_t pre_int = 0;
        bool skip_play = false;
        if (aw_read(REG_SYSINT, &pre_int) == ESP_OK && (pre_int & 0xA6)) {
            skip_play = !aw_recover_from_fault(); /* still faulted / locked out */
        }

        if (!skip_play) {
            trigger_sram_play(hap_wave_id(eff), rail, gain, loop_inf, dur_ms);
            if (eff == BSP_HAPTIC_DOUBLE) {
                vTaskDelay(pdMS_TO_TICKS(55));
                trigger_sram_play(hap_wave_id(eff), rail, gain, false, dur_ms);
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
    /* Validate the ID: 0xFFFF/0x0000 means the bus is floating or the chip
     * is not there, and any other value is the wrong part. Do not proceed
     * to configure a chip that did not identify itself. */
    if (chip_id != AW86927_CHIPID && chip_id != AW86938_CHIPID) {
        ESP_LOGE(TAG, "AW86927 bad CHIPID=0x%04X (expected 0x9270/0x9380)", chip_id);
        portENTER_CRITICAL(&s_lock);
        s_st.chip_id = chip_id;
        snprintf(s_st.status_msg, sizeof(s_st.status_msg), "AW bad ID:%04X", chip_id);
        portEXIT_CRITICAL(&s_lock);
        return ESP_ERR_INVALID_RESPONSE;
    }
    ESP_LOGI(TAG, "AW86927 detected @ 0x%02X (CHIPID=0x%04X)", BSP_I2C_ADDR_AW86927, chip_id);

    esp_err_t err = aw_hw_configure();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "AW86927 init failed: %s", esp_err_to_name(err));
        return err;
    }

    /* Restore the last measured F0 (if any) before the worker starts,
     * so the first CLICK already drives at resonance. */
    hap_f0_load_nvs();

    /* Preload the waveform library so every tap is just WAVSEQ + GO.
     * If this fails, the worker retries on the first tap (s_lib_dirty). */
    if (aw_upload_waveform_library(s_st.freq_hz) != ESP_OK) {
        ESP_LOGW(TAG, "Waveform library upload failed at init; will retry on first tap");
        s_lib_dirty = true;
    } else {
        s_lib_dirty = false;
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

    /* No startup CLICK here: the first haptic is part of the coordinated
     * boot welcome sequence in app_main (chime + haptic on the same beat),
     * so the LRA must not fire alone before the screen is up. */

    /* First boot (no saved F0): auto-calibrate in the background. The
     * welcome sequence waits for it to finish, so the beats land clean.
     * Later boots reuse the NVS value. */
    if (!s_st.f0_valid) {
        xTaskCreatePinnedToCore(aw_f0_calibrate_task, "hap_f0_cal",
                                4096, (void *)(intptr_t)1, 5, NULL, 0);
    }
    return ESP_OK;
}

bool bsp_haptic_is_ready(void)
{
    return s_st.ready;
}

esp_err_t bsp_haptic_play_async(bsp_haptic_effect_t effect)
{
    if (!s_st.ready || !s_cmd_q) return ESP_ERR_INVALID_STATE;
    if (s_st.fault_locked) return ESP_ERR_INVALID_STATE; /* locked out: reboot to retry */
    if (s_f0_busy) return ESP_ERR_INVALID_STATE; /* calibration owns the chip */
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
    s_lib_dirty = true; /* worker rebuilds the preloaded library before next tap */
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
