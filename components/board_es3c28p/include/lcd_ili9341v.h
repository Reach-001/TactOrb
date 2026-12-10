#pragma once

#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize the 2.8" ILI9341V IPS display (240x320 portrait) and PWM backlight.
 *        Screen is cleared to black before enabling backlight.
 */
esp_err_t lcd_ili9341v_init(void);

/**
 * @brief Set backlight brightness (0..100%).
 */
esp_err_t lcd_ili9341v_set_backlight(uint8_t percent);

/**
 * @brief Draw a rectangle of pre-swapped big-endian RGB565 pixels (DMA-capable buffer preferred).
 *        Coordinates are inclusive: x1..x2 in [0..239], y1..y2 in [0..319].
 */
esp_err_t lcd_ili9341v_draw_bitmap_be(int x1, int y1, int x2, int y2, const uint16_t *be_pixels);

/**
 * @brief Fill a physical rectangle with a native little-endian RGB565 color.
 */
esp_err_t lcd_ili9341v_fill_rect(int x1, int y1, int x2, int y2, uint16_t rgb565);

/**
 * @brief Clear entire 240x320 physical screen with a native RGB565 color.
 */
esp_err_t lcd_ili9341v_fill_screen(uint16_t rgb565);

/**
 * @brief Draw compact 5x7 ASCII text directly to physical LCD (useful for debug margin overlay).
 */
void lcd_ili9341v_draw_text_5x7(int x, int y, const char *text, uint16_t fg_rgb565, uint16_t bg_rgb565);

#ifdef __cplusplus
}
#endif
