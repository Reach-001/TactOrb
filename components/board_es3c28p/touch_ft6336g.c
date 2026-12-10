#include "touch_ft6336g.h"
#include "board_pins.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_log.h"

static const char *TAG = "touch_ft6336g";

#define FT6336G_REG_TD_STATUS   0x02
#define FT6336G_REG_CHIP_ID     0xA3
#define FT6336G_REG_FIRMWARE_ID 0xA6

static i2c_master_bus_handle_t s_i2c_bus = NULL;
static i2c_master_dev_handle_t s_touch_dev = NULL;
static bool s_available = false;

esp_err_t touch_ft6336g_init(void)
{
    esp_err_t err;

    /* Reset FT6336G via GPIO18 */
    gpio_config_t rst_cfg = {
        .pin_bit_mask = (1ULL << BOARD_PIN_CTP_RST),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    err = gpio_config(&rst_cfg);
    if (err != ESP_OK) return err;

    gpio_set_level(BOARD_PIN_CTP_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(15));
    gpio_set_level(BOARD_PIN_CTP_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(200));

    /* Configure INT pin as input */
    gpio_config_t int_cfg = {
        .pin_bit_mask = (1ULL << BOARD_PIN_CTP_INT),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    err = gpio_config(&int_cfg);
    if (err != ESP_OK) return err;

    /* Initialize I2C0 master bus (ESP-IDF v6.0 new I2C driver) */
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = BOARD_I2C_PORT,
        .sda_io_num = BOARD_PIN_I2C_SDA,
        .scl_io_num = BOARD_PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    err = i2c_new_master_bus(&bus_cfg, &s_i2c_bus);
    if (err != ESP_OK) return err;

    /* Probe FT6336G at 0x38 */
    if (i2c_master_probe(s_i2c_bus, BOARD_FT6336G_I2C_ADDR, 100) != ESP_OK) {
        ESP_LOGW(TAG, "FT6336G not detected at 0x%02X (running in non-touch ES3N28P mode)",
                 BOARD_FT6336G_I2C_ADDR);
        s_available = false;
        return ESP_OK;
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = BOARD_FT6336G_I2C_ADDR,
        .scl_speed_hz = BOARD_I2C_FREQ_HZ,
    };
    err = i2c_master_bus_add_device(s_i2c_bus, &dev_cfg, &s_touch_dev);
    if (err != ESP_OK) return err;

    uint8_t reg = FT6336G_REG_CHIP_ID;
    uint8_t chip_id = 0, fw_id = 0;
    i2c_master_transmit_receive(s_touch_dev, &reg, 1, &chip_id, 1, 50);
    reg = FT6336G_REG_FIRMWARE_ID;
    i2c_master_transmit_receive(s_touch_dev, &reg, 1, &fw_id, 1, 50);

    s_available = true;
    ESP_LOGI(TAG, "FT6336G initialized (Chip ID=0x%02X, FW=0x%02X)", chip_id, fw_id);
    return ESP_OK;
}

bool touch_ft6336g_is_available(void)
{
    return s_available;
}

esp_err_t touch_ft6336g_read(touch_point_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    out->pressed = false;

    if (!s_available || !s_touch_dev) {
        return ESP_OK;
    }

    uint8_t reg = FT6336G_REG_TD_STATUS;
    uint8_t buf[5] = {0};
    esp_err_t err = i2c_master_transmit_receive(s_touch_dev, &reg, 1, buf, sizeof(buf), 50);
    if (err != ESP_OK) {
        return err;
    }

    uint8_t touches = buf[0] & 0x0F;
    if (touches == 0 || touches > 2) {
        return ESP_OK;
    }

    int16_t raw_x = (int16_t)(((buf[1] & 0x0F) << 8) | buf[2]);
    int16_t raw_y = (int16_t)(((buf[3] & 0x0F) << 8) | buf[4]);

    if (raw_x < 0) raw_x = 0;
    if (raw_x >= BOARD_LCD_PHY_W) raw_x = BOARD_LCD_PHY_W - 1;
    if (raw_y < 0) raw_y = 0;
    if (raw_y >= BOARD_LCD_PHY_H) raw_y = BOARD_LCD_PHY_H - 1;

    out->pressed = true;
    out->x = raw_x;
    out->y = raw_y;
    return ESP_OK;
}

i2c_master_bus_handle_t touch_ft6336g_get_i2c_bus(void)
{
    return s_i2c_bus;
}
