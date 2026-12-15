#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BSP_IMU_TYPE_NONE = 0,
    BSP_IMU_TYPE_LSM6DSV16X,
    BSP_IMU_TYPE_QMI8658,
    BSP_IMU_TYPE_LSM6DS_GENERIC,
    BSP_IMU_TYPE_UNKNOWN,
} bsp_imu_type_t;

typedef struct {
    bool ready;
    bool calibrated;
    bool calibrating;
    bsp_imu_type_t type;
    uint8_t i2c_addr;
    uint8_t who_am_i;
    const char *chip_name;

    /* Screen-aligned, calibrated accelerometer in g (+ax=right, +ay=down, +az=face-up) */
    float ax, ay, az;
    /* Screen-aligned, bias-removed gyroscope in deg/s (dps) */
    float gx, gy, gz;
    /* Filtered attitude angles in deg */
    float pitch, roll;
    /* Total acceleration magnitude in g */
    float g_norm;
    bool face_down;
    bool shaking;
    bool stationary;
    uint32_t sample_count;
    uint32_t double_tap_seq; /* Monotonic counter incremented on Z-axis back double-tap */
    uint8_t last_tap_src;    /* Raw LSM6DSV16X TAP_SRC (0x46) for tuning/diagnostics */
} bsp_imu_data_t;

esp_err_t bsp_imu_init(void);
void bsp_imu_set_polling(bool enable);
void bsp_imu_start_calibrate(void);
void bsp_imu_set_vibration_blanking(bool active);
void bsp_imu_get_data(bsp_imu_data_t *out);
bool bsp_imu_is_ready(void);

#ifdef __cplusplus
}
#endif
