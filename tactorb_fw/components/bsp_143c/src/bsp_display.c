#include "bsp_display.h"
#include "bsp_pins.h"
#include "bsp_touch.h"

#include <math.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "bsp_display";

/* CO5300 QSPI Opcodes (8-bit cmd + 24-bit addr = (reg << 8)) */
#define CO5300_OPCODE_WRITE_CMD     0x02
#define CO5300_OPCODE_WRITE_COLOR   0x32

/* Dual internal SRAM DMA ping-pong buffers: 466 * 32 * 2 = 29,824 bytes x 2 (<32KB single DMA chunk!) */
#define DISP_BUF_LINES              32
#define DISP_BUF_PIXELS             (BSP_LCD_H_RES * DISP_BUF_LINES)
#define LVGL_TASK_STACK_BYTES       16384
#define LVGL_TASK_PRIORITY          6
#define LVGL_TASK_CORE              1

static spi_device_handle_t s_spi_dev = NULL;
static spi_transaction_ext_t s_color_trans[2];
static uint8_t s_color_trans_idx = 0;
static bool s_color_inflight = false;
static SemaphoreHandle_t s_te_sem = NULL;
static volatile bool s_te_seen = false;

static lv_disp_draw_buf_t s_draw_buf;
static lv_disp_drv_t s_disp_drv;
static lv_disp_t *s_lv_disp = NULL;
static bool s_touch_registered = false;
static bsp_display_post_blend_cb_t s_post_blend_cb = NULL;
static SemaphoreHandle_t s_lvgl_mutex = NULL;
static esp_timer_handle_t s_lvgl_tick_timer = NULL;

static uint8_t s_brightness = 85;
static volatile uint32_t s_fps_counter = 0;
static volatile uint32_t s_fps_value = 0;
static volatile uint32_t s_total_frames = 0;
static volatile uint32_t s_last_frame_us = 0;
static volatile uint32_t s_max_frame_us = 0;
static volatile uint32_t s_flush_cnt = 0;
static volatile uint32_t s_isr_cnt = 0;
static volatile int s_lvgl_stage = 0;
static int64_t s_fps_window_start_us = 0;
static int64_t s_frame_start_us = 0;
static bool s_in_frame = false;

static void IRAM_ATTR lcd_te_isr(void *arg)
{
    (void)arg;
    s_te_seen = true;
    BaseType_t woken = pdFALSE;
    if (s_te_sem) {
        xSemaphoreGiveFromISR(s_te_sem, &woken);
        if (woken) {
            portYIELD_FROM_ISR();
        }
    }
}

static void IRAM_ATTR spi_post_trans_cb(spi_transaction_t *t)
{
    if (t->user != NULL) {
        s_isr_cnt++;
        /* Do NOT call lv_disp_flush_ready() here: it lives in Flash and this ISR
         * runs from IRAM, so it would crash while the Flash cache is disabled
         * (NVS writes / OTA). Clear flushing_last BEFORE flushing with a barrier
         * so Core 1 cannot start the next band and get its flushing_last clobbered. */
        lv_disp_drv_t *drv = (lv_disp_drv_t *)t->user;
        drv->draw_buf->flushing_last = 0;
        __sync_synchronize();
        drv->draw_buf->flushing = 0;
    }
}

static esp_err_t co5300_wait_color_done(void)
{
    if (!s_color_inflight) return ESP_OK;
    spi_transaction_t *rtrans = NULL;
    esp_err_t err = spi_device_get_trans_result(s_spi_dev, &rtrans, pdMS_TO_TICKS(200));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SPI DMA wait timeout (%s)", esp_err_to_name(err));
        return err;
    }
    s_color_inflight = false;
    return ESP_OK;
}

static esp_err_t co5300_write_cmd(uint8_t reg, const uint8_t *data, size_t len)
{
    esp_err_t werr = co5300_wait_color_done();
    if (werr != ESP_OK) return werr;

    spi_transaction_ext_t t = {0};
    t.base.flags = SPI_TRANS_VARIABLE_CMD | SPI_TRANS_VARIABLE_ADDR;
    t.command_bits = 8;
    t.address_bits = 24;
    t.base.cmd = CO5300_OPCODE_WRITE_CMD;
    t.base.addr = ((uint32_t)reg) << 8;
    t.base.length = len * 8;
    t.base.user = NULL;

    if (len > 0 && len <= 4 && data != NULL) {
        t.base.flags |= SPI_TRANS_USE_TXDATA;
        memcpy(t.base.tx_data, data, len);
    } else if (len > 0 && data != NULL) {
        t.base.tx_buffer = data;
    }

    return spi_device_polling_transmit(s_spi_dev, &t.base);
}

