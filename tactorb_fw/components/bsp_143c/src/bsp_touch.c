#include "bsp_touch.h"
#include "bsp_i2c.h"
#include "bsp_pins.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "bsp_touch";

static i2c_master_dev_handle_t s_tp_dev = NULL;
static TaskHandle_t s_tp_task = NULL;
static lv_indev_drv_t s_indev_drv;
static portMUX_TYPE s_tp_lock = portMUX_INITIALIZER_UNLOCKED;

static bool s_ready = false;
static bsp_touch_state_t s_state = {0};
static bool s_pending_press = false;
static uint16_t s_pending_x = 0;
static uint16_t s_pending_y = 0;

static void IRAM_ATTR touch_int_isr(void *arg)
{
    (void)arg;
    BaseType_t woken = pdFALSE;
    if (s_tp_task) {
        vTaskNotifyGiveFromISR(s_tp_task, &woken);
        if (woken) {
            portYIELD_FROM_ISR();
        }
    }
}

static bool cst820_read_raw(bool *pressed, uint16_t *x, uint16_t *y)
{
    uint8_t reg = 0x02;
    uint8_t buf[5] = {0};
    if (i2c_master_transmit_receive(s_tp_dev, &reg, 1, buf, sizeof(buf), 20) != ESP_OK) {
        return false;
    }

    uint8_t fingers = buf[0] & 0x0F;
    uint8_t event = buf[1] >> 6; /* 0=Down, 1=Up, 2=Contact */
    if (fingers >= 1 && event != 0x01) {
        uint16_t rx = (uint16_t)(((buf[1] & 0x0F) << 8) | buf[2]);
        uint16_t ry = (uint16_t)(((buf[3] & 0x0F) << 8) | buf[4]);
        if (rx <= BSP_LCD_H_RES + 8 && ry <= BSP_LCD_V_RES + 8) {
            if (rx >= BSP_LCD_H_RES) rx = BSP_LCD_H_RES - 1;
            if (ry >= BSP_LCD_V_RES) ry = BSP_LCD_V_RES - 1;
            /* 180-deg flip matching Waveshare 1.43C CO5300 MADCTL 0xC0 */
            *x = (uint16_t)(BSP_LCD_H_RES - 1 - rx);
            *y = (uint16_t)(BSP_LCD_V_RES - 1 - ry);
            *pressed = true;
            return true;
        }
        /* Reject bogus glitch coordinates (e.g. 0x0FFF) instead of injecting fake release */
        return false;
    }

    *pressed = false;
    return true;
}

static void touch_worker_task(void *arg)
{
    (void)arg;
    uint32_t sample_cnt = 0;
    int64_t rate_window_us = esp_timer_get_time();
    bool was_pressed = false;
    uint8_t err_streak = 0;

    while (1) {
        /* Pure interrupt wake while idle (avoids 20Hz I2C NACK spam on shared bus);
         * 15ms fallback poll while held ensures release is never missed. */
        TickType_t wait_ticks = was_pressed ? pdMS_TO_TICKS(15) : portMAX_DELAY;
        ulTaskNotifyTake(pdTRUE, wait_ticks);

        bool pressed = false;
        uint16_t x = 0, y = 0;
        if (!cst820_read_raw(&pressed, &x, &y)) {
            if (was_pressed && ++err_streak >= 3) {
                /* CST820 likely entered sleep right after lift-off: force release to avoid stuck-pressed */
                err_streak = 0;
                was_pressed = false;
                portENTER_CRITICAL(&s_tp_lock);
                s_state.pressed = false;
                portEXIT_CRITICAL(&s_tp_lock);
            }
            continue;
        }
        err_streak = 0;

        int64_t now = esp_timer_get_time();
        if (pressed) {
            sample_cnt++;
        }

        uint32_t hz = s_state.report_hz;
        if (now - rate_window_us >= 500000LL) {
            hz = (uint32_t)((sample_cnt * 1000000ULL) / (uint64_t)(now - rate_window_us));
            sample_cnt = 0;
            rate_window_us = now;
        }

        portENTER_CRITICAL(&s_tp_lock);
        if (pressed && !was_pressed) {
            /* Latch rising press edge so brief taps between LVGL ticks are never lost */
            s_pending_press = true;
            s_pending_x = x;
            s_pending_y = y;
        }
        s_state.pressed = pressed;
        if (pressed) {
            s_state.x = x;
            s_state.y = y;
            s_state.total_samples++;
        }
        s_state.report_hz = hz;
        portEXIT_CRITICAL(&s_tp_lock);

        was_pressed = pressed;
    }
}

