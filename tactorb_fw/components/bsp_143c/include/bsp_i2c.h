#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "driver/i2c_master.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t addrs[16];
    size_t count;
    bool has_cst820;
    bool has_es8311;
    bool has_es7210;
    bool has_ioexp;
    bool has_haptic;
    bool has_imu;
    bool has_nfc;
} bsp_i2c_scan_result_t;

esp_err_t bsp_i2c_init(void);
i2c_master_bus_handle_t bsp_i2c_get_bus(void);
esp_err_t bsp_i2c_scan(bsp_i2c_scan_result_t *out_res);
const char *bsp_i2c_addr_name(uint8_t addr);

#ifdef __cplusplus
}
#endif