static void lvgl_tick_cb(void *arg)
{
    (void)arg;
    lv_tick_inc(2);
}

static void lvgl_rounder_cb(lv_disp_drv_t *disp_drv, lv_area_t *area)
{
    (void)disp_drv;
    /* CO5300 mandates 2-pixel alignment on partial windows */
    area->x1 &= ~1;
    area->y1 &= ~1;
    area->x2 |= 1;
    area->y2 |= 1;
    if (area->x2 >= BSP_LCD_H_RES) area->x2 = BSP_LCD_H_RES - 1;
    if (area->y2 >= BSP_LCD_V_RES) area->y2 = BSP_LCD_V_RES - 1;
}

static void lvgl_flush_cb(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *color_map)
{
    s_lvgl_stage = 20;
    s_flush_cnt++;
    if (!s_in_frame) {
        s_in_frame = true;
        s_frame_start_us = esp_timer_get_time();
    }

    uint16_t x1 = (uint16_t)(area->x1 + BSP_LCD_X_GAP);
    uint16_t x2 = (uint16_t)(area->x2 + BSP_LCD_X_GAP);
    uint16_t y1 = (uint16_t)(area->y1 + BSP_LCD_Y_GAP);
    uint16_t y2 = (uint16_t)(area->y2 + BSP_LCD_Y_GAP);

    uint8_t col_data[4] = { (uint8_t)(x1 >> 8), (uint8_t)(x1 & 0xFF),
                            (uint8_t)(x2 >> 8), (uint8_t)(x2 & 0xFF) };
    uint8_t row_data[4] = { (uint8_t)(y1 >> 8), (uint8_t)(y1 & 0xFF),
                            (uint8_t)(y2 >> 8), (uint8_t)(y2 & 0xFF) };

    /* Run post-render compositor on the newly rendered ping-pong buffer FIRST so
     * CPU blending overlaps in parallel with the previous band's QSPI DMA transfer! */
    if (s_post_blend_cb) {
        s_post_blend_cb(area, color_map);
    }

    /* Reap previous DMA transfer (already done via ISR) and set window atomically */
    esp_err_t cmd_err = co5300_write_cmd(0x2A, col_data, 4);
    s_lvgl_stage = 21;
    if (cmd_err == ESP_OK) {
        cmd_err = co5300_write_cmd(0x2B, row_data, 4);
    }
    s_lvgl_stage = 22;

    size_t pixel_count = (size_t)(area->x2 - area->x1 + 1) * (size_t)(area->y2 - area->y1 + 1);
    /* Sample before queueing: the DMA ISR may clear flushing_last immediately */
    bool is_last = lv_disp_flush_is_last(drv);
    if (cmd_err != ESP_OK) {
        ESP_LOGE(TAG, "QSPI window cmd failed (%s), skipping flush", esp_err_to_name(cmd_err));
        lv_disp_flush_ready(drv);
        return;
    }

    spi_transaction_ext_t *ct = &s_color_trans[s_color_trans_idx];
    memset(ct, 0, sizeof(*ct));
    ct->base.flags = SPI_TRANS_VARIABLE_CMD | SPI_TRANS_VARIABLE_ADDR | SPI_TRANS_MODE_QIO;
    ct->command_bits = 8;
    ct->address_bits = 24;
    ct->base.cmd = CO5300_OPCODE_WRITE_COLOR;
    ct->base.addr = ((uint32_t)0x2C) << 8;
    ct->base.length = pixel_count * sizeof(lv_color_t) * 8;
    ct->base.tx_buffer = color_map;
    ct->base.user = drv;

    esp_err_t err = spi_device_queue_trans(s_spi_dev, &ct->base, pdMS_TO_TICKS(200));
    s_lvgl_stage = 23;
    if (err == ESP_OK) {
        s_color_inflight = true;
        s_color_trans_idx ^= 1;
    } else {
        ESP_LOGE(TAG, "QSPI queue_trans failed (%s), pixels=%u", esp_err_to_name(err), (unsigned)pixel_count);
        lv_disp_flush_ready(drv);
    }

    if (is_last) {
        int64_t now = esp_timer_get_time();
        uint32_t dt = (uint32_t)(now - s_frame_start_us);
        s_last_frame_us = dt;
        if (dt > s_max_frame_us) {
            s_max_frame_us = dt;
        }
        s_in_frame = false;
        s_total_frames++;
        s_fps_counter++;
        if (s_fps_window_start_us == 0) {
            s_fps_window_start_us = now;
        } else if (now - s_fps_window_start_us >= 1000000LL) {
            s_fps_value = (uint32_t)((s_fps_counter * 1000000ULL) / (uint64_t)(now - s_fps_window_start_us));
            s_fps_counter = 0;
            s_fps_window_start_us = now;
        }
    }
}

