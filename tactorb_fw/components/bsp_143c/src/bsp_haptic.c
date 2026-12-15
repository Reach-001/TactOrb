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
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_log.h"
#include "nvs.h"

static const char *TAG = "bsp_haptic";

/* AW86927 Register Map (verified against upstream Linux drivers/input/misc/aw86927.c) */
#define REG_RSTCFG          0x00
#define REG_SYSST           0x01
#define REG_SYSINT          0x02
#define REG_SYSINTM         0x03
#define REG_SYSST2          0x04
#define REG_SYSER           0x05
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
#define AW_FAULT_MASK 0xA6U
#define AW86927_RAM_BASE    0x0800
#define AW86927_SR_HZ       24000.0f
#define HAP_RECHECK ((bsp_haptic_effect_t)0x7F)
#define HAP_WAKE ((bsp_haptic_effect_t)0x7E)
static const uint32_t retry_ms[] = { 3000, 10000, 30000 };

/* PLAYCFG1 BST_VOUT = 3500mV + code * 62.5mV (capped at 6.5V for 9R iPhone 16P LRA safety) */
static const uint8_t s_rail_code[] = {
    /* AW86927 V1.2 PLAYCFG1 reserves all boost codes below 0x28. */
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
    .gain_pct = 64, /* Crisp watch-scale sweet spot for dead-beat waveforms */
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

/* F0 calibration state. s_f0_busy is checked by the playback worker so a
 * CLICK cannot start mid-detection and corrupt the BEMF readback. */
static volatile bool s_f0_busy = false;
static bool s_playing;
static uint16_t s_aw_vbat_mv = 0;
static bool s_uvlo_paused = false;
static bool s_bypass_mode = false; /* Auto-fallback to VBAT direct drive when boost SCP (0x90) persists */

/* Active fault mask: in Boost mode watch BST_SCP(0x80)|UVL(0x20)|OCD(0x04)|OT(0x02);
 * in Safe VBAT Bypass mode the boost stage is disabled so ignore BST_SCP(0x80) while
 * keeping UVL(0x20)|OCD(0x04)|OT(0x02) 100% enforced. */
static inline uint8_t aw_active_fault_mask(void)
{
    return s_bypass_mode ? 0x26U : AW_FAULT_MASK;
}

static bool reserve_calibration(void)
{
    portENTER_CRITICAL(&s_lock);
    bool allowed = s_st.ready && !s_st.fault_locked && !s_playing && !s_f0_busy;
    if (allowed) s_f0_busy = true;
    portEXIT_CRITICAL(&s_lock);
    return allowed;
}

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

/* Static PCM synthesis buffer in PSRAM (copied to I2C FIFO in chunks; max ~1000 samples) */
static EXT_RAM_BSS_ATTR uint8_t s_wave_buf[1024];

static esp_err_t aw_write(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = { reg, val };
    esp_err_t err = i2c_master_transmit(s_dev, buf, sizeof(buf), 60);
    if (err != ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(1));
        err = i2c_master_transmit(s_dev, buf, sizeof(buf), 60);
    }
    return err;
}

static esp_err_t aw_read(uint8_t reg, uint8_t *val)
{
    esp_err_t err = i2c_master_transmit_receive(s_dev, &reg, 1, val, 1, 60);
    if (err != ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(1));
        err = i2c_master_transmit_receive(s_dev, &reg, 1, val, 1, 60);
    }
    return err;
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

/* SYSINT is read-to-clear. Preserve the first fault and never issue GO
 * after a failed status read or a failed configuration transaction. */
static void aw_lock(const char *reason)
{
    portENTER_CRITICAL(&s_lock);
    s_st.fault_locked = true;
    s_st.ready = false;
    snprintf(s_st.status_msg, sizeof(s_st.status_msg), "%s", reason);
    portEXIT_CRITICAL(&s_lock);
    ESP_LOGE(TAG, "%s", reason);
    /* Wake the worker if the calibration task reported the fault. */
    if (s_cmd_q && s_f0_busy) {
        bsp_haptic_effect_t wake = HAP_WAKE;
        xQueueOverwrite(s_cmd_q, &wake);
    }
}