static void lvgl_touch_read_cb(lv_indev_drv_t *drv, lv_indev_data_t *data)
{
    (void)drv;
    /* Pure lock-free / spinlock atomic read (~1 us), NEVER touches I2C! */
    portENTER_CRITICAL(&s_tp_lock);
    bool pressed;
    uint16_t x, y;
    if (s_pending_press) {
        pressed = true;
        x = s_pending_x;
        y = s_pending_y;
        s_pending_press = false;
    } else {
        pressed = s_state.pressed;
        x = s_state.x;
        y = s_state.y;
    }
    portEXIT_CRITICAL(&s_tp_lock);

    data->point.x = (lv_coord_t)x;
    data->point.y = (lv_coord_t)y;
    data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

esp_err_t bsp_touch_init(void)
{
    if (s_ready) return ESP_OK;

    i2c_master_bus_handle_t bus = bsp_i2c_get_bus();
    ESP_RETURN_ON_FALSE(bus != NULL, ESP_ERR_INVALID_STATE, TAG, "I2C bus not ready");

    /* CST820 Hardware Reset (validated Waveshare power-up timing) */
    gpio_config_t rst_cfg = {
        .pin_bit_mask = 1ULL << BSP_TOUCH_RST_PIN,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&rst_cfg), TAG, "TP RST GPIO config failed");

    gpio_set_level(BSP_TOUCH_RST_PIN, 1);
    vTaskDelay(pdMS_TO_TICKS(50));
    gpio_set_level(BSP_TOUCH_RST_PIN, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(BSP_TOUCH_RST_PIN, 1);
    vTaskDelay(pdMS_TO_TICKS(100));

    if (i2c_master_probe(bus, BSP_I2C_ADDR_CST820, 50) != ESP_OK) {
        ESP_LOGW(TAG, "CST820 not detected at 0x%02X", BSP_I2C_ADDR_CST820);
        return ESP_ERR_NOT_FOUND;
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = BSP_I2C_ADDR_CST820,
        .scl_speed_hz = BSP_I2C_FREQ_HZ,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bus, &dev_cfg, &s_tp_dev), TAG, "Add CST820 dev failed");

    /* Start Core 0 interrupt-driven touch worker task BEFORE enabling GPIO ISR */
    BaseType_t ok = xTaskCreatePinnedToCore(touch_worker_task, "touch_task",
                                            3072, NULL, 7, &s_tp_task, 0);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "Create touch_task failed");

    /* Configure CST820 INT pin (GPIO17 falling edge) */
    gpio_config_t int_cfg = {
        .pin_bit_mask = 1ULL << BSP_TOUCH_INT_PIN,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_NEGEDGE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&int_cfg), TAG, "TP INT GPIO config failed");

    ESP_RETURN_ON_ERROR(gpio_isr_handler_add(BSP_TOUCH_INT_PIN, touch_int_isr, NULL),
                        TAG, "Add TP INT ISR failed");

    s_ready = true;
    ESP_LOGI(TAG, "CST820 touch ready (0x%02X, INT=GPIO%d, Core 0 zero-blocking worker)",
             BSP_I2C_ADDR_CST820, BSP_TOUCH_INT_PIN);
    return ESP_OK;
}

lv_indev_t *bsp_touch_register_lvgl(lv_disp_t *disp)
{
    lv_indev_drv_init(&s_indev_drv);
    s_indev_drv.type = LV_INDEV_TYPE_POINTER;
    s_indev_drv.disp = disp;
    s_indev_drv.read_cb = lvgl_touch_read_cb;
    return lv_indev_drv_register(&s_indev_drv);
}

void bsp_touch_get_state(bsp_touch_state_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_tp_lock);
    *out = s_state;
    portEXIT_CRITICAL(&s_tp_lock);
}

bool bsp_touch_is_ready(void)
{
    return s_ready;
}
