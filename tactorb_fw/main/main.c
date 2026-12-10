#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_system.h"
#include "nvs_flash.h"

#include "bsp_audio.h"
#include "bsp_display.h"
#include "bsp_haptic.h"
#include "bsp_i2c.h"
#include "bsp_imu.h"
#include "bsp_ioexp.h"
#include "bsp_nfc.h"
#include "bsp_pins.h"
#include "bsp_power.h"
#include "bsp_touch.h"
#include "hw_diag_ui.h"

static const char *TAG = "tactorb_main";

/* Apple-style boot welcome: the 3-note chime (C5 -> E5 -> G5) and the
 * haptic land on the same beat - a light TICK on each of the first two
 * notes, a firm CLICK on the final note, like one gesture. The haptic
 * is queued just before each note's audio starts, so sound and touch
 * coincide within a few ms. Waits for a first-boot F0 calibration to
 * finish first, so the beats are never swallowed by detection. */
typedef struct {
    uint16_t freq_hz;
    bsp_haptic_effect_t effect;
    const char *name;
} boot_beat_t;

static void boot_welcome_task(void *arg)
{
    (void)arg;

    /* Wait for the haptic driver, and for a first-boot F0 calibration
     * to finish (the worker drops taps while it runs). */
    for (int i = 0; i < 60; i++) {
        bsp_haptic_status_t st = {0};
        bsp_haptic_get_status(&st);
        if (st.ready && !st.f0_calibrating) break;
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    static const boot_beat_t beats[3] = {
        { 523, BSP_HAPTIC_TICK,  "C5 + TICK"  },
        { 659, BSP_HAPTIC_TICK,  "E5 + TICK"  },
        { 784, BSP_HAPTIC_CLICK, "G5 + CLICK" },
    };
    for (int i = 0; i < 3; i++) {
        /* Haptic first, then the note: the LRA fires in ~1ms, the
         * speaker starts as soon as the first DMA chunk lands. */
        esp_err_t hap_err = bsp_haptic_play_async(beats[i].effect);
        esp_err_t aud_err = bsp_audio_play_tone(beats[i].freq_hz, 160);
        ESP_LOGI(TAG, "Boot welcome beat %d: %s (haptic %s, audio %s)", i + 1,
                 beats[i].name,
                 hap_err == ESP_OK ? "ok" : "skipped",
                 aud_err == ESP_OK ? "ok" : "skipped");
    }
    ESP_LOGI(TAG, "Boot welcome done (chime + haptic)");
    vTaskDelete(NULL);
}

void app_main(void)
{
    ESP_LOGI(TAG, "=======================================================");
    ESP_LOGI(TAG, "  TactOrb 1.43C Formal Base & Hardware Verification");
    ESP_LOGI(TAG, "=======================================================");

    /* 1. NVS Flash & Shared GPIO ISR Service */
    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES || nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        nvs_err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(nvs_err);
    gpio_install_isr_service(0);

    if (esp_psram_is_initialized()) {
        ESP_LOGI(TAG, "PSRAM OK: %u MB OPI", (unsigned)(esp_psram_get_size() / (1024 * 1024)));
    } else {
        ESP_LOGE(TAG, "PSRAM NOT INITIALIZED!");
    }

    /* 2. Power, Battery ADC, Charging Status, LED & BOOT Button */
    ESP_ERROR_CHECK(bsp_power_init());
    bsp_battery_info_t bat = {0};
    if (bsp_power_read_battery(&bat) == ESP_OK) {
        ESP_LOGI(TAG, "Battery: %d mV (%u%%) [%s]",
                 bat.voltage_mv, (unsigned)bat.percent,
                 bat.charging ? "Charging" : "Discharging");
    }

    /* 3. Shared I2C Bus + Touch + Audio + Expansion (IOExp, IMU, NFC) */
    ESP_ERROR_CHECK(bsp_i2c_init());
    if (bsp_touch_init() != ESP_OK) {
        ESP_LOGW(TAG, "Touch init failed; UI will run display-only");
    }
    if (bsp_audio_init() != ESP_OK) {
        ESP_LOGW(TAG, "Audio init failed; continuing without codec");
    }
    bsp_ioexp_init();
    bsp_imu_init();
    bsp_nfc_init();
    bsp_haptic_init();

    /* Full bus scan after Touch reset and Audio LDO power-up */
    bsp_i2c_scan_result_t scan_res = {0};
    bsp_i2c_scan(&scan_res);

    /* 4. High-Speed 80MHz Native QSPI CO5300 AMOLED + Core 1 LVGL Engine */
    ESP_ERROR_CHECK(bsp_display_init());

    /* 5. Build 60FPS Hardware Diagnostic UI, render first frame, then turn on AMOLED brightness */
    if (bsp_display_lock(1000)) {
        hw_diag_ui_create(&scan_res);
        lv_refr_now(bsp_display_get_lv_disp());
        bsp_display_unlock();
    }
    bsp_display_set_brightness(85);

    /* Coordinated boot welcome: chime + haptic on the same beat, once the
     * screen is lit. Runs in its own task so the BOOT supervisor below
     * starts immediately. */
    xTaskCreatePinnedToCore(boot_welcome_task, "boot_welcome",
                            4096, NULL, 4, NULL, 0);

    ESP_LOGI(TAG, "TactOrb 1.43C ready! Short-press BOOT = force exit to Home; Hold 2.5s = reboot.");

    /* Core 0 physical BOOT button supervisor:
     * - Short press on any sub-page (1..4): force stop mic monitor & jump back to Page 0 (Home)
     * - Long press >= 2.5s anywhere: hardware failsafe reboot */
    uint32_t last_boot_cnt = bsp_power_boot_get_press_count();
    uint32_t hold_ms = 0;

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(50));

        if (bsp_power_boot_is_pressed()) {
            hold_ms += 50;
            if (hold_ms >= 2500) {
                ESP_LOGW(TAG, "BOOT held 2.5s -> force reboot!");
                bsp_audio_set_monitor_enabled(false);
                bsp_imu_set_polling(false);
                vTaskDelay(pdMS_TO_TICKS(50));
                esp_restart();
            }
        } else {
            hold_ms = 0;
        }

        uint32_t cnt = bsp_power_boot_get_press_count();
        if (cnt != last_boot_cnt) {
            last_boot_cnt = cnt;
            if (hw_diag_ui_get_page() != 0) {
                ESP_LOGI(TAG, "BOOT pressed -> force exit to Home (Page 0)");
                bsp_audio_set_monitor_enabled(false);
                bsp_imu_set_polling(false);
                if (bsp_display_lock(300)) {
                    hw_diag_ui_goto_page(0);
                    bsp_display_unlock();
                }
            }
        }
    }
}