static esp_err_t aw_checked_int(uint8_t *flags)
{
    esp_err_t err = aw_read(REG_SYSINT, flags);
    if (err != ESP_OK) return err;
    if (*flags & aw_active_fault_mask()) {
        portENTER_CRITICAL(&s_lock);
        s_st.last_sysint = *flags;
        portEXIT_CRITICAL(&s_lock);
        ESP_LOGW(TAG, "AW86927 SYSINT=0x%02X", *flags);
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

/* Shadow cache for playback registers to cut per-tap I2C transactions from 12 to ~3 (<0.5ms latency) */
static struct {
    bool valid;
    uint8_t playcfg1;
    uint8_t playcfg2;
    uint8_t playcfg3;
    uint8_t wavcfg1;
    uint8_t wavcfg9;
} s_reg_cache = {0};

static inline void aw_invalidate_cache(void)
{
    s_reg_cache.valid = false;
}

static esp_err_t aw_hw_configure(void)
{
    aw_invalidate_cache();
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

    /* Closed-loop AAE (Advanced Auto-Brake Engine) & BEMF config */
    ESP_RETURN_ON_ERROR(aw_update_bits(REG_CONTCFG1, 0x40, 0x00), TAG, "CONTCFG1");
    ESP_RETURN_ON_ERROR(aw_write(REG_CONTCFG5, 0x58), TAG, "CONTCFG5");
    ESP_RETURN_ON_ERROR(aw_write(REG_CONTCFG10, 0x06), TAG, "CONTCFG10");
    ESP_RETURN_ON_ERROR(aw_write(REG_CONTCFG11, 0x0C), TAG, "CONTCFG11");
    ESP_RETURN_ON_ERROR(aw_write(REG_CONTCFG13, 0x62), TAG, "CONTCFG13");

    /* Detection & PWM config */
    ESP_RETURN_ON_ERROR(aw_update_bits(REG_DETCFG2, 0x07, 0x04), TAG, "DETCFG2");
    ESP_RETURN_ON_ERROR(aw_update_bits(REG_PWMCFG1, 0x80, 0x00), TAG, "PWMCFG1");
    ESP_RETURN_ON_ERROR(aw_write(REG_PWMCFG3, 0xBF), TAG, "PWMCFG3");
    ESP_RETURN_ON_ERROR(aw_write(REG_PWMCFG4, 0x32), TAG, "PWMCFG4");

    /* AW86927 V1.2, LRA Resistance Detect: gain 20 for 2..30 ohms.
     * Leave RAMINIT and restore D2S_GAIN before sampling AVG_DATA. */
    uint8_t saved = 0, r1 = 0, r2 = 0;
    ESP_RETURN_ON_ERROR(aw_read(REG_DETCFG2, &saved), TAG, "DET saved");
    ESP_RETURN_ON_ERROR(aw_update_bits(REG_SYSCTRL3, 0x04, 0x04), TAG, "DET RAMINIT");
    vTaskDelay(pdMS_TO_TICKS(2));
    ESP_RETURN_ON_ERROR(aw_update_bits(REG_DETCFG2, 0x7F, 0x1E), TAG, "DET RL");
    ESP_RETURN_ON_ERROR(aw_update_bits(REG_DETCFG1, 0x03, 0x01), TAG, "DET GO");
    vTaskDelay(pdMS_TO_TICKS(5));
    ESP_RETURN_ON_ERROR(aw_update_bits(REG_DETCFG1, 0x03, 0), TAG, "DET stop");
    ESP_RETURN_ON_ERROR(aw_update_bits(REG_SYSCTRL3, 0x04, 0), TAG, "DET exit");
    ESP_RETURN_ON_ERROR(aw_update_bits(REG_DETCFG2, 0x07, saved & 7), TAG, "DET restore");
    ESP_RETURN_ON_ERROR(aw_read(REG_DETRD1, &r1), TAG, "RL high");
    ESP_RETURN_ON_ERROR(aw_read(REG_DETRD2, &r2), TAG, "RL low");
    uint16_t rl_code = ((uint16_t)(r1 & 3) << 8) | r2;
    ESP_LOGI(TAG, "LRA RL raw=%u (gain 20, %u mOhm)", rl_code, (unsigned)rl_code * 608000U / 20480U);

    portENTER_CRITICAL(&s_lock);
    s_st.rl_mohm = (uint32_t)rl_code * 608000U / 20480U;
    portEXIT_CRITICAL(&s_lock);
    /* Board-specific plausibility window around the fitted 9 ohm LRA. */
    if (s_st.rl_mohm < 6000 || s_st.rl_mohm > 12000) {
        aw_lock("RL outside 6-12 ohm");
        return ESP_ERR_INVALID_RESPONSE;
    }

    /* Read AW86927 internal VBAT ADC (AW8692X_VBAT_FORMULA = 6075 * code / 1024 mV)
     * so we can distinguish post-UVLO low-voltage BST_SCPS (0x90) from a real short. */
    uint16_t vbat_mv = 0;
    if (aw_update_bits(REG_SYSCTRL3, 0x04, 0x04) == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(1));
        aw_update_bits(REG_DETCFG2, 0x78, 0x00); /* DET_SEQ0 = VBAT */
        aw_update_bits(REG_DETCFG1, 0x03, 0x01); /* DET_GO = DET_SEQ0 */
        vTaskDelay(pdMS_TO_TICKS(3));
        aw_update_bits(REG_DETCFG1, 0x03, 0x00); /* DET_GO = NA */
        uint8_t vh = 0, vl = 0;
        if (aw_read(REG_DETRD1, &vh) == ESP_OK && aw_read(REG_DETRD2, &vl) == ESP_OK) {
            uint16_t vcode = ((uint16_t)(vh & 0x03) << 8) | vl;
            vbat_mv = (uint16_t)(((uint32_t)vcode * 6075U) / 1024U);
        }
        aw_update_bits(REG_SYSCTRL3, 0x04, 0x00);
    }
    s_aw_vbat_mv = vbat_mv;

    /* Safe default boost voltage (6.0V), AUTO_BST=1 (boost activates only on GO), RAM mode, VBAT SW mode */
    s_bypass_mode = false;
    ESP_RETURN_ON_ERROR(aw_update_bits(REG_PLAYCFG3, 0x13, 0x10), TAG, "PLAYCFG3");
    ESP_RETURN_ON_ERROR(aw_write(REG_PLAYCFG1, (uint8_t)(0x80 | s_rail_code[BSP_HAPTIC_RAIL_6V0])), TAG, "PLAYCFG1");
    ESP_RETURN_ON_ERROR(aw_update_bits(REG_VBATCTRL, 0x40, 0x00), TAG, "VBATCTRL");

    /* Clear any transient power-on SYSINT latch, then verify live SYSST & SYSINT are clean */
    uint8_t boot_int = 0, sysst = 0, sysst2 = 0;
    ESP_RETURN_ON_ERROR(aw_read(REG_SYSINT, &boot_int), TAG, "clear boot SYSINT");
    vTaskDelay(pdMS_TO_TICKS(2));
    ESP_RETURN_ON_ERROR(aw_read(REG_SYSST, &sysst), TAG, "read SYSST");
    ESP_RETURN_ON_ERROR(aw_read(REG_SYSST2, &sysst2), TAG, "read SYSST2");
    ESP_LOGI(TAG, "AW health: SYSST=0x%02X SYSST2=0x%02X boot_INT=0x%02X VBAT=%umV",
             sysst, sysst2, boot_int, (unsigned)vbat_mv);
    if (sysst & AW_FAULT_MASK) {
        /* If ONLY BST_SCPS (0x80) is set while VBAT >= 3.4V and LRA RL is healthy (6-12 ohm),
         * switch to Safe Direct-VBAT Bypass Mode (disables boost stage, keeps OCD/OT/UVL active!). */
        if ((sysst & AW_FAULT_MASK) == 0x80U && vbat_mv >= 3400) {
            ESP_RETURN_ON_ERROR(aw_update_bits(REG_PLAYCFG3, 0x17, 0x00), TAG, "BYPASS PLAYCFG3");
            ESP_RETURN_ON_ERROR(aw_write(REG_PLAYCFG1, s_rail_code[BSP_HAPTIC_RAIL_6V0]), TAG, "BYPASS PLAYCFG1");
            aw_read(REG_SYSINT, &boot_int);
            vTaskDelay(pdMS_TO_TICKS(2));
            s_bypass_mode = true;
            s_uvlo_paused = false;
            ESP_LOGW(TAG, "AW86927 BST_SCPS (0x%02X) at healthy VBAT=%umV -> Safe VBAT Bypass Mode active",
                     sysst, (unsigned)vbat_mv);
            uint8_t dummy_bp = 0;
            return aw_checked_int(&dummy_bp);
        }
        bool low_vbat = ((sysst & 0xA0) != 0) && (vbat_mv == 0 || vbat_mv < 3650);
        portENTER_CRITICAL(&s_lock);
        s_st.last_sysint = sysst;
        s_uvlo_paused = low_vbat;
        if (low_vbat) {
            snprintf(s_st.status_msg, sizeof(s_st.status_msg),
                     "Low VBAT (%umV): charging...", (unsigned)vbat_mv);
        }
        portEXIT_CRITICAL(&s_lock);
        if (low_vbat) {
            ESP_LOGW(TAG, "AW86927 low-voltage protection (SYSST=0x%02X, VBAT=%umV); will auto-resume once charged",
                     sysst, (unsigned)vbat_mv);
        } else {
            ESP_LOGW(TAG, "AW86927 live fault SYSST=0x%02X (VBAT=%umV)", sysst, (unsigned)vbat_mv);
        }
        return ESP_ERR_INVALID_RESPONSE;
    }
    s_uvlo_paused = false;
    uint8_t dummy = 0;
    return aw_checked_int(&dummy);
}

/* Forward: defined below; the library uploader synthesizes each wave. */
static size_t synth_waveform(bsp_haptic_effect_t eff, uint16_t freq_hz,
                             bool *out_loop_inf, uint32_t *out_dur_ms);

/* Preloaded 5-wave Apple Core Haptics-style library (Intensity x Sharpness):
 *   1 = CLICK  (1.06*F0 crisp micro-switch pulse + hardware AAE closed-loop brake)
 *   2 = TICK   (1.32*F0 ultra-tight 5.7ms rotary crown micro-detent + AAE brake)
 *   3 = TAP    (1.00*F0 balanced button transient + AAE brake)
 *   4 = THUMP  (0.92*F0 deep sub-resonant 2-cycle physical impact + AAE brake)
 *   5 = BUZZ   (1.00*F0 pure sine loop for 250ms diagnostic sweep) */
#define HAP_LIB_WAVES 5
static const bsp_haptic_effect_t s_lib_effects[HAP_LIB_WAVES] = {
    BSP_HAPTIC_CLICK, BSP_HAPTIC_TICK, BSP_HAPTIC_TAP, BSP_HAPTIC_THUMP, BSP_HAPTIC_BUZZ,
};
static uint32_t s_wave_ms[HAP_LIB_WAVES];
static volatile bool s_lib_dirty = true; /* rebuild library before next play */

static uint8_t hap_wave_id(bsp_haptic_effect_t eff)
{
    switch (eff) {
        case BSP_HAPTIC_TICK:  return 2;
        case BSP_HAPTIC_TAP:   return 3;
        case BSP_HAPTIC_THUMP: return 4;
        case BSP_HAPTIC_BUZZ:  return 5;
        case BSP_HAPTIC_CLICK:
        case BSP_HAPTIC_DOUBLE:
        default:               return 1;
    }
}

static esp_err_t aw_upload_waveform_library(uint16_t freq_hz)
{
    aw_invalidate_cache();
    if (freq_hz < 80) freq_hz = 80;
    if (freq_hz > 240) freq_hz = 240;

    /* Lock AAE closed-loop auto-brake BEMF zero-crossing window to active LRA F0!
     * Awinic formula: F_PRE = 24000 / f0_hz; DRV_WIDTH = 24000 / f0_hz - 8 - brk_gain(8) - track_margin(12). */
    uint32_t fpre = 24000U / (uint32_t)freq_hz;
    if (fpre > 255U) fpre = 255U;
    int32_t drv_w = (int32_t)fpre - 8 - 8 - 12;
    if (drv_w < 16) drv_w = 16;
    if (drv_w > 255) drv_w = 255;

    /* Pass 1: synthesize each wave once to learn its length. */
    size_t len[HAP_LIB_WAVES];
    for (int i = 0; i < HAP_LIB_WAVES; i++) {
        bool loop_inf = false;
        uint32_t dur_ms = 0;
        len[i] = synth_waveform(s_lib_effects[i], freq_hz, &loop_inf, &dur_ms);
        if (len[i] == 0) return ESP_ERR_INVALID_ARG;
        s_wave_ms[i] = dur_ms;
    }
    uint16_t addr = (uint16_t)(AW86927_RAM_BASE + 1 + HAP_LIB_WAVES * 4);
    uint16_t start[HAP_LIB_WAVES], end[HAP_LIB_WAVES];
    for (int i = 0; i < HAP_LIB_WAVES; i++) {
        start[i] = addr;
        end[i] = (uint16_t)(addr + len[i] - 1);
        addr = (uint16_t)(end[i] + 1);
    }

    ESP_RETURN_ON_ERROR(aw_force_standby(), TAG, "RAM standby");
    ESP_RETURN_ON_ERROR(aw_write(REG_CONTCFG2, (uint8_t)fpre), TAG, "AAE F_PRE");
    ESP_RETURN_ON_ERROR(aw_write(REG_CONTCFG3, (uint8_t)drv_w), TAG, "AAE DRV_WIDTH");

    /* Enable SRAM init */
    ESP_RETURN_ON_ERROR(aw_update_bits(REG_SYSCTRL3, 0x04, 0x04), TAG, "RAMINIT ON");
    vTaskDelay(pdMS_TO_TICKS(2));

    esp_err_t err = aw_write(REG_BASEADDRH, (uint8_t)(AW86927_RAM_BASE >> 8));
    if (err == ESP_OK) err = aw_write(REG_BASEADDRL, (uint8_t)(AW86927_RAM_BASE & 0xFF));
    if (err == ESP_OK) err = aw_write(REG_RAMADDRH, (uint8_t)(AW86927_RAM_BASE >> 8));
    if (err == ESP_OK) err = aw_write(REG_RAMADDRL, (uint8_t)(AW86927_RAM_BASE & 0xFF));

    /* Version byte + one 4-byte [start_h, start_l, end_h, end_l] header per wave */
    uint8_t hdr[1 + HAP_LIB_WAVES * 4];
    hdr[0] = 0x01;
    for (int i = 0; i < HAP_LIB_WAVES; i++) {
        hdr[1 + i * 4 + 0] = (uint8_t)(start[i] >> 8);
        hdr[1 + i * 4 + 1] = (uint8_t)(start[i] & 0xFF);
        hdr[1 + i * 4 + 2] = (uint8_t)(end[i] >> 8);
        hdr[1 + i * 4 + 3] = (uint8_t)(end[i] & 0xFF);
    }
    if (err == ESP_OK) err = aw_write_ram_chunk(hdr, sizeof(hdr));

    /* Pass 2: re-synthesize each wave (deterministic) and stream its data. */
    for (int i = 0; i < HAP_LIB_WAVES && err == ESP_OK; i++) {
        bool loop_inf = false;
        uint32_t dur_ms = 0;
        size_t n = synth_waveform(s_lib_effects[i], freq_hz, &loop_inf, &dur_ms);
        if (n != len[i]) {
            err = ESP_ERR_INVALID_STATE; /* synth must be deterministic */
            break;
        }
        err = aw_write_ram_chunk(s_wave_buf, n);
    }

    if (err == ESP_OK) {
        /* Trigger VBAT detect while RAMINIT=1 (matches official driver) */
        aw_update_bits(REG_DETCFG2, 0x78, 0x00); /* DET_SEQ0 = VBAT (0) */
        aw_update_bits(REG_DETCFG1, 0x03, 0x01); /* DET_GO = DET_SEQ0 */
        vTaskDelay(pdMS_TO_TICKS(3));
        aw_update_bits(REG_DETCFG1, 0x03, 0x00); /* DET_GO = NA */
    }

    /* Always disable SRAM init before returning so the IC never stays stuck in RAMINIT */
    esp_err_t off_err = aw_update_bits(REG_SYSCTRL3, 0x04, 0x00);
    if (err != ESP_OK) return err;
    if (off_err != ESP_OK) return off_err;
    ESP_LOGI(TAG, "Waveform library uploaded: %d waves, %u bytes @ %uHz",
             HAP_LIB_WAVES, (unsigned)(addr - AW86927_RAM_BASE), (unsigned)freq_hz);
    return ESP_OK;
}

static size_t synth_waveform(bsp_haptic_effect_t eff, uint16_t freq_hz, bool *out_loop_inf, uint32_t *out_dur_ms)
{
    if (freq_hz < 80) freq_hz = 80;
    if (freq_hz > 240) freq_hz = 240;

    float spc = AW86927_SR_HZ / (float)freq_hz;
    size_t n = 0;
    *out_loop_inf = false;

    /* Dead-beat active counter-phase braking inside SRAM (matched to high-Q iPhone LRA,
     * half-cycle decay gamma ~ 0.90). Driving [+sin, -sin] without active brake doubles
     * residual ringing (~100ms buzz); explicit counter-phase braking cancels residual
     * kinetic energy to ~0 in 1-2 cycles for a dry, razor-crisp Apple Watch "click". */
    if (eff == BSP_HAPTIC_CLICK || eff == BSP_HAPTIC_DOUBLE) {
        /* Zero-DC dead-beat 3-half-cycle click @ 1.00*F0 (~11.2ms @ 133Hz):
         * +120 (launch) -> -12 (coast) -> -108 (counter-phase slam brake).
         * DC = 0, residual R = 0.81*120 - 0.90*(-12) - 108 = 0.0 -> razor-crisp! */
        size_t half = (size_t)lroundf(spc * 0.5f);
        if (half < 24) half = 24;
        n = 3 * half;
        if (n > sizeof(s_wave_buf)) {
            half = sizeof(s_wave_buf) / 3;
            n = 3 * half;
        }
        const float amps[3] = { 120.0f, -12.0f, -108.0f };
        for (int k = 0; k < 3; k++) {
            size_t base = (size_t)k * half;
            for (size_t i = 0; i < half; i++) {
                float ph = (float)M_PI * (float)i / (float)half;
                s_wave_buf[base + i] = (uint8_t)(int8_t)lroundf(amps[k] * sinf(ph));
            }
        }
        *out_dur_ms = (uint32_t)((n * 1000) / 24000) + 4;
    } else if (eff == BSP_HAPTIC_TICK) {
        /* Crisp 2-half-cycle dead-beat escapement snap @ exact 1.00*F0 (~7.5ms @ 133Hz):
         * +126 (max resonant impulse) -> +110 (180-deg counter-phase active brake).
         * Exact F0 delivers ~35% higher peak G-force while stopping dead in 1 cycle! */
        size_t half = (size_t)lroundf(spc * 0.5f);
        if (half < 22) half = 22;
        n = 2 * half;
        if (n > sizeof(s_wave_buf)) n = sizeof(s_wave_buf);
        const float amps[2] = { 126.0f, 110.0f };
        for (int k = 0; k < 2; k++) {
            size_t base = (size_t)k * half;
            for (size_t i = 0; i < half; i++) {
                float ph = (float)M_PI * (float)i / (float)half;
                s_wave_buf[base + i] = (uint8_t)(int8_t)lroundf(amps[k] * sinf(ph));
            }
        }
        *out_dur_ms = (uint32_t)((n * 1000) / 24000) + 2;
    } else if (eff == BSP_HAPTIC_TAP) {
        /* Crisp zero-DC dead-beat 3-half-cycle UI tap @ 1.05*F0 (~10.7ms @ 133Hz):
         * +104 (clean launch) -> -10 (coast) -> -94 (dead-beat brake). DC = 0, R ~ 0. */
        float eff_f = (float)freq_hz * 1.05f;
        size_t half = (size_t)lroundf((AW86927_SR_HZ / eff_f) * 0.5f);
        if (half < 22) half = 22;
        n = 3 * half;
        if (n > sizeof(s_wave_buf)) {
            half = sizeof(s_wave_buf) / 3;
            n = 3 * half;
        }
        const float amps[3] = { 104.0f, -10.0f, -94.0f };
        for (int k = 0; k < 3; k++) {
            size_t base = (size_t)k * half;
            for (size_t i = 0; i < half; i++) {
                float ph = (float)M_PI * (float)i / (float)half;
                s_wave_buf[base + i] = (uint8_t)(int8_t)lroundf(amps[k] * sinf(ph));
            }
        }
        *out_dur_ms = (uint32_t)((n * 1000) / 24000) + 4;
    } else if (eff == BSP_HAPTIC_THUMP) {
        /* Compact weighty low-end impact + double active brake @ 0.95*F0 (~15.8ms):
         * +100, -100 (build mass punch) -> -120, +46 (dead-beat stop, R ~ 0). */
        float eff_f = (float)freq_hz * 0.95f;
        if (eff_f < 80.0f) eff_f = 80.0f;
        size_t half = (size_t)lroundf((AW86927_SR_HZ / eff_f) * 0.5f);
        n = 4 * half;
        if (n > sizeof(s_wave_buf)) {
            half = sizeof(s_wave_buf) / 4;
            n = 4 * half;
        }
        const float amps[4] = { 100.0f, -100.0f, -120.0f, 46.0f };
        for (int k = 0; k < 4; k++) {
            size_t base = (size_t)k * half;
            for (size_t i = 0; i < half; i++) {
                float ph = (float)M_PI * (float)i / (float)half;
                s_wave_buf[base + i] = (uint8_t)(int8_t)lroundf(amps[k] * sinf(ph));
            }
        }
        *out_dur_ms = (uint32_t)((n * 1000) / 24000) + 5;
    } else {
        /* BSP_HAPTIC_BUZZ: 1 seamless pure sine cycle played in infinite loop for 250ms */
        n = (size_t)lroundf(spc);
        if (n < 60) n = 60;
        if (n > sizeof(s_wave_buf)) n = sizeof(s_wave_buf);
        for (size_t i = 0; i < n; i++) {
            float ph = 2.0f * (float)M_PI * (float)i / (float)n;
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
    ESP_LOGW(TAG, "Recovering AW86927, original SYSINT=0x%02X", s_st.last_sysint);

    /* Hard shutdown via AW_RSTN (25ms allows VREG/PVDD discharge to clear analog OCD latch),
     * followed by software reset + full re-configure */
    if (bsp_ioexp_is_ready()) {
        ESP_RETURN_ON_ERROR(bsp_ioexp_set_pin(IOEXP_PIN_AW_RSTN, false), TAG, "AW_RSTN");
        vTaskDelay(pdMS_TO_TICKS(25));
        ESP_RETURN_ON_ERROR(bsp_ioexp_set_pin(IOEXP_PIN_AW_RSTN, true), TAG, "AW_RSTN");
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_RETURN_ON_ERROR(aw_write(REG_RSTCFG, 0xAA), TAG, "AW reset");
    vTaskDelay(pdMS_TO_TICKS(5));
    uint8_t hi = 0, lo = 0;
    ESP_RETURN_ON_ERROR(aw_read(REG_CHIPIDH, &hi), TAG, "recheck IDH");
    ESP_RETURN_ON_ERROR(aw_read(REG_CHIPIDL, &lo), TAG, "recheck IDL");
    if (((hi << 8) | lo) != s_st.chip_id) return ESP_ERR_INVALID_RESPONSE;
    esp_err_t err = aw_hw_configure();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "AW86927 re-configure failed after fault: %s", esp_err_to_name(err));
        return err;
    }

    /* Confirm the fault actually cleared: a latched SCP/OCD re-asserts
     * SYSINT within milliseconds if the short is still present. */
    vTaskDelay(pdMS_TO_TICKS(5));
    uint8_t check = 0;
    if (aw_checked_int(&check) != ESP_OK) {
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
    ESP_RETURN_ON_ERROR(aw_wait_standby(40), TAG, "recheck standby");
    ESP_RETURN_ON_ERROR(aw_checked_int(&check), TAG, "recheck status");
    uint8_t st = 0;
    ESP_RETURN_ON_ERROR(aw_read(REG_SYSST, &st), TAG, "recheck SYSST");
    if (st & aw_active_fault_mask()) return ESP_ERR_INVALID_RESPONSE;
    portENTER_CRITICAL(&s_lock);
    s_lib_dirty = s_st.freq_hz != freq;
    portEXIT_CRITICAL(&s_lock);
    return ESP_OK;
}

static void aw_recover_from_fault(uint8_t flags)
{
    portENTER_CRITICAL(&s_lock);
    s_st.fault_count++;
    portEXIT_CRITICAL(&s_lock);
    const char *kind = (flags & 0x80) ? "SCP" :
                       (flags & 0x04) ? "OCD" :
                       (flags & 0x20) ? "UVL" :
                       (flags & 0x02) ? "OT"  : "FLT";
    char msg[64];
    snprintf(msg, sizeof(msg), "Fault %s (0x%02X): recheck", kind, (unsigned)flags);
    aw_lock(msg);
}

/* Only the playback worker touches hardware during recovery. No test pulse. */
static bool recheck_driver(void)
{
    portENTER_CRITICAL(&s_lock);
    s_st.checking = true;
    s_st.rl_mohm = 0;
    snprintf(s_st.status_msg, sizeof(s_st.status_msg), "Checking LRA...");
    portEXIT_CRITICAL(&s_lock);
    esp_err_t err = aw_clear_fault_and_recover();
    xQueueReset(s_cmd_q); /* Never replay a tap pending at the time of a fault. */
    portENTER_CRITICAL(&s_lock);
    s_st.checking = false;
    s_st.ready = err == ESP_OK;
    s_st.fault_locked = !s_st.ready;
    if (s_st.ready) {
        s_st.last_sysint = 0;
        s_uvlo_paused = false;
        snprintf(s_st.status_msg, sizeof(s_st.status_msg), "Ready: %u mOhm", (unsigned)s_st.rl_mohm);
    } else if (s_uvlo_paused) {
        snprintf(s_st.status_msg, sizeof(s_st.status_msg),
                 "Low VBAT (%umV): auto-retry", (unsigned)s_aw_vbat_mv);
    } else {
        snprintf(s_st.status_msg, sizeof(s_st.status_msg), "Check failed: %s", esp_err_to_name(err));
    }
    portEXIT_CRITICAL(&s_lock);
    ESP_LOGI(TAG, "Recheck %s RL=%u mOhm", esp_err_to_name(err), (unsigned)s_st.rl_mohm);
    return err == ESP_OK;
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

    ESP_RETURN_ON_ERROR(aw_force_standby(), TAG, "F0 standby");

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
        /* AUTO_BST=(!s_bypass_mode) + BRK_EN=1 + PLAY_MODE=2 (CONT) */
        err = aw_update_bits(REG_PLAYCFG3, 0x17, s_bypass_mode ? 0x06 : 0x16);
        if (err != ESP_OK) break;

        uint8_t dummy = 0;
        err = aw_checked_int(&dummy);
        if (err != ESP_OK) { aw_lock("F0 preflight failed"); break; }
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
        if (!done) { err = ESP_ERR_TIMEOUT; aw_lock("F0 timeout"); break; }
        err = aw_checked_int(&dummy);
        if (err != ESP_OK) { aw_lock("F0 status fault"); break; }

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
    aw_invalidate_cache();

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
        if (!reserve_calibration()) {
            vTaskDelete(NULL);
            return;
        }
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
        if (s_st.fault_locked) {
            portENTER_CRITICAL(&s_lock);
            s_st.f0_calibrating = false;
            s_f0_busy = false;
            portEXIT_CRITICAL(&s_lock);
            vTaskDelete(NULL);
            return;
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
    if (!reserve_calibration()) return ESP_ERR_INVALID_STATE;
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

static bool trigger_sram_play(uint8_t wave_id, bsp_haptic_rail_t rail, uint8_t gain_pct, bool loop_inf, uint32_t dur_ms)
{
    if (rail != BSP_HAPTIC_RAIL_6V0 && rail != BSP_HAPTIC_RAIL_6V5) return false;
    if (!gain_pct || gain_pct > BSP_HAPTIC_GAIN_MAX) return false;
    /* In Safe VBAT Bypass Mode (~3.65V effective vs 6.0V), compensate gain by 1.65x so punch matches */
    uint32_t eff_gain = s_bypass_mode ? ((uint32_t)gain_pct * 165U / 100U) : (uint32_t)gain_pct;
    if (eff_gain > 100U) eff_gain = 100U;
    uint8_t gain_reg = (uint8_t)((eff_gain * 0x80U) / 100U);
    if (gain_reg < 0x0C) gain_reg = 0x0C;

    /* PLAYCFG1/PLAYCFG3: Boost mode uses BST_MODE(0x80) + AUTO_BST(0x10);
     * Safe VBAT Bypass mode keeps both 0 so boost stage never fires. */
    const uint8_t playcfg1 = s_bypass_mode
        ? s_rail_code[rail]
        : (uint8_t)(0x80 | s_rail_code[rail]);
    const uint8_t playcfg3 = s_bypass_mode ? 0x00 : 0x10;
    const uint8_t wavcfg9  = loop_inf ? 0xF0 : 0x00;

    uint8_t flags = 0;
    bool ok = (aw_wait_standby(60) == ESP_OK);
    if (ok && (!s_reg_cache.valid || s_reg_cache.playcfg1 != playcfg1)) {
        ok = (aw_write(REG_PLAYCFG1, playcfg1) == ESP_OK);
        if (ok) s_reg_cache.playcfg1 = playcfg1;
    }
    if (ok && (!s_reg_cache.valid || s_reg_cache.playcfg3 != playcfg3)) {
        ok = (aw_update_bits(REG_PLAYCFG3, 0x17, playcfg3) == ESP_OK);
        if (ok) s_reg_cache.playcfg3 = playcfg3;
    }
    if (ok && (!s_reg_cache.valid || s_reg_cache.wavcfg1 != wave_id)) {
        ok = (aw_write(REG_WAVCFG1, wave_id & 0x7F) == ESP_OK);
        if (ok) s_reg_cache.wavcfg1 = wave_id;
    }
    if (ok && !s_reg_cache.valid) {
        ok = (aw_write(REG_WAVCFG2, 0x00) == ESP_OK);
    }
    if (ok && (!s_reg_cache.valid || s_reg_cache.wavcfg9 != wavcfg9)) {
        ok = (aw_update_bits(REG_WAVCFG9, 0xF0, wavcfg9) == ESP_OK);
        if (ok) s_reg_cache.wavcfg9 = wavcfg9;
    }
    if (ok && (!s_reg_cache.valid || s_reg_cache.playcfg2 != gain_reg)) {
        ok = (aw_write(REG_PLAYCFG2, gain_reg) == ESP_OK);
        if (ok) s_reg_cache.playcfg2 = gain_reg;
    }
    if (!ok) {
        aw_invalidate_cache();
        aw_lock("Playback setup failed");
        return false;
    }
    s_reg_cache.valid = true;

    esp_err_t err = aw_checked_int(&flags);
    if (err != ESP_OK) {
        if (flags & aw_active_fault_mask()) aw_recover_from_fault(flags);
        else aw_lock("Preflight I2C error");
        return false;
    }
    if (aw_write(REG_PLAYCFG4, 0x01) != ESP_OK) {
        aw_invalidate_cache();
        if (bsp_ioexp_is_ready()) bsp_ioexp_set_pin(IOEXP_PIN_AW_RSTN, false);
        aw_lock("GO I2C error");
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(dur_ms));
    esp_err_t stopped = loop_inf ? aw_force_standby() : aw_wait_standby(60);
    if (loop_inf) aw_invalidate_cache(); /* aw_force_standby touches PLAYCFG3 */
    flags = 0;
    err = aw_checked_int(&flags);
    if (stopped != ESP_OK || (err != ESP_OK && !(flags & aw_active_fault_mask()))) {
        aw_invalidate_cache();
        if (bsp_ioexp_is_ready()) bsp_ioexp_set_pin(IOEXP_PIN_AW_RSTN, false);
        aw_lock("Stop/status failed");
        return false;
    }
    if (flags & aw_active_fault_mask()) {
        uint8_t sysst = 0;
        aw_read(REG_SYSST, &sysst);
        ESP_LOGW(TAG, "Playback fault wave=%u gain_reg=%u rail=%d INT=0x%02X ST=0x%02X",
                 wave_id, gain_reg, (int)rail, flags, sysst);
        aw_recover_from_fault(flags);
        return false;
    }
    portENTER_CRITICAL(&s_lock);
    s_st.last_sysint = flags;
    portEXIT_CRITICAL(&s_lock);
    return true;
}

/* A newer request cancels the remaining beats, never an active pulse.
 * Peek leaves the latest request in the one-slot queue for the worker. */
static bool wait_next_beat(uint32_t ms)
{
    bsp_haptic_effect_t pending;
    return xQueuePeek(s_cmd_q, &pending, pdMS_TO_TICKS(ms)) != pdTRUE &&
           !s_f0_busy && !s_st.fault_locked;
}

/* Minimum quiet gap between any two pulses so LRA mechanical ringing and
 * back-EMF decay before the next drive cycle (dead-beat braking settles in <10ms). */
#define HAP_MIN_GAP_MS       12U
#define HAP_TICK_COOLDOWN_MS 22U

/* Gain is relative to the selected master level (Apple UIFeedbackGenerator tiers). */
static uint8_t scale_gain(uint8_t master, unsigned weight)
{
    uint32_t g = ((uint32_t)master * weight + 50U) / 100U;
    if (g > BSP_HAPTIC_GAIN_MAX) g = BSP_HAPTIC_GAIN_MAX;
    return (uint8_t)g;
}

static uint8_t effect_gain(bsp_haptic_effect_t effect, uint8_t master)
{
    unsigned weight;
    switch (effect) {
        case BSP_HAPTIC_TICK:    weight = 78;  break; /* Crisp, unmistakable Apple Picker / Crown detent */
        case BSP_HAPTIC_TAP:     weight = 84;  break; /* Solid, clean UI button tap */
        case BSP_HAPTIC_CLICK:   weight = 92;  break; /* Punchy Force-Touch confirmation */
        case BSP_HAPTIC_DOUBLE:  weight = 92;  break; /* Distinct blind-op double-tap: Beat 1 92% CLICK -> 115ms -> Beat 2 100% CLICK */
        case BSP_HAPTIC_SUCCESS: weight = 58;  break; /* Beat 1 clear TICK -> Beat 2 96% CLICK */
        case BSP_HAPTIC_ERROR:   weight = 84;  break; /* Crisp 3-beat staccato warning */
        case BSP_HAPTIC_THUMP:   weight = 100; break; /* Weighty low-end impact */
        case BSP_HAPTIC_BUZZ:    weight = 68;  break; /* Balanced wearable alert */
        case BSP_HAPTIC_ALARM: {
            /* Soft-firm tabletop timer alarm (-20% again): 48..51% smooth resonant pulse */
            uint8_t g = scale_gain(master, 77);
            if (g < 48) g = 48;
            if (g > 51) g = 51;
            return g;
        }
        default: return 0;
    }
    return scale_gain(master, weight);
}

static void haptic_worker_task(void *arg)
{
    (void)arg;
    bsp_haptic_effect_t eff;
    bool imu_blanked = false;
    TickType_t last_tick = 0;
    bool have_tick = false;
    TickType_t last_pulse_end = 0;
    bool have_pulse = false;
    size_t retry = 0;

    while (1) {
        /* All exits, including a failed upload or pulse, return here. */
        portENTER_CRITICAL(&s_lock);
        s_playing = false;
        bool paused = s_st.fault_locked;
        portEXIT_CRITICAL(&s_lock);
        if (paused) {
            if (imu_blanked) {
                vTaskDelay(pdMS_TO_TICKS(60));
                bsp_imu_set_vibration_blanking(false);
                imu_blanked = false;
            }
            if (s_f0_busy) {
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
            TickType_t delay = portMAX_DELAY;
            if (retry < sizeof(retry_ms) / sizeof(retry_ms[0])) {
                delay = pdMS_TO_TICKS(retry_ms[retry]);
            } else if (s_uvlo_paused || (s_st.last_sysint & 0xA0)) {
                /* Post-UVLO / BST_SCPS: keep polling every 15s until battery charges up */
                delay = pdMS_TO_TICKS(15000);
            }
            bool manual = xQueueReceive(s_cmd_q, &eff, delay) == pdTRUE;
            if (manual && eff != HAP_RECHECK) continue;
            if (recheck_driver()) retry = 0;
            else if (!manual) retry++;
            continue;
        }
        TickType_t wait = imu_blanked ? pdMS_TO_TICKS(60) : portMAX_DELAY;
        if (xQueueReceive(s_cmd_q, &eff, wait) != pdTRUE) {
            /* 60ms quiet after last vibration: safe to re-enable IMU ZUPT */
            if (imu_blanked) {
                bsp_imu_set_vibration_blanking(false);
                imu_blanked = false;
            }
            continue;
        }
        if (eff == HAP_WAKE || eff == HAP_RECHECK || !s_dev || !s_st.ready) continue;
        if (s_f0_busy) continue; /* F0 detection owns the chip; drop the tap */
        if (s_st.fault_locked) continue; /* locked out after repeated faults */

        /* Drop excess wheel/slider detents, never defer them past release. */
        if (eff == BSP_HAPTIC_TICK && have_tick &&
            xTaskGetTickCount() - last_tick < pdMS_TO_TICKS(HAP_TICK_COOLDOWN_MS)) continue;

        /* Enforce global minimum quiet window after any previous pulse so
         * residual LRA BEMF settles before re-energizing the H-bridge. */
        if (have_pulse) {
            TickType_t elapsed = xTaskGetTickCount() - last_pulse_end;
            TickType_t min_gap = pdMS_TO_TICKS(HAP_MIN_GAP_MS);
            if (elapsed < min_gap) {
                vTaskDelay(min_gap - elapsed);
                if (s_f0_busy || s_st.fault_locked) continue;
            }
        }

        uint16_t freq;
        uint8_t gain;
        bsp_haptic_rail_t rail;
        portENTER_CRITICAL(&s_lock);
        if (s_f0_busy || s_st.fault_locked) {
            portEXIT_CRITICAL(&s_lock);
            continue;
        }
        s_playing = true;
        freq = s_st.freq_hz;
        gain = s_st.gain_pct;
        rail = s_st.rail;
        portEXIT_CRITICAL(&s_lock);

        /* Rebuild the preloaded library when the freq changed (UI tuner /
         * F0 calibration) since the last upload. A tap is then just GO. */
        if (s_lib_dirty) {
            if (aw_upload_waveform_library(freq) != ESP_OK) {
                ESP_LOGW(TAG, "Waveform library rebuild failed; triggering fault recovery");
                portENTER_CRITICAL(&s_lock);
                s_playing = false;
                portEXIT_CRITICAL(&s_lock);
                aw_lock("waveform library upload failed");
                continue;
            }
            portENTER_CRITICAL(&s_lock);
            s_lib_dirty = s_st.freq_hz != freq;
            portEXIT_CRITICAL(&s_lock);
        }

        /* Semantic effects map onto dedicated sharpness-tuned base waves:
         * - TAP uses its own 1.0*F0 wave (#3) rather than sharing TICK (#2)
         * - SUCCESS starts with high-sharpness TICK (#2) and lands on CLICK (#1)
         * - ERROR fires two punchy CLICKs (#1) followed by a damped TAP (#3) */
        bsp_haptic_effect_t base = eff;
        if (eff == BSP_HAPTIC_SUCCESS) base = BSP_HAPTIC_TICK;
        else if (eff == BSP_HAPTIC_DOUBLE) base = BSP_HAPTIC_CLICK;
        else if (eff == BSP_HAPTIC_ERROR) base = BSP_HAPTIC_CLICK;
        else if (eff == BSP_HAPTIC_ALARM) base = BSP_HAPTIC_BUZZ;
        uint8_t play_gain = effect_gain(eff, gain);
        if (!play_gain) continue;
        const bool loop_inf = (base == BSP_HAPTIC_BUZZ);
        const uint32_t click_ms = s_wave_ms[hap_wave_id(BSP_HAPTIC_CLICK) - 1];
        const uint32_t tap_ms   = s_wave_ms[hap_wave_id(BSP_HAPTIC_TAP) - 1];
        const uint32_t dur_ms   = (eff == BSP_HAPTIC_ALARM) ? 160U
                                                            : s_wave_ms[hap_wave_id(base) - 1];

        /* Blank IMU ZUPT calibration during motor vibration (kept active until
         * 60ms of quiet via queue timeout, so rapid wheel ticks never stall!) */
        if (!imu_blanked) {
            bsp_imu_set_vibration_blanking(true);
            imu_blanked = true;
        }

        bool skip_play = false;
        if (!trigger_sram_play(hap_wave_id(base), rail, play_gain, loop_inf, dur_ms)) continue;
        last_pulse_end = xTaskGetTickCount();
        have_pulse = true;
        if (eff == BSP_HAPTIC_TICK) {
            last_tick = last_pulse_end;
            have_tick = true;
        }
        if (eff == BSP_HAPTIC_ALARM && wait_next_beat(95)) {
            /* Soft-firm double-burst tabletop resonance: 160ms @ 48-51% -> 95ms gap -> 240ms @ 51% */
            if (!trigger_sram_play(hap_wave_id(BSP_HAPTIC_BUZZ), rail, 51, true, 240U)) continue;
            last_pulse_end = xTaskGetTickCount();
        } else if (eff == BSP_HAPTIC_DOUBLE && wait_next_beat(115)) {
            /* Distinct double-tap: 92% CLICK -> 115ms clean separation -> 100% CLICK */
            uint8_t accent = scale_gain(gain, 100);
            if (!trigger_sram_play(hap_wave_id(BSP_HAPTIC_CLICK), rail, accent, false, click_ms)) continue;
            last_pulse_end = xTaskGetTickCount();
        } else if (eff == BSP_HAPTIC_SUCCESS && wait_next_beat(62)) {
            /* Apple Watch Success: clear TICK (56%) -> crisp CLICK (92%) */
            uint8_t finish = scale_gain(gain, 92);
            if (!trigger_sram_play(hap_wave_id(BSP_HAPTIC_CLICK), rail, finish, false, click_ms)) continue;
            last_pulse_end = xTaskGetTickCount();
        } else if (eff == BSP_HAPTIC_ERROR) {
            /* Apple Watch Error: crisp 3-beat warning (80% CLICK -> 88% CLICK -> 54% TAP) */
            const uint8_t err_waves[2] = { hap_wave_id(BSP_HAPTIC_CLICK), hap_wave_id(BSP_HAPTIC_TAP) };
            const uint32_t err_durs[2] = { click_ms, tap_ms };
            const unsigned err_weights[2] = { 88, 54 };
            const uint32_t err_gaps[2] = { 48, 56 };
            for (int k = 0; k < 2; k++) {
                if (!wait_next_beat(err_gaps[k])) break;
                uint8_t tail = scale_gain(gain, err_weights[k]);
                if (!tail || !trigger_sram_play(err_waves[k], rail, tail, false, err_durs[k])) {
                    skip_play = true;
                    break;
                }
                last_pulse_end = xTaskGetTickCount();
            }
        }

        if (skip_play) continue;
        portENTER_CRITICAL(&s_lock);
        s_st.play_count++;
        snprintf(s_st.status_msg, sizeof(s_st.status_msg),
                 "Played #%lu (%uHz, INT:%02X)",
                 (unsigned long)s_st.play_count, (unsigned)freq, s_st.last_sysint);
        portEXIT_CRITICAL(&s_lock);
        ESP_LOGI(TAG, "LRA play eff=%d freq=%uHz gain=%u%% rail=%d INT=0x%02X",
                 (int)eff, (unsigned)freq, (unsigned)play_gain, (int)rail, s_st.last_sysint);
    }
}

esp_err_t bsp_haptic_init(void)
{
    if (s_cmd_q) return ESP_OK;

    i2c_master_bus_handle_t bus = bsp_i2c_get_bus();
    ESP_RETURN_ON_FALSE(bus != NULL, ESP_ERR_INVALID_STATE, TAG, "I2C bus not ready");

    /* Wake AW86927 via PI4IOE5V6408 P4 (AW_RSTN = 1).
     * Hardware note: R1 (0R to P4) and R2 (0R to 3.3V) must NOT both be populated. */
    if (bsp_ioexp_is_ready()) {
        ESP_RETURN_ON_ERROR(bsp_ioexp_set_pin(IOEXP_PIN_AW_RSTN, false), TAG, "AW_RSTN");
        vTaskDelay(pdMS_TO_TICKS(2));
        ESP_RETURN_ON_ERROR(bsp_ioexp_set_pin(IOEXP_PIN_AW_RSTN, true), TAG, "AW_RSTN");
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
    ESP_RETURN_ON_ERROR(aw_write(REG_RSTCFG, 0xAA), TAG, "AW reset");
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

    s_st.chip_id = chip_id;
    hap_f0_load_nvs();
    esp_err_t err = aw_hw_configure();
    if (err == ESP_OK) err = aw_upload_waveform_library(s_st.freq_hz);
    if (err != ESP_OK) {
        if (!s_st.fault_locked) aw_lock("AW setup failed");
        ESP_LOGW(TAG, "LRA paused at boot, scheduling recheck");
    } else {
        s_lib_dirty = false;
    }

    s_cmd_q = xQueueCreate(1, sizeof(bsp_haptic_effect_t));
    ESP_RETURN_ON_FALSE(s_cmd_q != NULL, ESP_ERR_NO_MEM, TAG, "haptic queue");

    BaseType_t ok = xTaskCreatePinnedToCore(haptic_worker_task, "haptic_task",
                                            3072, NULL, 6, NULL, 0);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "haptic task");

    if (err != ESP_OK) return ESP_OK; /* Worker stays alive to retest. */
    portENTER_CRITICAL(&s_lock);
    s_st.ready = true;
    snprintf(s_st.status_msg, sizeof(s_st.status_msg), "Ready: %u mOhm", (unsigned)s_st.rl_mohm);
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
    portENTER_CRITICAL(&s_lock);
    bool ready = s_st.ready && !s_st.fault_locked;
    portEXIT_CRITICAL(&s_lock);
    return ready;
}

esp_err_t bsp_haptic_recheck_async(void)
{
    portENTER_CRITICAL(&s_lock);
    bool allowed = s_st.fault_locked && !s_st.checking && !s_f0_busy;
    portEXIT_CRITICAL(&s_lock);
    if (!allowed || !s_cmd_q) return ESP_ERR_INVALID_STATE;
    bsp_haptic_effect_t cmd = HAP_RECHECK;
    return xQueueOverwrite(s_cmd_q, &cmd) == pdPASS ? ESP_OK : ESP_FAIL;
}

esp_err_t bsp_haptic_play_async(bsp_haptic_effect_t effect)
{
    if (!s_st.ready || !s_cmd_q) return ESP_ERR_INVALID_STATE;
    if (s_st.fault_locked) return ESP_ERR_INVALID_STATE;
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
    if (gain_pct < BSP_HAPTIC_GAIN_MIN) gain_pct = BSP_HAPTIC_GAIN_MIN;
    if (gain_pct > BSP_HAPTIC_GAIN_MAX) gain_pct = BSP_HAPTIC_GAIN_MAX;
    portENTER_CRITICAL(&s_lock);
    s_st.gain_pct = gain_pct;
    portEXIT_CRITICAL(&s_lock);
}

void bsp_haptic_set_rail(bsp_haptic_rail_t rail)
{
    if (rail != BSP_HAPTIC_RAIL_6V0 && rail != BSP_HAPTIC_RAIL_6V5) return;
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
