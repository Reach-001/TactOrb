#include "bsp_power.h"
#include "bsp_pins.h"

#include <string.h>
#include "driver/gpio.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"

static const char *TAG = "bsp_power";

#define PWR_DIAG_NVS_NS     "pwr_diag"
#define PWR_DIAG_NVS_KEY    "hist_v1"
#define PWR_DIAG_MAGIC      0x50574431U /* "PWD1" */

typedef struct {
    uint32_t magic;
    bsp_power_boot_diag_t diag;
} pwr_diag_blob_t;

#define BAT_ADC_UNIT        ADC_UNIT_1
#define BAT_ADC_CHANNEL     ADC_CHANNEL_3 /* GPIO4 on ESP32-S3 */
#define BAT_ADC_ATTEN       ADC_ATTEN_DB_12

static adc_oneshot_unit_handle_t s_adc_handle = NULL;
static adc_cali_handle_t s_cali_handle = NULL;
static bool s_cali_ok = false;
static bool s_led_on = false;
static volatile uint32_t s_boot_press_cnt = 0;
static volatile int64_t s_last_boot_isr_us = 0;

static void IRAM_ATTR boot_btn_isr(void *arg)
{
    (void)arg;
    int64_t now = esp_timer_get_time();
    if (now - s_last_boot_isr_us > 180000LL) { /* 180ms debounce */
        s_last_boot_isr_us = now;
        s_boot_press_cnt++;
    }
}

static uint8_t lipo_mv_to_percent(int mv)
{
    static const struct { int mv; uint8_t pct; } lut[] = {
        { 4200, 100 }, { 4120, 95 }, { 4050, 88 }, { 3980, 78 },
        { 3900, 66 },  { 3820, 52 }, { 3750, 36 }, { 3680, 20 },
        { 3580, 8 },   { 3450, 2 },  { 3300, 0 },
    };
    if (mv >= lut[0].mv) return 100;
    const size_t n = sizeof(lut) / sizeof(lut[0]);
    if (mv <= lut[n - 1].mv) return 0;
    for (size_t i = 0; i < n - 1; i++) {
        if (mv >= lut[i + 1].mv) {
            int span_mv = lut[i].mv - lut[i + 1].mv;
            int span_pct = lut[i].pct - lut[i + 1].pct;
            return (uint8_t)(lut[i + 1].pct + ((mv - lut[i + 1].mv) * span_pct) / span_mv);
        }
    }
    return 0;
}

esp_err_t bsp_power_init(void)
{
    /* 1. Battery ADC (GPIO4) */
    adc_oneshot_unit_init_cfg_t unit_cfg = { .unit_id = BAT_ADC_UNIT };
    ESP_RETURN_ON_ERROR(adc_oneshot_new_unit(&unit_cfg, &s_adc_handle), TAG, "ADC unit init");

    adc_oneshot_chan_cfg_t chan_cfg = {
        .atten = BAT_ADC_ATTEN,
        .bitwidth = ADC_BITWIDTH_12,
    };
    ESP_RETURN_ON_ERROR(adc_oneshot_config_channel(s_adc_handle, BAT_ADC_CHANNEL, &chan_cfg),
                        TAG, "ADC channel config");

    adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id = BAT_ADC_UNIT,
        .chan = BAT_ADC_CHANNEL,
        .atten = BAT_ADC_ATTEN,
        .bitwidth = ADC_BITWIDTH_12,
    };
    if (adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_cali_handle) == ESP_OK) {
        s_cali_ok = true;
    }

    /* 2. ETA6098 Charging Status (GPIO7, active-low) */
    gpio_config_t chrg_cfg = {
        .pin_bit_mask = 1ULL << BSP_ETA6098_STAT_PIN,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&chrg_cfg), TAG, "CHRG GPIO config");

    /* 3. Programmable User LED (GPIO5, schematic: VCC3V3 -> LED1 -> 10K -> GP5, active-low!) */
    gpio_config_t led_cfg = {
        .pin_bit_mask = 1ULL << BSP_USER_LED_PIN,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&led_cfg), TAG, "LED GPIO config");
    gpio_set_level(BSP_USER_LED_PIN, 1); /* Active-low: 1 = OFF */

    /* 4. BOOT Button (GPIO0, active-low falling edge ISR) */
    gpio_config_t btn_cfg = {
        .pin_bit_mask = 1ULL << BSP_BOOT_BTN_PIN,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_NEGEDGE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&btn_cfg), TAG, "BOOT GPIO config");

    ESP_RETURN_ON_ERROR(gpio_isr_handler_add(BSP_BOOT_BTN_PIN, boot_btn_isr, NULL),
                        TAG, "BOOT ISR add");

    ESP_LOGI(TAG, "Power/ADC/LED/BOOT initialized (ADC=GPIO%d, CHRG=GPIO%d, LED=GPIO%d, BOOT=GPIO%d)",
             BSP_BAT_ADC_PIN, BSP_ETA6098_STAT_PIN, BSP_USER_LED_PIN, BSP_BOOT_BTN_PIN);
    return ESP_OK;
}

