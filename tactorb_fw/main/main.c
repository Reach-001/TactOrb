#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_heap_caps.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "lvgl.h"

#include "bsp_audio.h"
#include "bsp_ai.h"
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
#include "app_ui_aura.h"

static const char *TAG = "tactorb_main";

/* Low-battery guard thresholds (mV) and boot surge staggering */
#define LOW_BAT_PRESENT_MV          1500 /* <1.5V -> no battery attached (USB-only bench mode) */
#define LOW_BAT_MAG_TRICKLE_MV      3200 /* <3.2V on TP4054-only -> deep sleep for trickle recovery */
#define LOW_BAT_DISCHRG_CUTOFF_MV   3400 /* <3.4V without charger -> deep sleep to prevent loop */
#define LOW_BAT_CHG_ENTER_MV        3500 /* <3.5V while charging -> dim pre-charge guard */
#define LOW_BAT_CHG_EXIT_MV         3650 /* >=3.65V (hysteresis) -> resume full boot */
#define LOW_BAT_QUIET_BOOT_MV       3550 /* <3.55V -> skip boot chime/haptic */
#define WIFI_DEFER_AFTER_WELCOME_MS 350  /* start Wi-Fi RF after welcome sound+haptic settle */

static volatile bool s_boot_welcome_done = false;
static volatile TickType_t s_boot_welcome_done_tick = 0;

static void read_power_state(bsp_battery_info_t *bat, bool *mag_chg)
{
    if (bat) {
        memset(bat, 0, sizeof(*bat));
        bsp_power_read_battery(bat);
    }
    if (mag_chg) {
        *mag_chg = false;
        if (bsp_ioexp_is_ready()) {
            bsp_ioexp_status_t io = {0};
            if (bsp_ioexp_read_status(&io) == ESP_OK && io.ready) {
                *mag_chg = io.mag_charging;
            }
        }
    }
}

static void enter_low_bat_deep_sleep(uint32_t wake_sec, const char *reason)
{
    ESP_LOGW(TAG, "Low-battery deep sleep (%lus): %s", (unsigned long)wake_sec, reason);
    if (bsp_display_get_lv_disp() != NULL) {
        bsp_display_sleep();
    }
    bsp_power_set_led(false);
    rtc_gpio_pullup_en(BSP_BOOT_BTN_PIN);
    rtc_gpio_pulldown_dis(BSP_BOOT_BTN_PIN);
    esp_sleep_enable_timer_wakeup((uint64_t)wake_sec * 1000000ULL);
    esp_sleep_enable_ext0_wakeup(BSP_BOOT_BTN_PIN, 0);
    vTaskDelay(pdMS_TO_TICKS(60));
    esp_deep_sleep_start();
}

/* Pre-charge guard: when battery is deeply depleted, keep Wi-Fi / Audio / LRA /
 * IMU completely off so TP4054 (37mA trickle / 370mA CC) or ETA6098 (200mA) can
 * lift VBAT safely to 3.65V without triggering brownout reboot loops. */
