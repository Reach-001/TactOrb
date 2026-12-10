#pragma once

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/spi_master.h"
#include "driver/i2s_std.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Waveshare ESP32-S3-Touch-AMOLED-1.43C Verified Hardware Pin Map
 * ========================================================================== */

/* Shared I2C Bus (Onboard: CST820/ES8311/ES7210 + Future Expansion Board) */
#define BSP_I2C_PORT                I2C_NUM_0
#define BSP_I2C_SDA_PIN             GPIO_NUM_47
#define BSP_I2C_SCL_PIN             GPIO_NUM_48
#define BSP_I2C_FREQ_HZ             400000

/* 7-bit I2C Addresses (Zero-Conflict Full System Map) */
#define BSP_I2C_ADDR_CST820         0x15  /* Onboard Touch */
#define BSP_I2C_ADDR_ES8311         0x18  /* Onboard Audio DAC */
#define BSP_I2C_ADDR_PN7160         0x28  /* Expansion Active NFC */
#define BSP_I2C_ADDR_ES7210         0x40  /* Onboard Dual-Mic ADC */
#define BSP_I2C_ADDR_PI4IOE5V6408   0x44  /* Expansion IO Expander */
#define BSP_I2C_ADDR_AW86927        0x5A  /* Expansion LRA Driver */
#define BSP_I2C_ADDR_LSM6DSV16X     0x6A  /* Expansion 6-Axis IMU + Qvar */

/* CO5300 1.43" 466x466 Circular AMOLED (QSPI @ 80MHz) */
#define BSP_LCD_H_RES               466
#define BSP_LCD_V_RES               466
#define BSP_LCD_X_GAP               8
#define BSP_LCD_Y_GAP               0
#define BSP_LCD_SPI_HOST            SPI2_HOST
#define BSP_LCD_SPI_CLK_HZ          (80 * 1000 * 1000)
#define BSP_LCD_SCLK_PIN            GPIO_NUM_14
#define BSP_LCD_D0_PIN              GPIO_NUM_9
#define BSP_LCD_D1_PIN              GPIO_NUM_10
#define BSP_LCD_D2_PIN              GPIO_NUM_11
#define BSP_LCD_D3_PIN              GPIO_NUM_12
#define BSP_LCD_CS_PIN              GPIO_NUM_15
#define BSP_LCD_RST_PIN             GPIO_NUM_13
#define BSP_LCD_TE_PIN              GPIO_NUM_8

/* CST820 Capacitive Touch */
#define BSP_TOUCH_RST_PIN           GPIO_NUM_16
#define BSP_TOUCH_INT_PIN           GPIO_NUM_17

/* Audio Subsystem: ES8311 (Speaker DAC) + ES7210 (Dual-Mic ADC) + NS4150 PA */
#define BSP_I2S_PORT                I2S_NUM_0
#define BSP_I2S_MCLK_PIN            GPIO_NUM_38
#define BSP_I2S_BCLK_PIN            GPIO_NUM_39
#define BSP_I2S_LRCLK_PIN           GPIO_NUM_40
#define BSP_I2S_DOUT_PIN            GPIO_NUM_41
#define BSP_I2S_DIN_PIN             GPIO_NUM_42
#define BSP_AUDIO_PA_PIN            GPIO_NUM_46
#define BSP_AUDIO_LDO_EN_PIN        GPIO_NUM_18

/* Power, Battery, LED & Button */
#define BSP_BAT_ADC_PIN             GPIO_NUM_4   /* ADC1_CHANNEL_3, 1/2 divider */
#define BSP_USER_LED_PIN            GPIO_NUM_5
#define BSP_ETA6098_STAT_PIN        GPIO_NUM_7   /* Active-low: 0=Charging */
#define BSP_BOOT_BTN_PIN            GPIO_NUM_0   /* Active-low */

#ifdef __cplusplus
}
#endif
