#include "bsp_ioexp.h"
#include "bsp_i2c.h"
#include "bsp_pins.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_check.h"
#include "esp_log.h"

static const char *TAG = "bsp_ioexp";

/* PI4IOE5V6408 Register Map */
#define REG_DEV_ID_CTRL         0x01
#define REG_IO_DIR              0x03  /* 1=Output, 0=Input */
#define REG_OUT_STATE           0x05  /* Output level */
#define REG_OUT_HIZ             0x07  /* 0=Drive push-pull, 1=High-Z */
#define REG_IN_DEFAULT          0x09
#define REG_PULL_EN             0x0B  /* 1=Enable internal pull */
#define REG_PULL_SEL            0x0D  /* 1=Pull-up, 0=Pull-down */
#define REG_IN_STATUS           0x0F  /* Real-time pin levels */
#define REG_INT_MASK            0x11
#define REG_INT_STATUS          0x13

/* Outputs: P0 (RF_SW1), P1 (RF_SW2), P2 (NFC_VEN), P4 (AW_RSTN) */
#define IOEXP_OUT_MASK          ((1U << IOEXP_PIN_RF_SW1) | \
                                 (1U << IOEXP_PIN_RF_SW2) | \
                                 (1U << IOEXP_PIN_NFC_VEN) | \
                                 (1U << IOEXP_PIN_AW_RSTN))

/* Inputs with internal pull-up: P5 (KEY_SIDE), P6 (HALL_INT), P7 (MAG_CHRG) */
#define IOEXP_PU_MASK           ((1U << IOEXP_PIN_KEY_SIDE) | \
                                 (1U << IOEXP_PIN_HALL_INT) | \
                                 (1U << IOEXP_PIN_MAG_CHRG))

static i2c_master_dev_handle_t s_dev = NULL;
static SemaphoreHandle_t s_mutex = NULL;
static bool s_ready = false;
static uint8_t s_addr = 0;
static uint8_t s_dev_id = 0;
static uint8_t s_out_cache = 0x00;

static esp_err_t ioexp_write_reg(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(s_dev, buf, sizeof(buf), 50);
}

static esp_err_t ioexp_read_reg(uint8_t reg, uint8_t *val)
{
    return i2c_master_transmit_receive(s_dev, &reg, 1, val, 1, 50);
}

