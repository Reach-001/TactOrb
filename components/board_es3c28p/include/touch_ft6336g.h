#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "driver/i2c_master.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool pressed;
    int16_t x; /* 0..239 in Portrait orientation */
    int16_t y; /* 0..319 in Portrait orientation */
} touch_point_t;

/**
 * @brief Initialize I2C0 bus and FT6336G capacitive touch controller.
 *        Gracefully succeeds with touch disabled if FT6336G is absent (ES3N28P).
 */
esp_err_t touch_ft6336g_init(void);

/**
 * @brief Returns true if FT6336G responded on I2C0 (ES3C28P).
 */
bool touch_ft6336g_is_available(void);

/**
 * @brief Read current primary touch point in physical 240x320 coordinates.
 */
esp_err_t touch_ft6336g_read(touch_point_t *out);

/**
 * @brief Access the shared I2C0 bus handle (shared with ES8311 codec & P4 header).
 */
i2c_master_bus_handle_t touch_ft6336g_get_i2c_bus(void);

#ifdef __cplusplus
}
#endif