static void low_battery_boot_guard(bsp_battery_info_t *bat, bool *mag_chg)
{
    if (bat->voltage_mv < LOW_BAT_PRESENT_MV) {
        ESP_LOGW(TAG, "No battery detected (%d mV < %d mV); bypassing low-battery guard",
                 bat->voltage_mv, LOW_BAT_PRESENT_MV);
        return;
    }

    bool any_chg = bat->charging || *mag_chg;
    if (!any_chg && bat->voltage_mv < LOW_BAT_DISCHRG_CUTOFF_MV) {
        /* Subtle 2-blink LED cue before sleeping so the user sees it is depleted */
        for (int i = 0; i < 2; i++) {
            bsp_power_set_led(true);
            vTaskDelay(pdMS_TO_TICKS(80));
            bsp_power_set_led(false);
            vTaskDelay(pdMS_TO_TICKS(120));
        }
        enter_low_bat_deep_sleep(20, "critical battery without charger");
    }

    if (!bat->charging && *mag_chg && bat->voltage_mv < LOW_BAT_MAG_TRICKLE_MV) {
        enter_low_bat_deep_sleep(5, "ultra-low VBAT on magnetic charger (TP4054 trickle)");
    }

    if (!any_chg || bat->voltage_mv >= LOW_BAT_CHG_ENTER_MV) {
        return;
    }

    ESP_LOGW(TAG, "Entering low-battery pre-charge guard (%d mV -> %d mV, %s)",
             bat->voltage_mv, LOW_BAT_CHG_EXIT_MV,
             bat->charging ? "Type-C" : "Magnetic Dock");

    /* Pure-black OLED screen at 12% brightness draws <10 mA while showing progress */
    lv_obj_t *root = NULL;
    lv_obj_t *arc = NULL;
    lv_obj_t *lbl_v = NULL;
    lv_obj_t *lbl_src = NULL;
    if (bsp_display_init() == ESP_OK && bsp_display_lock(1000)) {
        lv_obj_t *scr = lv_scr_act();
        root = lv_obj_create(scr);
        lv_obj_remove_style_all(root);
        lv_obj_set_size(root, BSP_LCD_H_RES, BSP_LCD_V_RES);
        lv_obj_set_style_bg_color(root, lv_color_hex(0x000000), 0);
        lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);

        arc = lv_arc_create(root);
        lv_obj_set_size(arc, 400, 400);
        lv_obj_center(arc);
        lv_arc_set_rotation(arc, 270);
        lv_arc_set_bg_angles(arc, 0, 360);
        lv_arc_set_range(arc, 3000, LOW_BAT_CHG_EXIT_MV);
        lv_arc_set_value(arc, bat->voltage_mv < 3000 ? 3000 : bat->voltage_mv);
        lv_obj_set_style_arc_width(arc, 5, LV_PART_MAIN);
        lv_obj_set_style_arc_color(arc, lv_color_hex(0x1C2024), LV_PART_MAIN);
        lv_obj_set_style_arc_width(arc, 6, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(arc, lv_color_hex(0x8BC34A), LV_PART_INDICATOR);
        lv_obj_set_style_arc_rounded(arc, true, LV_PART_INDICATOR);
        lv_obj_set_style_bg_opa(arc, LV_OPA_TRANSP, LV_PART_KNOB);
        lv_obj_clear_flag(arc, LV_OBJ_FLAG_CLICKABLE);

        lbl_v = lv_label_create(root);
        lv_obj_set_style_text_font(lbl_v, &lv_font_montserrat_48, 0);
        lv_obj_set_style_text_color(lbl_v, lv_color_hex(0xE6EAEF), 0);
        lv_obj_align(lbl_v, LV_ALIGN_CENTER, 0, -18);

        lbl_src = lv_label_create(root);
        lv_obj_set_style_text_font(lbl_src, &lv_font_montserrat_18, 0);
        lv_obj_set_style_text_color(lbl_src, lv_color_hex(0x8BC34A), 0);
        lv_obj_align(lbl_src, LV_ALIGN_CENTER, 0, 36);

        lv_obj_t *lbl_hint = lv_label_create(root);
        lv_obj_set_style_text_font(lbl_hint, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(lbl_hint, lv_color_hex(0x6E7681), 0);
        lv_label_set_text_fmt(lbl_hint, "Pre-charging to %.2f V",
                              (double)LOW_BAT_CHG_EXIT_MV / 1000.0);
        lv_obj_align(lbl_hint, LV_ALIGN_CENTER, 0, 72);

        char vbuf[16];
        snprintf(vbuf, sizeof(vbuf), "%d.%02d V",
                 bat->voltage_mv / 1000, (bat->voltage_mv % 1000) / 10);
        lv_label_set_text(lbl_v, vbuf);
        lv_label_set_text(lbl_src, bat->charging ? "LOW BAT - USB-C" : "LOW BAT - DOCK");
        lv_refr_now(bsp_display_get_lv_disp());
        bsp_display_unlock();
        bsp_display_set_brightness(12);
    }

    uint32_t sec_cnt = 0;
    uint32_t boot_hold_ms = 0;
    int ready_streak = 0;
    int unplug_streak = 0;

    while (1) {
        for (int s = 0; s < 10; s++) {
            vTaskDelay(pdMS_TO_TICKS(100));
            if (bsp_power_boot_is_pressed()) {
                boot_hold_ms += 100;
                if (boot_hold_ms >= 2500) {
                    ESP_LOGW(TAG, "BOOT held 2.5s in pre-charge guard -> reboot");
                    if (bsp_display_get_lv_disp()) bsp_display_set_brightness(0);
                    while (bsp_power_boot_is_pressed()) {
                        vTaskDelay(pdMS_TO_TICKS(20));
                    }
                    vTaskDelay(pdMS_TO_TICKS(40));
                    esp_restart();
                }
            } else {
                boot_hold_ms = 0;
            }
        }

        sec_cnt++;
        read_power_state(bat, mag_chg);
        any_chg = bat->charging || *mag_chg;

        if (!bat->charging && *mag_chg && bat->voltage_mv >= LOW_BAT_PRESENT_MV &&
            bat->voltage_mv < LOW_BAT_MAG_TRICKLE_MV) {
            enter_low_bat_deep_sleep(5, "VBAT dropped into magnetic trickle zone");
        }

        if (!any_chg) {
            unplug_streak++;
            if (unplug_streak >= 3) {
                if (bat->voltage_mv >= LOW_BAT_PRESENT_MV &&
                    bat->voltage_mv < LOW_BAT_DISCHRG_CUTOFF_MV + 50) {
                    enter_low_bat_deep_sleep(20, "charger removed while battery still depleted");
                }
                break;
            }
        } else {
            unplug_streak = 0;
        }

        if (bat->voltage_mv >= LOW_BAT_CHG_EXIT_MV || bat->voltage_mv < LOW_BAT_PRESENT_MV) {
            ready_streak++;
            if (ready_streak >= 2) {
                break;
            }
        } else {
            ready_streak = 0;
        }

        if ((sec_cnt % 2) == 0) {
            ESP_LOGI(TAG, "Pre-charge: %d mV (%u%%) -> %d mV [%s]",
                     bat->voltage_mv, (unsigned)bat->percent, LOW_BAT_CHG_EXIT_MV,
                     bat->charging ? "Type-C" : (*mag_chg ? "Mag" : "Unplugged"));
        }

        if (root && bsp_display_lock(200)) {
            int clamped = bat->voltage_mv;
            if (clamped < 3000) clamped = 3000;
            if (clamped > LOW_BAT_CHG_EXIT_MV) clamped = LOW_BAT_CHG_EXIT_MV;
            lv_arc_set_value(arc, clamped);
            char vbuf[16];
            snprintf(vbuf, sizeof(vbuf), "%d.%02d V",
                     bat->voltage_mv / 1000, (bat->voltage_mv % 1000) / 10);
            lv_label_set_text(lbl_v, vbuf);
            lv_label_set_text(lbl_src,
                              bat->charging ? "LOW BAT - USB-C"
                                            : (*mag_chg ? "LOW BAT - DOCK" : "UNPLUGGED"));
            bsp_display_unlock();
        }
    }

    if (root) {
        bsp_display_set_brightness(0);
        if (bsp_display_lock(500)) {
            lv_obj_del(root);
            bsp_display_unlock();
        }
    }
    ESP_LOGI(TAG, "Pre-charge guard released at %d mV (%u%%) -> resuming full boot",
             bat->voltage_mv, (unsigned)bat->percent);
}

/* Apple-style boot welcome: the 3-note chime (C5 -> E5 -> G5) and the
 * haptic land on the same beat - a light TICK on each of the first two
 * notes, a firm CLICK on the final note, like one gesture. The haptic
 * is queued just before each note's audio starts, so sound and touch
 * coincide within a few ms. Waits for a first-boot F0 calibration to
 * finish first, so the beats are never swallowed by detection. */
static void boot_welcome_play(void)
{
    bsp_battery_info_t bat = {0};
    if (bsp_power_read_battery(&bat) == ESP_OK &&
        bat.voltage_mv >= LOW_BAT_PRESENT_MV && bat.voltage_mv < LOW_BAT_QUIET_BOOT_MV) {
        ESP_LOGW(TAG, "Skipping boot welcome chime/haptic at low VBAT (%d mV)", bat.voltage_mv);
        s_boot_welcome_done_tick = xTaskGetTickCount();
        s_boot_welcome_done = true;
        return;
    }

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
    s_boot_welcome_done_tick = xTaskGetTickCount();
    s_boot_welcome_done = true;
}

static void boot_welcome_task(void *arg)
{
    (void)arg;
    boot_welcome_play();
    vTaskDelete(NULL);
}

static void wifi_init_task(void *arg)
{
    (void)arg;
    if (bsp_wifi_time_init() != ESP_OK) {
        ESP_LOGW(TAG, "Deferred Wi-Fi/SNTP init failed; running offline");
    }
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

    /* 2. Power, Battery ADC, Charging Status, Early I2C + IOExp (keeps AW/NFC off) */
    ESP_ERROR_CHECK(bsp_power_init());
    ESP_ERROR_CHECK(bsp_i2c_init());
    bsp_ioexp_init();

    bsp_battery_info_t bat = {0};
    bool mag_charging = false;
    read_power_state(&bat, &mag_charging);
    ESP_LOGI(TAG, "Battery: %d mV (%u%%) [TypeC=%s, Mag=%s]",
             bat.voltage_mv, (unsigned)bat.percent,
             bat.charging ? "CHG" : "OFF",
             mag_charging ? "CHG" : "OFF");

    bool any_chg = bat.charging || mag_charging;
    bool will_guard = (bat.voltage_mv >= LOW_BAT_PRESENT_MV) &&
                      ((!any_chg && bat.voltage_mv < LOW_BAT_DISCHRG_CUTOFF_MV) ||
                       (any_chg && bat.voltage_mv < LOW_BAT_CHG_ENTER_MV));
    bsp_power_record_boot_diag(bat.voltage_mv, bat.charging, mag_charging, will_guard, NULL);

    /* Low-battery pre-charge / deep-sleep guard BEFORE enabling high-draw peripherals */
    low_battery_boot_guard(&bat, &mag_charging);

    /* 3. Touch + Audio + IMU + NFC + Haptic + Zero-RF Time/Wi-Fi Prep
     * (Wi-Fi radio starts AFTER boot welcome chime/haptic settle to avoid peak overlap) */
    if (bsp_touch_init() != ESP_OK) {
        ESP_LOGW(TAG, "Touch init failed; UI will run display-only");
    }
    if (bsp_audio_init() != ESP_OK) {
        ESP_LOGW(TAG, "Audio init failed; continuing without codec");
    }
    bsp_imu_init();
    bsp_nfc_init();
    bsp_haptic_init();
    bsp_wifi_time_prepare();
    if (bsp_ai_init() != ESP_OK) {
        ESP_LOGW(TAG, "AI init failed; continuing without XiaoZhi");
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
    if (xTaskCreatePinnedToCore(boot_welcome_task, "boot_welcome",
                                4096, NULL, 4, NULL, 0) != pdPASS) {
        // 内部 RAM 不足时复用主任务栈，提示音结束后再轮询按键。
        ESP_LOGW(TAG, "Boot welcome task creation failed, largest internal block=%u, using main",
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        boot_welcome_play();
    }

    ESP_LOGI(TAG, "Heap ready: internal=%u KB (largest=%u KB, min=%u KB), psram=%u KB",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024),
             (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024),
             (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    ESP_LOGI(TAG, "TactOrb 1.43C ready! BOOT 1x = home / AI (on awake home), 2x = switch NFC card, hold 2.5s = reboot.");

    /* Core 0 physical BOOT button supervisor (20ms poll):
     * - Single short press (<=600ms, no 2nd press within 260ms; instant in AOD/Aura): HOME / AI
     * - Double click (2 short presses within 260ms): blind-op NFC CARD 1 <-> CARD 2
     *   (Card 1 = 1 CLICK, Card 2 = DOUBLE CLICK) + open Wallet if awake
     * - Long press >= 2.5s anywhere: hardware failsafe reboot (waits for release) */
    bool prev_pressed = false;
    uint32_t hold_ms = 0;
    uint8_t click_cnt = 0;
    uint32_t click_wait_ms = 0;
    bool nfc_pending = false;
    bool nfc_haptic_pending = false;
    TickType_t nfc_haptic_due_tick = 0;
    bsp_haptic_effect_t nfc_haptic_fx = HAP_IMPACT;
    bool wifi_started = false;
    bsp_nfc_mode_t nfc_target = BSP_NFC_MODE_CARD1;
    uint32_t nfc_req_seq = 0;
    TickType_t nfc_start = 0;

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(20));

        /* Stagger Wi-Fi RF calibration/scan until after boot welcome audio+haptic finish
         * (runs in its own one-shot task so the 20ms BOOT loop is never stalled) */
        if (!wifi_started && s_boot_welcome_done &&
            (xTaskGetTickCount() - s_boot_welcome_done_tick) >= pdMS_TO_TICKS(WIFI_DEFER_AFTER_WELCOME_MS)) {
            wifi_started = true;
            if (xTaskCreatePinnedToCore(wifi_init_task, "wifi_init",
                                        4096, NULL, 4, NULL, 0) != pdPASS) {
                if (bsp_wifi_time_init() != ESP_OK) {
                    ESP_LOGW(TAG, "Deferred Wi-Fi/SNTP init failed; running offline");
                }
            }
        }

        bool pressed = bsp_power_boot_is_pressed();

        if (pressed) {
            hold_ms += 20;
            if (hold_ms >= 2500) {
                ESP_LOGW(TAG, "BOOT held 2.5s -> force reboot!");
                bsp_haptic_play_async(HAP_IMPACT);
                bsp_display_set_brightness(0);
                bsp_audio_set_monitor_enabled(false);
                bsp_imu_set_polling(false);
                /* Wait until BOOT is released so GPIO0=LOW never enters ROM download mode */
                while (bsp_power_boot_is_pressed()) {
                    vTaskDelay(pdMS_TO_TICKS(20));
                }
                vTaskDelay(pdMS_TO_TICKS(40));
                esp_restart();
            }
        } else {
            if (prev_pressed) {
                if (hold_ms >= 20 && hold_ms <= 600) {
                    click_cnt++;
                    click_wait_ms = 0;
                    if (click_cnt == 1 && (app_ui_is_ambient() || app_ui_aura_is_active())) {
                        /* Instant single-click response in AOD or active Aura (no 260ms lag) */
                        click_cnt = 0;
                        app_ui_request_home();
                        ESP_LOGI(TAG, "BOOT single-click (instant AOD/Aura) -> home");
                    } else if (click_cnt >= 2) {
                        click_cnt = 0;
                        bsp_nfc_status_t nfc = {0};
                        bsp_nfc_get_status(&nfc);
                        bsp_nfc_mode_t next = (nfc.mode == BSP_NFC_MODE_CARD1)
                                              ? BSP_NFC_MODE_CARD2 : BSP_NFC_MODE_CARD1;
                        if (!nfc_pending && bsp_nfc_set_mode(next) == ESP_OK) {
                            bsp_nfc_get_status(&nfc);
                            nfc_target = next;
                            nfc_req_seq = nfc.req_seq;
                            nfc_start = xTaskGetTickCount();
                            nfc_pending = true;
                            ESP_LOGI(TAG, "BOOT double-click -> NFC switch requested (mode=%d seq=%lu)",
                                     (int)next, (unsigned long)nfc_req_seq);
                        } else {
                            bsp_haptic_play_async(HAP_ERROR);
                        }
                    }
                } else if (hold_ms > 600) {
                    /* Aborted long-press (600ms..2500ms): cancel any pending click sequence */
                    click_cnt = 0;
                    click_wait_ms = 0;
                }
            }
            hold_ms = 0;
            if (click_cnt == 1) {
                click_wait_ms += 20;
                if (click_wait_ms >= 260) {
                    click_cnt = 0;
                    app_ui_request_home();
                    ESP_LOGI(TAG, "BOOT single-click -> home");
                }
            }
        }
        if (nfc_haptic_pending &&
            (int32_t)(xTaskGetTickCount() - nfc_haptic_due_tick) >= 0) {
            nfc_haptic_pending = false;
            bsp_haptic_play_async(nfc_haptic_fx);
        }
        if (nfc_pending) {
            bsp_nfc_status_t status = {0};
            bsp_nfc_get_status(&status);
            if (status.done_seq >= nfc_req_seq) {
                nfc_pending = false;
                if (status.mode == nfc_target && status.state == BSP_NFC_STATE_PASSIVE) {
                    app_ui_request_wallet();
                    /* Non-blocking 45ms settle after mechanical BOOT button release so the haptic
                     * cue is never masked by fingertip switch rebound:
                     * Card 1 = 1 firm THUMP; Card 2 = 2 clearly spaced (115ms) full CLICKs. */
                    nfc_haptic_fx = (nfc_target == BSP_NFC_MODE_CARD1)
                                    ? HAP_IMPACT : BSP_HAPTIC_DOUBLE;
                    nfc_haptic_due_tick = xTaskGetTickCount() + pdMS_TO_TICKS(45);
                    nfc_haptic_pending = true;
                    ESP_LOGI(TAG, "BOOT NFC switch confirmed (mode=%d seq=%lu)",
                             (int)nfc_target, (unsigned long)status.done_seq);
                } else {
                    bsp_haptic_play_async(HAP_ERROR);
                    ESP_LOGW(TAG, "BOOT NFC switch failed (state=%d)", (int)status.state);
                }
            } else if ((xTaskGetTickCount() - nfc_start) >= pdMS_TO_TICKS(3000)) {
                nfc_pending = false;
                bsp_haptic_play_async(HAP_ERROR);
                ESP_LOGW(TAG, "BOOT NFC switch timed out");
            }
        }
        prev_pressed = pressed;
    }
}