static esp_err_t co5300_hw_init(void)
{
    /* Hardware Reset GPIO */
    gpio_config_t rst_cfg = {
        .pin_bit_mask = 1ULL << BSP_LCD_RST_PIN,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&rst_cfg), TAG, "RST GPIO config failed");

    gpio_set_level(BSP_LCD_RST_PIN, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(BSP_LCD_RST_PIN, 1);
    vTaskDelay(pdMS_TO_TICKS(120));

    /* QSPI Bus @ 80MHz (unused data4..7 explicitly -1 so GPIO0/BOOT is untouched) */
    spi_bus_config_t bus_cfg = {
        .sclk_io_num = BSP_LCD_SCLK_PIN,
        .data0_io_num = BSP_LCD_D0_PIN,
        .data1_io_num = BSP_LCD_D1_PIN,
        .data2_io_num = BSP_LCD_D2_PIN,
        .data3_io_num = BSP_LCD_D3_PIN,
        .data4_io_num = -1,
        .data5_io_num = -1,
        .data6_io_num = -1,
        .data7_io_num = -1,
        .max_transfer_sz = DISP_BUF_PIXELS * sizeof(lv_color_t) + 64,
        .flags = SPICOMMON_BUSFLAG_QUAD | SPICOMMON_BUSFLAG_MASTER,
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(BSP_LCD_SPI_HOST, &bus_cfg, SPI_DMA_CH_AUTO),
                        TAG, "QSPI bus init failed");

    spi_device_interface_config_t dev_cfg = {
        .mode = 0,
        .clock_speed_hz = BSP_LCD_SPI_CLK_HZ,
        .spics_io_num = BSP_LCD_CS_PIN,
        .flags = SPI_DEVICE_HALFDUPLEX,
        .queue_size = 4,
        .post_cb = spi_post_trans_cb,
    };
    ESP_RETURN_ON_ERROR(spi_bus_add_device(BSP_LCD_SPI_HOST, &dev_cfg, &s_spi_dev),
                        TAG, "SPI add device failed");

    /* Official validated CO5300 init sequence (keep brightness 0 until first frame) */
    static const uint8_t p_00 = 0x00;
    static const uint8_t p_80 = 0x80;
    static const uint8_t p_55 = 0x55; /* RGB565 */
    static const uint8_t p_20 = 0x20; /* BCTRL enable */
    static const uint8_t p_c0 = 0xC0; /* 180-deg orientation matching Waveshare 1.43C */
    static const uint8_t p_ff = 0xFF;

    ESP_RETURN_ON_ERROR(co5300_write_cmd(0xFE, &p_00, 1), TAG, "cmd 0xFE");
    ESP_RETURN_ON_ERROR(co5300_write_cmd(0xC4, &p_80, 1), TAG, "cmd 0xC4");
    ESP_RETURN_ON_ERROR(co5300_write_cmd(0x3A, &p_55, 1), TAG, "cmd 0x3A");
    ESP_RETURN_ON_ERROR(co5300_write_cmd(0x35, &p_00, 1), TAG, "cmd 0x35 TE");
    ESP_RETURN_ON_ERROR(co5300_write_cmd(0x53, &p_20, 1), TAG, "cmd 0x53");
    ESP_RETURN_ON_ERROR(co5300_write_cmd(0x51, &p_00, 1), TAG, "cmd 0x51 dim");
    ESP_RETURN_ON_ERROR(co5300_write_cmd(0x36, &p_c0, 1), TAG, "cmd 0x36 MADCTL");
    ESP_RETURN_ON_ERROR(co5300_write_cmd(0x63, &p_ff, 1), TAG, "cmd 0x63 HBM");
    ESP_RETURN_ON_ERROR(co5300_write_cmd(0x11, NULL, 0), TAG, "cmd 0x11 SLPOUT");
    vTaskDelay(pdMS_TO_TICKS(120));
    ESP_RETURN_ON_ERROR(co5300_write_cmd(0x29, NULL, 0), TAG, "cmd 0x29 DISPON");

    /* Optional TE (Tearing Effect) pin rising-edge sync for tear-free full-frame streaming */
    s_te_sem = xSemaphoreCreateBinary();
    if (s_te_sem) {
        gpio_config_t te_cfg = {
            .pin_bit_mask = 1ULL << BSP_LCD_TE_PIN,
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_ENABLE,
            .intr_type = GPIO_INTR_POSEDGE,
        };
        if (gpio_config(&te_cfg) == ESP_OK) {
            esp_err_t isr_err = gpio_isr_handler_add(BSP_LCD_TE_PIN, lcd_te_isr, NULL);
            if (isr_err != ESP_OK) {
                ESP_LOGW(TAG, "TE ISR add failed (%s); streaming without TE sync", esp_err_to_name(isr_err));
            }
        }
    }

    ESP_LOGI(TAG, "CO5300 AMOLED initialized (466x466, native QSPI @ %d MHz, dual %d-line internal DMA)",
             BSP_LCD_SPI_CLK_HZ / 1000000, DISP_BUF_LINES);
    return ESP_OK;
}

