#pragma once

#include "driver/gpio.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * ES3C28P / ES3N28P (2.8" IPS ESP32-S3R8 + ILI9341V + FT6336G) Hardware Pins
 * Verified against 2.8inch_ESP32-S3显示模块硬件原理图.pdf & 产品规格书 V1.0
 * ============================================================================ */

/* Physical LCD Panel (QD2833 / ILI9341V) */
#define BOARD_LCD_PHY_W             240
#define BOARD_LCD_PHY_H             320
#define BOARD_LCD_ACTIVE_W_MM       43.20f
#define BOARD_LCD_ACTIVE_H_MM       57.60f
#define BOARD_LCD_PIXEL_PITCH_MM    0.18f   /* 43.20 / 240 = 0.18 mm/px */

#define BOARD_LCD_SPI_HOST          SPI2_HOST
#define BOARD_LCD_SPI_CLOCK_HZ      (40 * 1000 * 1000)

#define BOARD_PIN_LCD_CS            GPIO_NUM_10
#define BOARD_PIN_LCD_MOSI          GPIO_NUM_11
#define BOARD_PIN_LCD_SCK           GPIO_NUM_12
#define BOARD_PIN_LCD_MISO          GPIO_NUM_13
#define BOARD_PIN_LCD_DC            GPIO_NUM_46   /* LCD_RS: High=Data, Low=Cmd */
#define BOARD_PIN_LCD_BL            GPIO_NUM_45   /* High=ON (PWM capable) */
/* Note: LCD_RST is tied to ESP32-S3 CHIP_PU on ES3C28P/ES3N28P */

/* Capacitive Touch (FT6336G) + Shared I2C0 Bus (Touch + ES8311 + P4 Header) */
#define BOARD_I2C_PORT              I2C_NUM_0
#define BOARD_I2C_FREQ_HZ           (400 * 1000)
#define BOARD_PIN_I2C_SCL           GPIO_NUM_15
#define BOARD_PIN_I2C_SDA           GPIO_NUM_16
#define BOARD_PIN_CTP_INT           GPIO_NUM_17   /* Active LOW */
#define BOARD_PIN_CTP_RST           GPIO_NUM_18   /* Active LOW */
#define BOARD_FT6336G_I2C_ADDR      0x38

/* User Button (BOOT) */
#define BOARD_PIN_BOOT_BTN          GPIO_NUM_0    /* Active LOW, 10k pull-up */

/* Audio Subsystem (ES8311 Codec + FM8002E/SC8002B Power Amplifier) */
#define BOARD_PIN_AUDIO_PA_EN       GPIO_NUM_1    /* FM8002E SHUTDOWN: LOW=ON, HIGH=OFF */
#define BOARD_PIN_I2S_MCLK          GPIO_NUM_4    /* ES8311 MCLK */
#define BOARD_PIN_I2S_BCLK          GPIO_NUM_5    /* ES8311 SCLK */
#define BOARD_PIN_I2S_DIN           GPIO_NUM_6    /* ESP32 RX <- ES8311 ASDOUT */
#define BOARD_PIN_I2S_WS            GPIO_NUM_7    /* ES8311 LRCK */
#define BOARD_PIN_I2S_DOUT          GPIO_NUM_8    /* ESP32 TX -> ES8311 DSDIN */
#define BOARD_ES8311_I2C_ADDR       0x18

/* Other Onboard Peripherals (for reference / future expansion) */
#define BOARD_PIN_RGB_LED           GPIO_NUM_42   /* WS2812B */
#define BOARD_PIN_BAT_ADC           GPIO_NUM_9    /* 1:1 divider (Vbat = 2 * Vadc) */

#ifdef __cplusplus
}
#endif