esp_err_t bsp_power_read_battery(bsp_battery_info_t *out)
{
    if (!out || !s_adc_handle) return ESP_ERR_INVALID_ARG;

    int sum = 0;
    int valid = 0;
    const int samples = 8;
    for (int i = 0; i < samples; i++) {
        int raw = 0;
        if (adc_oneshot_read(s_adc_handle, BAT_ADC_CHANNEL, &raw) == ESP_OK) {
            sum += raw;
            valid++;
        }
    }
    if (valid == 0) return ESP_FAIL;
    int avg_raw = sum / valid;
    int adc_mv = 0;
    if (s_cali_ok) {
        adc_cali_raw_to_voltage(s_cali_handle, avg_raw, &adc_mv);
    } else {
        adc_mv = (avg_raw * 3100) / 4095;
    }

    out->voltage_mv = adc_mv * 2;
    out->percent = lipo_mv_to_percent(out->voltage_mv);
    out->charging = (gpio_get_level(BSP_ETA6098_STAT_PIN) == 0);
    return ESP_OK;
}

const char *bsp_power_reset_reason_str(esp_reset_reason_t reason)
{
    switch (reason) {
        case ESP_RST_POWERON:   return "POWERON";
        case ESP_RST_EXT:       return "EXT";
        case ESP_RST_SW:        return "SW";
        case ESP_RST_PANIC:     return "PANIC";
        case ESP_RST_INT_WDT:   return "INT_WDT";
        case ESP_RST_TASK_WDT:  return "TASK_WDT";
        case ESP_RST_WDT:       return "WDT";
        case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
        case ESP_RST_BROWNOUT:  return "BROWNOUT";
        case ESP_RST_SDIO:      return "SDIO";
        case ESP_RST_USB:       return "USB_JTAG";
        case ESP_RST_JTAG:      return "JTAG";
        case ESP_RST_PWR_GLITCH:return "PWR_GLITCH";
        default:                return "UNKNOWN";
    }
}

static const char *diag_flags_str(uint8_t flags)
{
    bool tc = (flags & BSP_POWER_DIAG_FLAG_TYPEC_CHG) != 0;
    bool mg = (flags & BSP_POWER_DIAG_FLAG_MAG_CHG) != 0;
    bool gr = (flags & BSP_POWER_DIAG_FLAG_LOWBAT_GRD) != 0;
    if (tc && mg) return gr ? "TypeC+Mag+Guard" : "TypeC+Mag";
    if (tc)       return gr ? "TypeC+Guard"     : "TypeC";
    if (mg)       return gr ? "Mag+Guard"       : "Mag";
    return gr ? "Bat+Guard" : "Bat";
}