static void lvgl_port_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "LVGL render task running on Core %d (prio %d)", xPortGetCoreID(), LVGL_TASK_PRIORITY);

    while (1) {
        uint32_t delay_ms = 16;
        if (bsp_display_lock(50)) {
            s_lvgl_stage = 1;
            delay_ms = lv_timer_handler();
            s_lvgl_stage = 6;
            bsp_display_unlock();
        }
        if (delay_ms < 2) {
            delay_ms = 2;
        } else if (delay_ms > 16) {
            delay_ms = 16;
        }
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }
}

esp_err_t bsp_display_init(void)
{
    if (s_lv_disp != NULL) {
        if (!s_touch_registered && bsp_touch_is_ready()) {
            if (bsp_display_lock(200)) {
                bsp_touch_register_lvgl(s_lv_disp);
                s_touch_registered = true;
                bsp_display_unlock();
            }
        }
        return ESP_OK;
    }

    s_lvgl_mutex = xSemaphoreCreateRecursiveMutex();
    ESP_RETURN_ON_FALSE(s_lvgl_mutex != NULL, ESP_ERR_NO_MEM, TAG, "Create LVGL mutex failed");

    ESP_RETURN_ON_ERROR(co5300_hw_init(), TAG, "CO5300 hardware init failed");

    lv_init();

    size_t buf_bytes = DISP_BUF_PIXELS * sizeof(lv_color_t);
    lv_color_t *buf1 = heap_caps_malloc(buf_bytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    lv_color_t *buf2 = heap_caps_malloc(buf_bytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    ESP_RETURN_ON_FALSE(buf1 != NULL && buf2 != NULL, ESP_ERR_NO_MEM, TAG,
                        "Failed to allocate %u x 2 bytes internal DMA buffers", (unsigned)buf_bytes);

    lv_disp_draw_buf_init(&s_draw_buf, buf1, buf2, DISP_BUF_PIXELS);
    lv_disp_drv_init(&s_disp_drv);
    s_disp_drv.hor_res = BSP_LCD_H_RES;
    s_disp_drv.ver_res = BSP_LCD_V_RES;
    s_disp_drv.flush_cb = lvgl_flush_cb;
    s_disp_drv.rounder_cb = lvgl_rounder_cb;
    s_disp_drv.draw_buf = &s_draw_buf;

    s_lv_disp = lv_disp_drv_register(&s_disp_drv);
    ESP_RETURN_ON_FALSE(s_lv_disp != NULL, ESP_FAIL, TAG, "lv_disp_drv_register failed");

    if (bsp_touch_is_ready()) {
        bsp_touch_register_lvgl(s_lv_disp);
        s_touch_registered = true;
    }

    const esp_timer_create_args_t tick_args = {
        .callback = lvgl_tick_cb,
        .name = "lvgl_tick",
    };
    ESP_RETURN_ON_ERROR(esp_timer_create(&tick_args, &s_lvgl_tick_timer), TAG, "Tick timer create");
    ESP_RETURN_ON_ERROR(esp_timer_start_periodic(s_lvgl_tick_timer, 2000), TAG, "Tick timer start");

    BaseType_t ok = xTaskCreatePinnedToCore(lvgl_port_task, "lvgl_task",
                                            LVGL_TASK_STACK_BYTES, NULL,
                                            LVGL_TASK_PRIORITY, NULL, LVGL_TASK_CORE);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "Create lvgl_task failed");

    return ESP_OK;
}

esp_err_t bsp_display_set_brightness(uint8_t percent)
{
    if (percent > 100) percent = 100;
    if (!s_spi_dev) return ESP_ERR_INVALID_STATE;

    uint8_t val = (uint8_t)((uint32_t)percent * 255 / 100);
    if (bsp_display_lock(100)) {
        esp_err_t err = co5300_write_cmd(0x51, &val, 1);
        if (err == ESP_OK) {
            s_brightness = percent;
        }
        bsp_display_unlock();
        return err;
    }
    return ESP_ERR_TIMEOUT;
}

esp_err_t bsp_display_sleep(void)
{
    if (!s_spi_dev) return ESP_ERR_INVALID_STATE;
    if (!bsp_display_lock(300)) return ESP_ERR_TIMEOUT;
    uint8_t zero = 0x00;
    (void)co5300_write_cmd(0x51, &zero, 1);
    (void)co5300_write_cmd(0x28, NULL, 0); /* DISPOFF */
    esp_err_t err = co5300_write_cmd(0x10, NULL, 0); /* SLPIN */
    s_brightness = 0;
    bsp_display_unlock();
    vTaskDelay(pdMS_TO_TICKS(120));
    return err;
}

uint8_t bsp_display_get_brightness(void)
{
    return s_brightness;
}

bool bsp_display_lock(uint32_t timeout_ms)
{
    if (!s_lvgl_mutex) return false;
    TickType_t ticks = (timeout_ms == 0) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    return xSemaphoreTakeRecursive(s_lvgl_mutex, ticks) == pdTRUE;
}

void bsp_display_unlock(void)
{
    if (s_lvgl_mutex) {
        xSemaphoreGiveRecursive(s_lvgl_mutex);
    }
}

void bsp_display_get_stats(bsp_display_stats_t *stats)
{
    if (!stats) return;
    stats->fps = s_fps_value;
    stats->last_frame_us = s_last_frame_us;
    stats->max_frame_us = s_max_frame_us;
    stats->total_frames = s_total_frames;
    stats->flush_cnt = s_flush_cnt;
    stats->isr_cnt = s_isr_cnt;
    stats->stage = s_lvgl_stage;
}

lv_disp_t *bsp_display_get_lv_disp(void)
{
    return s_lv_disp;
}

void bsp_display_set_post_blend_cb(bsp_display_post_blend_cb_t cb)
{
    s_post_blend_cb = cb;
}

static void stream_push_chunk(int y1, int y2, int x1, int x2,
                              bsp_display_band_fill_cb_t fill_cb,
                              lv_color_t *bufs[2], int *b_idx)
{
    x1 &= ~1;
    x2 |= 1;
    if (x1 < 0) x1 = 0;
    if (x2 >= BSP_LCD_H_RES) x2 = BSP_LCD_H_RES - 1;
    if (x1 > x2) return;

    lv_color_t *buf = bufs[*b_idx];
    /* Fill next ping-pong SRAM buffer IN PARALLEL while previous chunk's QSPI DMA runs! */
    fill_cb(y1, y2, x1, x2, buf);

    uint16_t cx1 = (uint16_t)(x1 + BSP_LCD_X_GAP);
    uint16_t cx2 = (uint16_t)(x2 + BSP_LCD_X_GAP);
    uint16_t cy1 = (uint16_t)(y1 + BSP_LCD_Y_GAP);
    uint16_t cy2 = (uint16_t)(y2 + BSP_LCD_Y_GAP);
    uint8_t col_data[4] = { (uint8_t)(cx1 >> 8), (uint8_t)(cx1 & 0xFF),
                            (uint8_t)(cx2 >> 8), (uint8_t)(cx2 & 0xFF) };
    uint8_t row_data[4] = { (uint8_t)(cy1 >> 8), (uint8_t)(cy1 & 0xFF),
                            (uint8_t)(cy2 >> 8), (uint8_t)(cy2 & 0xFF) };

    if (co5300_write_cmd(0x2A, col_data, 4) != ESP_OK ||
        co5300_write_cmd(0x2B, row_data, 4) != ESP_OK) {
        ESP_LOGE(TAG, "stream window cmd failed");
        return;
    }

    size_t pixel_count = (size_t)(x2 - x1 + 1) * (size_t)(y2 - y1 + 1);
    spi_transaction_ext_t *ct = &s_color_trans[s_color_trans_idx];
    memset(ct, 0, sizeof(*ct));
    ct->base.flags = SPI_TRANS_VARIABLE_CMD | SPI_TRANS_VARIABLE_ADDR | SPI_TRANS_MODE_QIO;
    ct->command_bits = 8;
    ct->address_bits = 24;
    ct->base.cmd = CO5300_OPCODE_WRITE_COLOR;
    ct->base.addr = ((uint32_t)0x2C) << 8;
    ct->base.length = pixel_count * sizeof(lv_color_t) * 8;
    ct->base.tx_buffer = buf;
    ct->base.user = NULL; /* Direct stream: do not notify LVGL flush_ready */

    esp_err_t qerr = spi_device_queue_trans(s_spi_dev, &ct->base, pdMS_TO_TICKS(200));
    if (qerr == ESP_OK) {
        s_color_inflight = true;
        s_color_trans_idx ^= 1;
        *b_idx ^= 1;
    } else {
        ESP_LOGE(TAG, "stream queue_trans failed (%s)", esp_err_to_name(qerr));
    }
}

void bsp_display_stream_frame(bsp_display_band_fill_cb_t fill_cb, bool full_circle, int margin_px)
{
    if (!fill_cb || !s_spi_dev || !s_draw_buf.buf1 || !s_draw_buf.buf2) return;

    int64_t t_start = esp_timer_get_time();
    lv_color_t *bufs[2] = { (lv_color_t *)s_draw_buf.buf1, (lv_color_t *)s_draw_buf.buf2 };
    int b_idx = 0;

    /* Ensure any in-flight LVGL DMA completes cleanly before sharing the ping-pong buffers */
    if (co5300_wait_color_done() != ESP_OK) return;

    /* Synchronize full-circle sweep to CO5300 TE vertical blanking if TE is active */
    if (full_circle && s_te_sem && s_te_seen) {
        xSemaphoreTake(s_te_sem, 0); /* flush stale pulse */
        xSemaphoreTake(s_te_sem, pdMS_TO_TICKS(18));
    }

    const int r_pad = 234;
    const int r2_pad = r_pad * r_pad;

    for (int y1 = 0; y1 < BSP_LCD_V_RES; y1 += DISP_BUF_LINES) {
        int y2 = y1 + DISP_BUF_LINES - 1;
        if (y2 >= BSP_LCD_V_RES) y2 = BSP_LCD_V_RES - 1;

        /* Exact circle chord span [cx1..cx2] for this 32-line band (skips dead corners!) */
        int dy_min = 0;
        if (y2 < 233) dy_min = 233 - y2;
        else if (y1 > 233) dy_min = y1 - 233;
        int rem = r2_pad - dy_min * dy_min;
        if (rem <= 0) continue;
        int hw = (int)ceilf(sqrtf((float)rem)) + 1;
        int cx1 = (233 - hw) & ~1;
        int cx2 = (233 + hw) | 1;
        if (cx1 < 0) cx1 = 0;
        if (cx2 >= BSP_LCD_H_RES) cx2 = BSP_LCD_H_RES - 1;

        if (!full_circle && margin_px > 0 &&
            y1 >= margin_px && y2 < (BSP_LCD_V_RES - margin_px)) {
            /* Middle steady-state bands: stream ONLY left & right bezel arcs, skip center digits */
            int lx2 = (margin_px - 1) | 1;
            int rx1 = (BSP_LCD_H_RES - margin_px) & ~1;
            if (cx1 <= lx2) stream_push_chunk(y1, y2, cx1, lx2, fill_cb, bufs, &b_idx);
            if (rx1 <= cx2) stream_push_chunk(y1, y2, rx1, cx2, fill_cb, bufs, &b_idx);
        } else {
            stream_push_chunk(y1, y2, cx1, cx2, fill_cb, bufs, &b_idx);
        }
    }

    co5300_wait_color_done();

    int64_t now = esp_timer_get_time();
    uint32_t dt = (uint32_t)(now - t_start);
    s_last_frame_us = dt;
    if (dt > s_max_frame_us) s_max_frame_us = dt;
    s_total_frames++;
    s_fps_counter++;
    if (s_fps_window_start_us == 0) {
        s_fps_window_start_us = now;
    } else if (now - s_fps_window_start_us >= 1000000LL) {
        s_fps_value = (uint32_t)((s_fps_counter * 1000000ULL) / (uint64_t)(now - s_fps_window_start_us));
        s_fps_counter = 0;
        s_fps_window_start_us = now;
    }
}