esp_err_t bsp_ioexp_init(void)
{
    if (s_ready) return ESP_OK;

    i2c_master_bus_handle_t bus = bsp_i2c_get_bus();
    ESP_RETURN_ON_FALSE(bus != NULL, ESP_ERR_INVALID_STATE, TAG, "I2C bus not ready");

    if (!s_mutex) {
        s_mutex = xSemaphoreCreateMutex();
        ESP_RETURN_ON_FALSE(s_mutex != NULL, ESP_ERR_NO_MEM, TAG, "Mutex failed");
    }

    /* Probe 0x44 (ADDR=3.3V) and fallback 0x43 (ADDR=GND) */
    const uint8_t addrs[] = { BSP_I2C_ADDR_PI4IOE5V6408, 0x43 };
    for (size_t i = 0; i < sizeof(addrs); i++) {
        if (i2c_master_probe(bus, addrs[i], 30) != ESP_OK) {
            continue;
        }
        i2c_device_config_t cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = addrs[i],
            .scl_speed_hz = BSP_I2C_FREQ_HZ,
        };
        if (i2c_master_bus_add_device(bus, &cfg, &s_dev) != ESP_OK) {
            continue;
        }
        uint8_t id = 0;
        if (ioexp_read_reg(REG_DEV_ID_CTRL, &id) == ESP_OK) {
            /* PI4IOE5V6408 Manufacturer ID bits[7:5] = 0b101 (0xA0..0xBF) */
            ESP_LOGI(TAG, "PI4IOE5V6408 detected @ 0x%02X (DEV_ID=0x%02X)", addrs[i], id);
            s_addr = addrs[i];
            s_dev_id = id;
            break;
        }
        i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
    }

    if (!s_dev) {
        ESP_LOGW(TAG, "PI4IOE5V6408 not found at 0x44/0x43");
        return ESP_ERR_NOT_FOUND;
    }

    /* Safe boot output state: all outputs LOW (Card 1 selected, PN7160 off, AW86927 shutdown) */
    s_out_cache = 0x00;
    ESP_RETURN_ON_ERROR(ioexp_write_reg(REG_OUT_STATE, s_out_cache), TAG, "OUT_STATE");
    ESP_RETURN_ON_ERROR(ioexp_write_reg(REG_IO_DIR, IOEXP_OUT_MASK), TAG, "IO_DIR");
    /* CRITICAL on PI4IOE5V6408: clear High-Z bits for output pins so they actively drive! */
    ESP_RETURN_ON_ERROR(ioexp_write_reg(REG_OUT_HIZ, (uint8_t)(~IOEXP_OUT_MASK)), TAG, "OUT_HIZ");
    /* Enable internal pull-ups on P5 (KEY_SIDE), P6 (HALL_INT), P7 (MAG_CHRG) */
    ESP_RETURN_ON_ERROR(ioexp_write_reg(REG_PULL_SEL, IOEXP_PU_MASK), TAG, "PULL_SEL");
    ESP_RETURN_ON_ERROR(ioexp_write_reg(REG_PULL_EN, IOEXP_PU_MASK), TAG, "PULL_EN");
    /* Mask all interrupts for now */
    ioexp_write_reg(REG_INT_MASK, 0xFF);

    s_ready = true;
    uint8_t in_st = 0;
    ioexp_read_reg(REG_IN_STATUS, &in_st);
    ESP_LOGI(TAG, "PI4IOE5V6408 ready (OUT=0x%02X DIR=0x%02X IN=0x%02X)",
             s_out_cache, IOEXP_OUT_MASK, in_st);
    return ESP_OK;
}

bool bsp_ioexp_is_ready(void)
{
    return s_ready;
}

esp_err_t bsp_ioexp_set_mask(uint8_t mask, uint8_t value)
{
    if (!s_ready || !s_dev) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) != pdTRUE) return ESP_ERR_TIMEOUT;

    uint8_t next = (uint8_t)((s_out_cache & ~mask) | (value & mask));
    esp_err_t err = ioexp_write_reg(REG_OUT_STATE, next);
    if (err == ESP_OK) {
        s_out_cache = next;
    }
    xSemaphoreGive(s_mutex);
    return err;
}

esp_err_t bsp_ioexp_set_pin(uint8_t pin, bool high)
{
    if (pin > 7) return ESP_ERR_INVALID_ARG;
    uint8_t bit = (uint8_t)(1U << pin);
    return bsp_ioexp_set_mask(bit, high ? bit : 0);
}

esp_err_t bsp_ioexp_read_status(bsp_ioexp_status_t *out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    out->ready = s_ready;
    out->i2c_addr = s_addr;
    out->dev_id = s_dev_id;
    out->out_reg = s_out_cache;
    out->in_reg = 0xFF;
    out->key_side_pressed = false;
    out->hall_docked = false;
    out->mag_charging = false;

    if (!s_ready || !s_dev) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) != pdTRUE) return ESP_ERR_TIMEOUT;

    uint8_t in_st = 0xFF;
    esp_err_t err = ioexp_read_reg(REG_IN_STATUS, &in_st);
    xSemaphoreGive(s_mutex);

    if (err == ESP_OK) {
        out->in_reg = in_st;
        out->key_side_pressed = ((in_st & (1U << IOEXP_PIN_KEY_SIDE)) == 0);
        out->hall_docked      = ((in_st & (1U << IOEXP_PIN_HALL_INT)) == 0);
        out->mag_charging     = ((in_st & (1U << IOEXP_PIN_MAG_CHRG)) == 0);
    }
    return err;
}
