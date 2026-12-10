#include "battery_adc.h"
#include "board_pins.h"

#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_log.h"

static const char *TAG = "battery_adc";

/* Hardware voltage divider: R14 = 200K, R15 = 200K => Vbat = Vadc * 2 */
#define BAT_DIVIDER_RATIO       2
#define BAT_ADC_ATTEN           ADC_ATTEN_DB_12
#define BAT_ADC_BITWIDTH        ADC_BITWIDTH_12
#define BAT_SAMPLE_COUNT        16

static adc_oneshot_unit_handle_t s_adc_handle = NULL;
static adc_cali_handle_t s_cali_handle = NULL;
static adc_unit_t s_adc_unit = ADC_UNIT_1;
static adc_channel_t s_adc_chan = ADC_CHANNEL_8;
static bool s_calibrated = false;

/* Piecewise-linear 1S 3.7V Li-Po open-circuit discharge table (mV -> %) */
typedef struct {
    int mv;
    uint8_t pct;
} lipo_point_t;

static const lipo_point_t s_lipo_curve[] = {
    {4200, 100},
    {4120,  92},
    {4050,  84},
    {3960,  73},
    {3870,  60},
    {3800,  47},
    {3750,  34},
    {3700,  22},
    {3620,  12},
    {3500,   5},
    {3300,   0},
};

uint8_t battery_voltage_to_percent(int voltage_mv)
{
    const size_t n = sizeof(s_lipo_curve) / sizeof(s_lipo_curve[0]);
    if (voltage_mv >= s_lipo_curve[0].mv) {
        return 100;
    }
    if (voltage_mv <= s_lipo_curve[n - 1].mv) {
        return 0;
    }
    for (size_t i = 0; i < n - 1; i++) {
        int hi_mv = s_lipo_curve[i].mv;
        int lo_mv = s_lipo_curve[i + 1].mv;
        if (voltage_mv >= lo_mv) {
            int hi_p = s_lipo_curve[i].pct;
            int lo_p = s_lipo_curve[i + 1].pct;
            return (uint8_t)(lo_p + ((voltage_mv - lo_mv) * (hi_p - lo_p)) / (hi_mv - lo_mv));
        }
    }
    return 0;
}

esp_err_t battery_adc_init(void)
{
    if (s_adc_handle) {
        return ESP_OK;
    }

    esp_err_t err = adc_oneshot_io_to_channel(BOARD_PIN_BAT_ADC, &s_adc_unit, &s_adc_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GPIO%d is not a valid ADC pin: %s", BOARD_PIN_BAT_ADC, esp_err_to_name(err));
        return err;
    }

    adc_oneshot_unit_init_cfg_t unit_cfg = {
        .unit_id = s_adc_unit,
    };
    err = adc_oneshot_new_unit(&unit_cfg, &s_adc_handle);
    if (err != ESP_OK) {
        return err;
    }

    adc_oneshot_chan_cfg_t chan_cfg = {
        .atten = BAT_ADC_ATTEN,
        .bitwidth = BAT_ADC_BITWIDTH,
    };
    err = adc_oneshot_config_channel(s_adc_handle, s_adc_chan, &chan_cfg);
    if (err != ESP_OK) {
        return err;
    }

    s_calibrated = false;
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id = s_adc_unit,
        .chan = s_adc_chan,
        .atten = BAT_ADC_ATTEN,
        .bitwidth = BAT_ADC_BITWIDTH,
    };
    if (adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_cali_handle) == ESP_OK) {
        s_calibrated = true;
    }
#endif

    ESP_LOGI(TAG, "BAT_ADC initialized on GPIO%d (ADC%d_CH%d, curve-fitting=%s)",
             BOARD_PIN_BAT_ADC, (int)s_adc_unit + 1, (int)s_adc_chan,
             s_calibrated ? "yes" : "fallback");
    return ESP_OK;
}

esp_err_t battery_adc_read(battery_status_t *out)
{
    if (!out || !s_adc_handle) {
        return ESP_ERR_INVALID_STATE;
    }

    int sum = 0;
    int min_v = 4096;
    int max_v = -1;
    int valid = 0;

    for (int i = 0; i < BAT_SAMPLE_COUNT; i++) {
        int raw = 0;
        if (adc_oneshot_read(s_adc_handle, s_adc_chan, &raw) == ESP_OK) {
            sum += raw;
            if (raw < min_v) min_v = raw;
            if (raw > max_v) max_v = raw;
            valid++;
        }
    }

    if (valid == 0) {
        return ESP_FAIL;
    }

    /* Trimmed mean (drop single min & max outlier when enough samples exist) */
    int avg_raw = (valid > 4) ? ((sum - min_v - max_v) / (valid - 2)) : (sum / valid);

    int adc_mv = 0;
    if (s_calibrated && s_cali_handle &&
        adc_cali_raw_to_voltage(s_cali_handle, avg_raw, &adc_mv) == ESP_OK) {
        out->calibrated = true;
    } else {
        /* Approximate fallback for 12dB attenuation (~3100mV full scale on ESP32-S3) */
        adc_mv = (avg_raw * 3100) / 4095;
        out->calibrated = false;
    }

    out->raw = avg_raw;
    out->adc_mv = adc_mv;
    out->voltage_mv = adc_mv * BAT_DIVIDER_RATIO;
    out->percent = battery_voltage_to_percent(out->voltage_mv);
    return ESP_OK;
}