esp_err_t bsp_power_record_boot_diag(int voltage_mv, bool typec_chg, bool mag_chg,
                                     bool low_bat_guard, bsp_power_boot_diag_t *out)
{
    esp_reset_reason_t reason = esp_reset_reason();
    pwr_diag_blob_t blob = {0};

    nvs_handle_t h;
    bool nvs_ok = (nvs_open(PWR_DIAG_NVS_NS, NVS_READWRITE, &h) == ESP_OK);
    if (nvs_ok) {
        size_t sz = sizeof(blob);
        if (nvs_get_blob(h, PWR_DIAG_NVS_KEY, &blob, &sz) != ESP_OK ||
            sz != sizeof(blob) || blob.magic != PWR_DIAG_MAGIC) {
            memset(&blob, 0, sizeof(blob));
            blob.magic = PWR_DIAG_MAGIC;
        }
    } else {
        blob.magic = PWR_DIAG_MAGIC;
    }

    bsp_power_boot_diag_t *d = &blob.diag;
    d->boot_count++;
    if (reason == ESP_RST_BROWNOUT || reason == ESP_RST_PWR_GLITCH) {
        d->brownout_count++;
    } else if (reason == ESP_RST_POWERON) {
        d->poweron_count++;
    } else if (reason == ESP_RST_PANIC || reason == ESP_RST_INT_WDT ||
               reason == ESP_RST_TASK_WDT || reason == ESP_RST_WDT) {
        d->panic_wdt_count++;
    }

    /* Shift history right and record current boot at index 0 */
    uint8_t keep = (d->hist_count < BSP_POWER_DIAG_HIST_MAX)
                   ? d->hist_count : (BSP_POWER_DIAG_HIST_MAX - 1);
    for (int i = (int)keep; i > 0; i--) {
        d->hist[i] = d->hist[i - 1];
    }
    if (d->hist_count < BSP_POWER_DIAG_HIST_MAX) {
        d->hist_count++;
    }

    uint8_t flags = 0;
    if (typec_chg)     flags |= BSP_POWER_DIAG_FLAG_TYPEC_CHG;
    if (mag_chg)       flags |= BSP_POWER_DIAG_FLAG_MAG_CHG;
    if (low_bat_guard) flags |= BSP_POWER_DIAG_FLAG_LOWBAT_GRD;

    d->hist[0].boot_seq     = d->boot_count;
    d->hist[0].voltage_mv   = (voltage_mv > 0 && voltage_mv < 65535) ? (uint16_t)voltage_mv : 0;
    d->hist[0].reset_reason = (uint8_t)reason;
    d->hist[0].flags        = flags;

    /* Avoid unnecessary Flash writes if we are repeatedly waking from deep sleep at low bat */
    if (nvs_ok) {
        if (reason != ESP_RST_DEEPSLEEP || !low_bat_guard) {
            if (nvs_set_blob(h, PWR_DIAG_NVS_KEY, &blob, sizeof(blob)) == ESP_OK) {
                nvs_commit(h);
            }
        }
        nvs_close(h);
    }

    ESP_LOGI(TAG, "Boot #%lu: rst=%s(%d) VBAT=%dmV [%s] | totals: brownout=%lu poweron=%lu panic/wdt=%lu",
             (unsigned long)d->boot_count, bsp_power_reset_reason_str(reason), (int)reason,
             voltage_mv, diag_flags_str(flags),
             (unsigned long)d->brownout_count, (unsigned long)d->poweron_count,
             (unsigned long)d->panic_wdt_count);
    for (uint8_t i = 1; i < d->hist_count; i++) {
        const bsp_power_boot_entry_t *e = &d->hist[i];
        ESP_LOGI(TAG, "  prev[-%u]: #%lu rst=%s(%u) VBAT=%umV [%s]",
                 (unsigned)i, (unsigned long)e->boot_seq,
                 bsp_power_reset_reason_str((esp_reset_reason_t)e->reset_reason),
                 (unsigned)e->reset_reason, (unsigned)e->voltage_mv,
                 diag_flags_str(e->flags));
    }

    if (out) {
        *out = *d;
    }
    return ESP_OK;
}

void bsp_power_set_led(bool on)
{
    s_led_on = on;
    gpio_set_level(BSP_USER_LED_PIN, on ? 0 : 1); /* Active-low LED1 */
}

bool bsp_power_get_led(void)
{
    return s_led_on;
}

bool bsp_power_boot_is_pressed(void)
{
    return gpio_get_level(BSP_BOOT_BTN_PIN) == 0;
}

uint32_t bsp_power_boot_get_press_count(void)
{
    return s_boot_press_cnt;
}
