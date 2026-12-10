#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* PI4IOE5V6408 Pin Assignments on TactOrb Expansion Board
 * Standard PE42421 Table 4 polarity (both U11 & U10): CTRL=0 -> RF1, CTRL=1 -> RF2 */
#define IOEXP_PIN_RF_SW1        0   /* Output: U11 CTRL (0=RF1 Passive CUID, 1=RF2 PN7160 Active) */
#define IOEXP_PIN_RF_SW2        1   /* Output: U10 CTRL (0=RF1 PAD_CUID1_A, 1=RF2 PAD_CUID2_A) */
#define IOEXP_PIN_NFC_VEN       2   /* Output: PN7160 VEN (0=Reset/Off, 1=On) */
#define IOEXP_PIN_IMU_INT1      3   /* Input:  LSM6DSV16X INT1 */
#define IOEXP_PIN_AW_RSTN       4   /* Output: AW86927 RSTN (0=Shutdown, 1=On) */
#define IOEXP_PIN_KEY_SIDE      5   /* Input (PU): Side blind-op button (0=Pressed) */
#define IOEXP_PIN_HALL_INT      6   /* Input (PU): Magnetic dock Hall switch (0=Docked) */
#define IOEXP_PIN_MAG_CHRG      7   /* Input (PU): TP4054 CHRG# (0=Charging) */

typedef struct {
    bool ready;
    uint8_t i2c_addr;
    uint8_t dev_id;
    uint8_t out_reg;
    uint8_t in_reg;
    bool key_side_pressed;
    bool hall_docked;
    bool mag_charging;
} bsp_ioexp_status_t;

esp_err_t bsp_ioexp_init(void);
bool bsp_ioexp_is_ready(void);
esp_err_t bsp_ioexp_set_pin(uint8_t pin, bool high);
esp_err_t bsp_ioexp_set_mask(uint8_t mask, uint8_t value);
esp_err_t bsp_ioexp_read_status(bsp_ioexp_status_t *out);

#ifdef __cplusplus
}
#endif
