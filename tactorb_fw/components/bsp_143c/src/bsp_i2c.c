#include "bsp_i2c.h"
#include "bsp_pins.h"

#include <string.h>
#include "esp_check.h"
#include "esp_log.h"

static const char *TAG = "bsp_i2c";
static i2c_master_bus_handle_t s_i2c_bus = NULL;

esp_err_t bsp_i2c_init(void)
{
    if (s_i2c_bus != NULL) {
        return ESP_OK;
    }

    i2c_master_bus_config_t cfg = {
        .i2c_port = BSP_I2C_PORT,
        .sda_io_num = BSP_I2C_SDA_PIN,
        .scl_io_num = BSP_I2C_SCL_PIN,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&cfg, &s_i2c_bus), TAG, "i2c_new_master_bus failed");
    ESP_LOGI(TAG, "Shared I2C bus initialized (SDA=GPIO%d, SCL=GPIO%d, %d Hz)",
             BSP_I2C_SDA_PIN, BSP_I2C_SCL_PIN, BSP_I2C_FREQ_HZ);
    return ESP_OK;
}

i2c_master_bus_handle_t bsp_i2c_get_bus(void)
{
    if (s_i2c_bus == NULL) {
        if (bsp_i2c_init() != ESP_OK) {
            return NULL;
        }
    }
    return s_i2c_bus;
}

const char *bsp_i2c_addr_name(uint8_t addr)
{
    switch (addr) {
    case BSP_I2C_ADDR_CST820:       return "CST820 (Touch)";
    case BSP_I2C_ADDR_ES8311:       return "ES8311 (Audio DAC)";
    case BSP_I2C_ADDR_PN7160:       return "PN7160 (Active NFC)";
    case BSP_I2C_ADDR_ES7210:       return "ES7210 (Dual-Mic)";
    case BSP_I2C_ADDR_PI4IOE5V6408: return "PI4IOE5V6408 (IO Exp)";
    case BSP_I2C_ADDR_AW86927:      return "AW86927 (LRA Haptic)";
    case BSP_I2C_ADDR_LSM6DSV16X:   return "LSM6DSV16X (6-Axis IMU)";
    default:                        return "Unknown";
    }
}

esp_err_t bsp_i2c_scan(bsp_i2c_scan_result_t *out_res)
{
    ESP_RETURN_ON_ERROR(bsp_i2c_init(), TAG, "I2C init failed");
    bsp_i2c_scan_result_t res = {0};

    ESP_LOGI(TAG, "Scanning shared I2C bus (0x08..0x77)...");
    for (uint8_t addr = 0x08; addr <= 0x77; addr++) {
        if (i2c_master_probe(s_i2c_bus, addr, 25) == ESP_OK &&
            i2c_master_probe(s_i2c_bus, addr, 25) == ESP_OK) {
            ESP_LOGI(TAG, "  Found 0x%02X -> %s", addr, bsp_i2c_addr_name(addr));
            if (res.count < sizeof(res.addrs)) {
                res.addrs[res.count++] = addr;
            }
            if (addr == BSP_I2C_ADDR_CST820)       res.has_cst820 = true;
            if (addr == BSP_I2C_ADDR_ES8311)       res.has_es8311 = true;
            if (addr == BSP_I2C_ADDR_ES7210)       res.has_es7210 = true;
            if (addr == BSP_I2C_ADDR_PI4IOE5V6408) res.has_ioexp  = true;
            if (addr == BSP_I2C_ADDR_AW86927)      res.has_haptic = true;
            if (addr == BSP_I2C_ADDR_LSM6DSV16X)   res.has_imu    = true;
            if (addr == BSP_I2C_ADDR_PN7160)       res.has_nfc    = true;
        }
    }
    ESP_LOGI(TAG, "I2C scan complete: %u device(s) detected", (unsigned)res.count);
    if (out_res) {
        *out_res = res;
    }
    return ESP_OK;
}
