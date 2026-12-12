#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BSP_WIFI_STATE_UNCONFIGURED = 0, /* No saved SSID in NVS */
    BSP_WIFI_STATE_CONNECTING,       /* STA connecting to saved AP */
    BSP_WIFI_STATE_CONNECTED,        /* STA got IP */
    BSP_WIFI_STATE_FAILED,           /* STA connect failed / retrying */
    BSP_WIFI_STATE_PORTAL,           /* SoftAP Captive Portal active (TactOrb-Setup) */
} bsp_wifi_state_t;

typedef struct {
    bsp_wifi_state_t state;
    bool has_saved_ssid;
    bool has_hw_rtc;         /* True if PCF85063 (0x51) detected on I2C */
    bool time_synced;        /* True once synced via SNTP, HW RTC, or phone portal */
    uint32_t sync_seq;       /* Increments on every time sync (UI detects jumps) */
    char ssid[33];
    char ip_str[16];
    char status_msg[48];
} bsp_wifi_time_status_t;

/* Initialize TZ (CST-8), probe PCF85063 RTC, init Wi-Fi/netif/SNTP,
 * and auto-connect in background if Wi-Fi credentials exist in NVS. */
esp_err_t bsp_wifi_time_init(void);

/* Start SoftAP ("TactOrb-Setup" @ 192.168.4.1) + Captive Portal DNS + Web UI. */
esp_err_t bsp_wifi_time_start_portal(void);

/* Stop Captive Portal and return to STA mode (reconnecting if saved). */
esp_err_t bsp_wifi_time_stop_portal(void);

/* Trigger an immediate SNTP re-sync (when Wi-Fi is connected). */
esp_err_t bsp_wifi_time_sync_now(void);

/* Erase saved Wi-Fi credentials and disconnect. */
esp_err_t bsp_wifi_time_forget(void);

/* Thread-safe status snapshot for UI. */
void bsp_wifi_time_get_status(bsp_wifi_time_status_t *out);

#ifdef __cplusplus
}
#endif
