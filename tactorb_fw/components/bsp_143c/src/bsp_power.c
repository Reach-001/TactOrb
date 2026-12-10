#include "bsp_power.h"
#include "bsp_pins.h"

#include "driver/gpio.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "bsp_power";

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
    const int samples = 8;
    for (int i = 0; i < samples; i++) {
        int raw = 0;
        if (adc_oneshot_read(s_adc_handle, BAT_ADC_CHANNEL, &raw) == ESP_OK) {
            sum += raw;
        }
    }
    int avg_raw = sum / samples;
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
