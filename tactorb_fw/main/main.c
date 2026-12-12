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
#include "bsp_wifi_time.h"
#include "app_ui.h"

static const char *TAG = "tactorb_main";

/* Apple-style boot welcome: the 3-note chime (C5 -> E5 -> G5) and the
 * haptic land on the same beat - a light TICK on each of the first two
 * notes, a firm CLICK on the final note, like one gesture. The haptic
 * is queued just before each note's audio starts, so sound and touch
 * coincide within a few ms. Waits for a first-boot F0 calibration to
 * finish first, so the beats are never swallowed by detection. */
static void boot_welcome_task(void *arg)
{
    (void)arg;

    /* Wait for the haptic driver, and for a first-boot F0 calibration
     * to finish (the worker drops taps while it runs). */
    for (int i = 0; i < 60; i++) {
        bsp_haptic_status_t st = {0};
        bsp_haptic_get_status(&st);
        if (st.fault_locked || (st.ready && !st.f0_calibrating)) break;
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    esp_err_t aud_err = bsp_audio_play_boot_chime();
    if (aud_err != ESP_OK) {
        /* Fallback haptic-only welcome if speaker wasn't ready */
        bsp_haptic_play_async(HAP_CONFIRM);
    }
    ESP_LOGI(TAG, "Boot welcome done (audio=%s, haptic=%s)",
             esp_err_to_name(aud_err), bsp_haptic_is_ready() ? "ready" : "unavailable");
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
    if (bsp_wifi_time_init() != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi/SNTP time init failed; running offline");
    }

    /* Full bus scan after Touch reset and Audio LDO power-up */
    bsp_i2c_scan_result_t scan_res = {0};
    bsp_i2c_scan(&scan_res);

    /* 4. High-Speed 80MHz Native QSPI CO5300 AMOLED + Core 1 LVGL Engine */
    ESP_ERROR_CHECK(bsp_display_init());

    /* 5. Build the product watch face (app_ui), render first frame, then turn on AMOLED brightness.
     * The hardware diagnostic UI (hw_diag_ui) stays in the repo but is not
     * shown by default; re-enable it by calling hw_diag_ui_create() here. */
    if (bsp_display_lock(1000)) {
        app_ui_create();
        lv_refr_now(bsp_display_get_lv_disp());
        bsp_display_unlock();
    }
    bsp_display_set_brightness(85);

    /* Coordinated boot welcome: chime + haptic on the same beat, once the
     * screen is lit. Runs in its own task so the BOOT supervisor below
     * starts immediately. */
    xTaskCreatePinnedToCore(boot_welcome_task, "boot_welcome",
                            4096, NULL, 4, NULL, 0);

    ESP_LOGI(TAG, "TactOrb 1.43C ready! BOOT 1x = home, 2x = switch NFC card, hold 2.5s = reboot.");

    /* Core 0 physical BOOT button supervisor (20ms poll):
     * - Single short press (<2.5s, no 2nd press within 340ms): return to HOME / wake AOD
     * - Double click (2 short presses within 340ms): blind-op NFC CARD 1 <-> CARD 2
     *   (Card 1 = 1 CLICK, Card 2 = DOUBLE CLICK) + open Wallet if awake
     * - Long press >= 2.5s anywhere: hardware failsafe reboot */
    bool prev_pressed = false;
    uint32_t hold_ms = 0;
    uint8_t click_cnt = 0;
    uint32_t click_wait_ms = 0;
    bool nfc_pending = false;
    bsp_nfc_mode_t nfc_target = BSP_NFC_MODE_CARD1;
    TickType_t nfc_start = 0;

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(20));
        bool pressed = bsp_power_boot_is_pressed();

        if (pressed) {
            hold_ms += 20;
            if (hold_ms >= 2500) {
                ESP_LOGW(TAG, "BOOT held 2.5s -> force reboot!");
                bsp_haptic_play_async(HAP_IMPACT);
                bsp_display_set_brightness(0);
                bsp_audio_set_monitor_enabled(false);
                bsp_imu_set_polling(false);
                /* Wait briefly for BOOT release so GPIO0=LOW doesn't stall ROM boot */
                for (int w = 0; w < 50 && bsp_power_boot_is_pressed(); w++) {
                    vTaskDelay(pdMS_TO_TICKS(20));
                }
                vTaskDelay(pdMS_TO_TICKS(40));
                esp_restart();
            }
        } else {
            if (prev_pressed && hold_ms >= 20 && hold_ms < 2500) {
                click_cnt++;
                click_wait_ms = 0;
                if (click_cnt >= 2) {
                    click_cnt = 0;
                    bsp_nfc_status_t nfc = {0};
                    bsp_nfc_get_status(&nfc);
                    bsp_nfc_mode_t next = (nfc.mode == BSP_NFC_MODE_CARD1)
                                          ? BSP_NFC_MODE_CARD2 : BSP_NFC_MODE_CARD1;
                    if (!nfc_pending && bsp_nfc_set_mode(next) == ESP_OK) {
                        nfc_target = next;
                        nfc_start = xTaskGetTickCount();
                        nfc_pending = true;
                        ESP_LOGI(TAG, "BOOT double-click -> NFC switch requested");
                    } else {
                        bsp_haptic_play_async(HAP_ERROR);
                    }
                }
            }
            hold_ms = 0;
            if (click_cnt == 1) {
                click_wait_ms += 20;
                if (click_wait_ms >= 340) {
                    click_cnt = 0;
                    app_ui_request_home();
                    ESP_LOGI(TAG, "BOOT single-click -> home");
                }
            }
        }
        if (nfc_pending) {
            bsp_nfc_status_t status = {0};
            bsp_nfc_get_status(&status);
            if (status.mode == nfc_target) {
                nfc_pending = false;
                bsp_haptic_play_async(nfc_target == BSP_NFC_MODE_CARD1
                                      ? HAP_CONFIRM : BSP_HAPTIC_DOUBLE);
                app_ui_request_wallet();
                ESP_LOGI(TAG, "BOOT NFC switch confirmed");
            } else if ((xTaskGetTickCount() - nfc_start) >= pdMS_TO_TICKS(3000)) {
                nfc_pending = false;
                bsp_haptic_play_async(HAP_ERROR);
                ESP_LOGW(TAG, "BOOT NFC switch timed out");
            }
        }
        prev_pressed = pressed;
    }
}
