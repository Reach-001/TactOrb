#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_system.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int voltage_mv;
    uint8_t percent;
    bool charging;
} bsp_battery_info_t;

#define BSP_POWER_DIAG_HIST_MAX 4

#define BSP_POWER_DIAG_FLAG_TYPEC_CHG   (1U << 0)
#define BSP_POWER_DIAG_FLAG_MAG_CHG     (1U << 1)
#define BSP_POWER_DIAG_FLAG_LOWBAT_GRD  (1U << 2)

typedef struct {
    uint32_t boot_seq;
    uint16_t voltage_mv;
    uint8_t reset_reason; /* esp_reset_reason_t */
    uint8_t flags;        /* BSP_POWER_DIAG_FLAG_* */
} bsp_power_boot_entry_t;

typedef struct {
    uint32_t boot_count;
    uint32_t brownout_count;
    uint32_t poweron_count;
    uint32_t panic_wdt_count;
    uint8_t hist_count;
    bsp_power_boot_entry_t hist[BSP_POWER_DIAG_HIST_MAX]; /* [0] = current boot, [1..] = previous */
} bsp_power_boot_diag_t;

esp_err_t bsp_power_init(void);
esp_err_t bsp_power_read_battery(bsp_battery_info_t *out);
const char *bsp_power_reset_reason_str(esp_reset_reason_t reason);
esp_err_t bsp_power_record_boot_diag(int voltage_mv, bool typec_chg, bool mag_chg,
                                     bool low_bat_guard, bsp_power_boot_diag_t *out);
void bsp_power_set_led(bool on);
bool bsp_power_get_led(void);
bool bsp_power_boot_is_pressed(void);
uint32_t bsp_power_boot_get_press_count(void);

#ifdef __cplusplus
}
#endif
