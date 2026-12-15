#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BSP_WIFI_SAVED_MAX 8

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
    uint8_t saved_count;     /* Number of remembered Wi-Fi networks in NVS (0..BSP_WIFI_SAVED_MAX) */
    bool has_hw_rtc;         /* True if PCF85063 (0x51) detected on I2C */
    bool time_synced;        /* True once synced via SNTP, HW RTC, or phone portal */
    uint32_t sync_seq;       /* Increments on every time sync (UI detects jumps) */
    char ssid[33];
    char ip_str[16];
    char status_msg[48];
} bsp_wifi_time_status_t;

/* Zero-RF early setup: configure TZ (CST-8), probe optional PCF85063 RTC,
 * and load saved Wi-Fi credentials from NVS without turning on the radio.
 * Call before UI creation so the clock and Wi-Fi status are ready while
 * deferring the Wi-Fi RF peak until after boot welcome completes. */
esp_err_t bsp_wifi_time_prepare(void);

/* Initialize Wi-Fi/netif/SNTP (calling bsp_wifi_time_prepare() if needed)
 * and auto-connect in background if Wi-Fi credentials exist in NVS.
 * Thread-safe and idempotent. */
esp_err_t bsp_wifi_time_init(void);

/* Start SoftAP ("TactOrb-Setup" @ 192.168.4.1) + Captive Portal DNS + Web UI. */
esp_err_t bsp_wifi_time_start_portal(void);

/* Asynchronously stop Captive Portal and return to STA mode (reconnecting if saved). */
esp_err_t bsp_wifi_time_stop_portal(void);

/* Trigger an immediate SNTP re-sync (when Wi-Fi is connected). */
esp_err_t bsp_wifi_time_sync_now(void);

/* Erase active (or all) saved Wi-Fi credentials and disconnect. */
esp_err_t bsp_wifi_time_forget(void);

/* Multi-Wi-Fi keyring helpers (thread-safe). */
size_t bsp_wifi_time_get_saved_count(void);
bool bsp_wifi_time_get_saved_ssid(size_t idx, char *out_ssid, size_t out_sz);
esp_err_t bsp_wifi_time_connect_saved(size_t idx);
esp_err_t bsp_wifi_time_forget_ssid(const char *ssid);

/* Thread-safe status snapshot for UI. */
void bsp_wifi_time_get_status(bsp_wifi_time_status_t *out);

#ifdef __cplusplus
}
#endif
