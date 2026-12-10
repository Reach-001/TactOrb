#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_psram.h"

#include "lvgl.h"
#include "audio_amp.h"
#include "battery_adc.h"
#include "haptic_lra.h"
#include "round_sim.h"
#include "ui_round_demo.h"

static const char *TAG = "app_main";

void app_main(void)
{
    ESP_LOGI(TAG, "=== ESP32-S3 38mm 466x466 Round Screen Simulator ===");
    if (esp_psram_is_initialized()) {
        ESP_LOGI(TAG, "PSRAM detected: %u MB", (unsigned)(esp_psram_get_size() / (1024 * 1024)));
    } else {
        ESP_LOGE(TAG, "PSRAM not initialized! Check CONFIG_SPIRAM_MODE_OCT=y");
    }

    ESP_ERROR_CHECK(battery_adc_init());
    battery_status_t bat = {0};
    if (battery_adc_read(&bat) == ESP_OK) {
        ESP_LOGI(TAG, "Battery initial reading: %d mV (%u%%, raw=%d, adc=%d mV)",
                 bat.voltage_mv, (unsigned)bat.percent, bat.raw, bat.adc_mv);
    }

    ESP_ERROR_CHECK(round_sim_init());

    /* Initialize ES8311 + FM8002E + iPhone 6 LRA haptic engine */
    if (haptic_lra_init(HAPTIC_LRA_DEFAULT_FREQ_HZ) == ESP_OK) {
        haptic_lra_play(HAPTIC_DOUBLE_CLICK);
    } else {
        ESP_LOGW(TAG, "Haptic LRA init failed; continuing without haptics");
    }

    /* Start in Bezel mode (press BOOT button on GPIO0 to cycle Bezel / Debug / Clean) */
    round_sim_set_mode(ROUND_SIM_MODE_BEZEL);

    /* Create native 466x466 circular demo UI */
    ui_round_demo_create();

    ESP_LOGI(TAG, "Simulator running. Press BOOT (GPIO0) to switch Bezel / Debug / Clean mode.");

    while (1) {
        uint32_t delay_ms = lv_timer_handler();
        round_sim_poll();
        if (delay_ms < 5) {
            delay_ms = 5;
        } else if (delay_ms > 20) {
            delay_ms = 20;
        }
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }
}
