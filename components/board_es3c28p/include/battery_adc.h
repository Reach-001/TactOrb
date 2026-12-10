#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int raw;            /* Averaged 12-bit ADC raw reading (0..4095) */
    int adc_mv;         /* Calibrated voltage at GPIO9 pin (mV) */
    int voltage_mv;     /* Actual BAT+ voltage after 200K/200K 1:1 divider (mV) */
    uint8_t percent;    /* Estimated 3.7V Li-Po state of charge (0..100%) */
    bool calibrated;    /* True if eFuse curve-fitting calibration is active */
} battery_status_t;

/**
 * @brief Initialize BAT_ADC on GPIO9 (ADC1_CH8, 12dB attenuation, curve-fitting calibration).
 */
esp_err_t battery_adc_init(void);

/**
 * @brief Sample BAT_ADC (multi-sample filtered) and compute battery voltage & SOC%.
 */
esp_err_t battery_adc_read(battery_status_t *out);

/**
 * @brief Estimate 1S 3.7V Li-Po SOC% from battery voltage in mV.
 */
uint8_t battery_voltage_to_percent(int voltage_mv);

#ifdef __cplusplus
}
#endif
