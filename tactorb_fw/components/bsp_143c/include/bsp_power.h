#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int voltage_mv;
    uint8_t percent;
    bool charging;
} bsp_battery_info_t;

esp_err_t bsp_power_init(void);
esp_err_t bsp_power_read_battery(bsp_battery_info_t *out);
void bsp_power_set_led(bool on);
bool bsp_power_get_led(void);
bool bsp_power_boot_is_pressed(void);
uint32_t bsp_power_boot_get_press_count(void);

#ifdef __cplusplus
}
#endif
