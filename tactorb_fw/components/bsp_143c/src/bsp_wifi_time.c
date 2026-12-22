#include "bsp_wifi_time.h"
#include "bsp_ai.h"
#include "bsp_i2c.h"
#include "bsp_pins.h"
#include "bsp_power.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "bsp_wifi_time";

#define PCF85063_ADDR       0x51
#define WIFI_NVS_NS         "wifi_cfg"
#define WIFI_NVS_KEY_SSID   "ssid"
#define WIFI_NVS_KEY_PASS   "pass"
#define WIFI_NVS_KEY_RING   "nets_v1"
#define PORTAL_AP_SSID      "TactOrb-Setup"
#define MIN_VALID_EPOCH     1735689600LL /* 2025-01-01 00:00:00 UTC */

typedef struct {
    char ssid[33];
    char pass[65];
} wifi_cred_t;

typedef struct {
    uint8_t count;
    uint8_t active_idx;
    wifi_cred_t items[BSP_WIFI_SAVED_MAX];
} wifi_keyring_t;

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static bsp_wifi_time_status_t s_st = {
    .state = BSP_WIFI_STATE_UNCONFIGURED,
    .status_msg = "未配置",
};

static bool s_prepared = false;
static bool s_inited = false;
static SemaphoreHandle_t s_init_mu = NULL;
static bool s_sntp_started = false;
static wifi_keyring_t s_ring = {0};
static char s_saved_ssid[33] = {0};
static char s_saved_pass[65] = {0};
static int s_retry_cnt = 0;
static bool s_roam_scan_active = false;
static bool s_roam_tried = false;

static esp_netif_t *s_sta_netif = NULL;
static esp_netif_t *s_ap_netif = NULL;
static httpd_handle_t s_httpd = NULL;
static SemaphoreHandle_t s_portal_mu = NULL;
static SemaphoreHandle_t s_sntp_mu = NULL;
static volatile bool s_dns_run = false;
static volatile TaskHandle_t s_dns_task = NULL;
static bool s_stop_pending;
static int64_t s_stop_at_us;
static i2c_master_dev_handle_t s_rtc_dev = NULL;

/* ================= PCF85063 Hardware RTC (optional @ 0x51) ================= */

static uint8_t bcd2dec(uint8_t v) { return (uint8_t)(((v >> 4) * 10) + (v & 0x0F)); }
static uint8_t dec2bcd(uint8_t v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }

static void hw_rtc_probe_and_load(void)
{
    i2c_master_bus_handle_t bus = bsp_i2c_get_bus();
    if (!bus) return;
    if (i2c_master_probe(bus, PCF85063_ADDR, 25) != ESP_OK) return;

    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = PCF85063_ADDR,
        .scl_speed_hz = BSP_I2C_FREQ_HZ,
    };
    if (i2c_master_bus_add_device(bus, &cfg, &s_rtc_dev) != ESP_OK) return;

    portENTER_CRITICAL(&s_lock);
    s_st.has_hw_rtc = true;
    portEXIT_CRITICAL(&s_lock);
    ESP_LOGI(TAG, "PCF85063 hardware RTC detected @ 0x51");

    uint8_t reg = 0x04;
    uint8_t raw[7] = {0};
    if (i2c_master_transmit_receive(s_rtc_dev, &reg, 1, raw, sizeof(raw), 50) != ESP_OK) {
        return;
    }
    if (raw[0] & 0x80) {
        ESP_LOGW(TAG, "PCF85063 OS flag set (clock lost power); waiting for sync");
        return;
    }
    struct tm tmv = {0};
    tmv.tm_sec  = bcd2dec(raw[0] & 0x7F);
    tmv.tm_min  = bcd2dec(raw[1] & 0x7F);
    tmv.tm_hour = bcd2dec(raw[2] & 0x3F);
    tmv.tm_mday = bcd2dec(raw[3] & 0x3F);
    tmv.tm_wday = raw[4] & 0x07;
    tmv.tm_mon  = bcd2dec(raw[5] & 0x1F) - 1;
    tmv.tm_year = bcd2dec(raw[6]) + 100; /* 2000 + yy -> years since 1900 */
    if (tmv.tm_year + 1900 < 2025 || tmv.tm_year + 1900 > 2099) return;

    time_t t = mktime(&tmv);
    if (t >= MIN_VALID_EPOCH) {
        struct timeval tv = { .tv_sec = t, .tv_usec = 0 };
        settimeofday(&tv, NULL);
        portENTER_CRITICAL(&s_lock);
        s_st.time_synced = true;
        s_st.sync_seq++;
        portEXIT_CRITICAL(&s_lock);
        ESP_LOGI(TAG, "System clock loaded from PCF85063: %04d-%02d-%02d %02d:%02d:%02d",
                 tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                 tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    }
}

static void hw_rtc_save_now(void)
{
    if (!s_rtc_dev) return;
    time_t now = time(NULL);
    if (now < MIN_VALID_EPOCH) return;
    struct tm tmv;
    localtime_r(&now, &tmv);
    if (tmv.tm_year < 100) return;

    uint8_t buf[8];
    buf[0] = 0x04;
    buf[1] = dec2bcd((uint8_t)tmv.tm_sec) & 0x7F; /* clear OS bit */
    buf[2] = dec2bcd((uint8_t)tmv.tm_min);
    buf[3] = dec2bcd((uint8_t)tmv.tm_hour);
    buf[4] = dec2bcd((uint8_t)tmv.tm_mday);
    buf[5] = (uint8_t)(tmv.tm_wday & 0x07);
    buf[6] = dec2bcd((uint8_t)(tmv.tm_mon + 1));
    buf[7] = dec2bcd((uint8_t)(tmv.tm_year - 100));
    if (i2c_master_transmit(s_rtc_dev, buf, sizeof(buf), 50) == ESP_OK) {
        ESP_LOGI(TAG, "Saved synced time to PCF85063 RTC");
    }
}

/* ================= NVS Multi-Wi-Fi Keyring ================= */

static void ring_sync_active_locked(void)
{
    if (s_ring.count == 0) {
        s_ring.active_idx = 0;
        s_saved_ssid[0] = '\0';
        s_saved_pass[0] = '\0';
        s_st.has_saved_ssid = false;
        s_st.saved_count = 0;
        s_st.ssid[0] = '\0';
        return;
    }
    if (s_ring.active_idx >= s_ring.count) s_ring.active_idx = 0;
    snprintf(s_saved_ssid, sizeof(s_saved_ssid), "%s", s_ring.items[s_ring.active_idx].ssid);
    snprintf(s_saved_pass, sizeof(s_saved_pass), "%s", s_ring.items[s_ring.active_idx].pass);
    s_st.has_saved_ssid = (s_saved_ssid[0] != '\0');
    s_st.saved_count = s_ring.count;
    snprintf(s_st.ssid, sizeof(s_st.ssid), "%s", s_saved_ssid);
}

static bool s_ring_writing;

static void ring_release(wifi_keyring_t *snap)
{
    portENTER_CRITICAL(&s_lock);
    s_ring_writing = false;
    portEXIT_CRITICAL(&s_lock);
    free(snap);
}

static wifi_keyring_t *ring_snapshot(void)
{
    wifi_keyring_t *snap = malloc(sizeof(*snap));
    if (snap) {
        portENTER_CRITICAL(&s_lock);
        if (s_ring_writing) {
            portEXIT_CRITICAL(&s_lock);
            free(snap);
            return NULL;
        }
        s_ring_writing = true;
        *snap = s_ring;
        portEXIT_CRITICAL(&s_lock);
    }
    return snap;
}

static esp_err_t ring_store(wifi_keyring_t *snap, bool publish)
{
    if (!snap) return ESP_ERR_NO_MEM;
    nvs_handle_t h;
    esp_err_t err = nvs_open(WIFI_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ring_release(snap);
        return err;
    }
    err = nvs_set_blob(h, WIFI_NVS_KEY_RING, snap, sizeof(*snap));
    if (err == ESP_OK && snap->count > 0 && snap->active_idx < snap->count) {
        /* Mirror active network into legacy keys for backward compatibility */
        nvs_set_str(h, WIFI_NVS_KEY_SSID, snap->items[snap->active_idx].ssid);
        nvs_set_str(h, WIFI_NVS_KEY_PASS, snap->items[snap->active_idx].pass);
    } else if (err == ESP_OK && snap->count == 0) {
        nvs_erase_key(h, WIFI_NVS_KEY_SSID);
        nvs_erase_key(h, WIFI_NVS_KEY_PASS);
    }
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err == ESP_OK && publish) {
        portENTER_CRITICAL(&s_lock);
        s_ring = *snap;
        ring_sync_active_locked();
        portEXIT_CRITICAL(&s_lock);
    }
    ring_release(snap);
    return err;
}

static void nvs_load_creds(void)
{
    memset(&s_ring, 0, sizeof(s_ring));
    nvs_handle_t h;
    bool migrated = false;
    if (nvs_open(WIFI_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t blen = sizeof(s_ring);
        if (nvs_get_blob(h, WIFI_NVS_KEY_RING, &s_ring, &blen) == ESP_OK &&
            blen == sizeof(s_ring) && s_ring.count <= BSP_WIFI_SAVED_MAX) {
            /* Loaded multi-network keyring */
        } else {
            memset(&s_ring, 0, sizeof(s_ring));
            char old_ssid[33] = {0}, old_pass[65] = {0};
            size_t slen = sizeof(old_ssid), plen = sizeof(old_pass);
            if (nvs_get_str(h, WIFI_NVS_KEY_SSID, old_ssid, &slen) == ESP_OK && old_ssid[0]) {
                if (nvs_get_str(h, WIFI_NVS_KEY_PASS, old_pass, &plen) != ESP_OK) old_pass[0] = '\0';
                snprintf(s_ring.items[0].ssid, sizeof(s_ring.items[0].ssid), "%s", old_ssid);
                snprintf(s_ring.items[0].pass, sizeof(s_ring.items[0].pass), "%s", old_pass);
                s_ring.count = 1;
                s_ring.active_idx = 0;
                migrated = true;
            }
        }
        nvs_close(h);
    }

    portENTER_CRITICAL(&s_lock);
    ring_sync_active_locked();
    portEXIT_CRITICAL(&s_lock);

    if (migrated) {
        ring_store(ring_snapshot(), false);
        ESP_LOGI(TAG, "Migrated legacy Wi-Fi '%s' into multi-network keyring", s_saved_ssid);
    }
}

/* Upsert SSID into keyring at index 0 (MRU). If pass == NULL and SSID exists, keep saved password. */
static esp_err_t nvs_save_creds(const char *ssid, const char *pass)
{
    if (!ssid || !ssid[0]) return ESP_ERR_INVALID_ARG;

    wifi_keyring_t *next = ring_snapshot();
    if (!next) return ESP_ERR_NO_MEM;
    int found = -1;
    for (int i = 0; i < (int)next->count; i++) {
        if (strcmp(next->items[i].ssid, ssid) == 0) {
            found = i;
            break;
        }
    }

    wifi_cred_t entry = {0};
    snprintf(entry.ssid, sizeof(entry.ssid), "%s", ssid);
    if (pass != NULL) {
        snprintf(entry.pass, sizeof(entry.pass), "%s", pass);
    } else if (found >= 0) {
        snprintf(entry.pass, sizeof(entry.pass), "%s", next->items[found].pass);
    }

    if (found >= 0) {
        for (int i = found; i > 0; i--) {
            next->items[i] = next->items[i - 1];
        }
        next->items[0] = entry;
    } else {
        int move = (next->count < BSP_WIFI_SAVED_MAX) ? (int)next->count : (BSP_WIFI_SAVED_MAX - 1);
        for (int i = move; i > 0; i--) {
            next->items[i] = next->items[i - 1];
        }
        next->items[0] = entry;
        if (next->count < BSP_WIFI_SAVED_MAX) next->count++;
    }
    next->active_idx = 0;
    return ring_store(next, true);
}

static bool ring_has_ssid(const char *ssid)
{
    if (!ssid || !ssid[0]) return false;
    bool found = false;
    portENTER_CRITICAL(&s_lock);
    for (int i = 0; i < (int)s_ring.count; i++) {
        if (strcmp(s_ring.items[i].ssid, ssid) == 0) {
            found = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_lock);
    return found;
}

static void ring_promote_active_to_mru(void)
{
    bool changed = false;
    portENTER_CRITICAL(&s_lock);
    if (s_ring.count > 1 && s_ring.active_idx > 0 && s_ring.active_idx < s_ring.count) {
        wifi_cred_t cur = s_ring.items[s_ring.active_idx];
        for (int i = s_ring.active_idx; i > 0; i--) {
            s_ring.items[i] = s_ring.items[i - 1];
        }
        s_ring.items[0] = cur;
        s_ring.active_idx = 0;
        ring_sync_active_locked();
        changed = true;
    }
    portEXIT_CRITICAL(&s_lock);
    if (changed) ring_store(ring_snapshot(), false);
}

/* ================= SNTP Time Sync ================= */

static void sntp_sync_cb(struct timeval *tv)
{
    (void)tv;
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    ESP_LOGI(TAG, "SNTP time synced: %04d-%02d-%02d %02d:%02d:%02d CST",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
             tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    portENTER_CRITICAL(&s_lock);
    s_st.time_synced = true;
    s_st.sync_seq++;
    if (s_st.state == BSP_WIFI_STATE_CONNECTED) {
        snprintf(s_st.status_msg, sizeof(s_st.status_msg), "已连接");
    }
    portEXIT_CRITICAL(&s_lock);
    hw_rtc_save_now();
}

static void sntp_start_or_restart(void)
{
    if (s_sntp_mu && xSemaphoreTake(s_sntp_mu, pdMS_TO_TICKS(500)) != pdTRUE) {
        return;
    }
    if (s_sntp_started) {
        esp_netif_sntp_deinit();
        s_sntp_started = false;
    }
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("ntp.aliyun.com");
    cfg.sync_cb = sntp_sync_cb;
    cfg.smooth_sync = false;
#if CONFIG_LWIP_SNTP_MAX_SERVERS >= 2
    cfg.num_of_servers = 2;
    cfg.servers[1] = "cn.pool.ntp.org";
#endif
#if CONFIG_LWIP_SNTP_MAX_SERVERS >= 3
    cfg.num_of_servers = 3;
    cfg.servers[2] = "ntp.tencent.com";
#endif
    if (esp_netif_sntp_init(&cfg) == ESP_OK) {
        s_sntp_started = true;
        ESP_LOGI(TAG, "SNTP started (ntp.aliyun.com)");
    }
    if (s_sntp_mu) xSemaphoreGive(s_sntp_mu);
}

/* ================= Wi-Fi Event Handler ================= */

static void wifi_apply_sta_and_connect(void)
{
    char ssid[33] = {0};
    char pass[65] = {0};
    portENTER_CRITICAL(&s_lock);
    memcpy(ssid, s_saved_ssid, sizeof(ssid));
    memcpy(pass, s_saved_pass, sizeof(pass));
    portEXIT_CRITICAL(&s_lock);

    if (ssid[0] == '\0') {
        portENTER_CRITICAL(&s_lock);
        s_st.state = BSP_WIFI_STATE_UNCONFIGURED;
        s_st.ip_str[0] = '\0';
        snprintf(s_st.status_msg, sizeof(s_st.status_msg), "未配置");
        portEXIT_CRITICAL(&s_lock);
        return;
    }

    wifi_config_t wcfg = {0};
    size_t slen = strlen(ssid);
    if (slen > sizeof(wcfg.sta.ssid)) slen = sizeof(wcfg.sta.ssid);
    memcpy(wcfg.sta.ssid, ssid, slen);
    size_t plen = strlen(pass);
    if (plen > sizeof(wcfg.sta.password)) plen = sizeof(wcfg.sta.password);
    memcpy(wcfg.sta.password, pass, plen);
    wcfg.sta.threshold.authmode = (pass[0] != '\0') ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    wcfg.sta.pmf_cfg.capable = true;
    wcfg.sta.pmf_cfg.required = false;

    s_retry_cnt = 0;
    s_roam_scan_active = false;
    portENTER_CRITICAL(&s_lock);
    if (s_st.state != BSP_WIFI_STATE_PORTAL) {
        s_st.state = BSP_WIFI_STATE_CONNECTING;
        snprintf(s_st.status_msg, sizeof(s_st.status_msg), "连接中…");
    }
    portEXIT_CRITICAL(&s_lock);

    esp_wifi_set_config(WIFI_IF_STA, &wcfg);
    esp_wifi_connect();
    ESP_LOGI(TAG, "Connecting STA to '%s'...", ssid);
}

static void wifi_roam_pick_from_scan(void)
{
    uint16_t ap_num = 0;
    esp_wifi_scan_get_ap_num(&ap_num);
    if (ap_num > 16) ap_num = 16;

    /* Allocate scan records on heap — NEVER on the 2-4KB sys_evt task stack! */
    wifi_ap_record_t *recs = NULL;
    uint16_t fetch = ap_num;
    if (fetch > 0) {
        recs = calloc(fetch, sizeof(wifi_ap_record_t));
        if (recs) {
            if (esp_wifi_scan_get_ap_records(&fetch, recs) != ESP_OK) {
                fetch = 0;
            }
        } else {
            esp_wifi_clear_ap_list();
            fetch = 0;
        }
    }

    int best_idx = -1;
    int best_rssi = -127;
    portENTER_CRITICAL(&s_lock);
    for (uint16_t a = 0; a < fetch; a++) {
        if (recs[a].ssid[0] == '\0') continue;
        for (int i = 0; i < (int)s_ring.count; i++) {
            if (strcmp(s_ring.items[i].ssid, (const char *)recs[a].ssid) == 0) {
                /* Prefer strongest visible saved network (excluding the one that just failed if another exists) */
                int score = (int)recs[a].rssi + (i == (int)s_ring.active_idx ? -40 : 0);
                if (best_idx < 0 || score > best_rssi) {
                    best_idx = i;
                    best_rssi = score;
                }
            }
        }
    }
    if (best_idx >= 0) {
        s_ring.active_idx = (uint8_t)best_idx;
        ring_sync_active_locked();
    }
    portEXIT_CRITICAL(&s_lock);
    free(recs);

    if (best_idx >= 0) {
        ESP_LOGI(TAG, "Auto-roaming to remembered Wi-Fi '%s'", s_saved_ssid);
        wifi_apply_sta_and_connect();
    } else {
        portENTER_CRITICAL(&s_lock);
        if (s_st.state != BSP_WIFI_STATE_PORTAL) {
            s_st.state = BSP_WIFI_STATE_FAILED;
            snprintf(s_st.status_msg, sizeof(s_st.status_msg), "连接失败");
        }
        portEXIT_CRITICAL(&s_lock);
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        s_roam_tried = false;
        if (s_saved_ssid[0] != '\0' && s_st.state != BSP_WIFI_STATE_PORTAL) {
            wifi_apply_sta_and_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        if (s_roam_scan_active) {
            s_roam_scan_active = false;
            if (s_st.state != BSP_WIFI_STATE_PORTAL) {
                wifi_roam_pick_from_scan();
            }
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        bool in_portal = false;
        uint8_t saved_cnt = 0;
        portENTER_CRITICAL(&s_lock);
        in_portal = (s_st.state == BSP_WIFI_STATE_PORTAL);
        saved_cnt = s_ring.count;
        if (!in_portal) {
            s_st.ip_str[0] = '\0';
            if (s_saved_ssid[0] == '\0') {
                s_st.state = BSP_WIFI_STATE_UNCONFIGURED;
                snprintf(s_st.status_msg, sizeof(s_st.status_msg), "未配置");
            } else if (s_retry_cnt < 3) {
                s_st.state = BSP_WIFI_STATE_CONNECTING;
                snprintf(s_st.status_msg, sizeof(s_st.status_msg), "重连中…");
            } else if (saved_cnt > 1 && !s_roam_tried) {
                s_st.state = BSP_WIFI_STATE_CONNECTING;
                snprintf(s_st.status_msg, sizeof(s_st.status_msg), "切换网络…");
            } else {
                s_st.state = BSP_WIFI_STATE_FAILED;
                snprintf(s_st.status_msg, sizeof(s_st.status_msg), "连接失败");
            }
        }
        portEXIT_CRITICAL(&s_lock);

        if (!in_portal && s_saved_ssid[0] != '\0') {
            if (s_retry_cnt < 3) {
                s_retry_cnt++;
                esp_wifi_connect();
            } else if (saved_cnt > 1 && !s_roam_tried && !s_roam_scan_active) {
                s_roam_tried = true;
                s_roam_scan_active = true;
                wifi_scan_config_t scfg = { .show_hidden = false };
                if (esp_wifi_scan_start(&scfg, false) != ESP_OK) {
                    s_roam_scan_active = false;
                    portENTER_CRITICAL(&s_lock);
                    if (s_st.state != BSP_WIFI_STATE_PORTAL) {
                        s_st.state = BSP_WIFI_STATE_FAILED;
                        snprintf(s_st.status_msg, sizeof(s_st.status_msg), "连接失败");
                    }
                    portEXIT_CRITICAL(&s_lock);
                }
            }
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        s_retry_cnt = 0;
        s_roam_tried = false;
        portENTER_CRITICAL(&s_lock);
        snprintf(s_st.ip_str, sizeof(s_st.ip_str), IPSTR, IP2STR(&ev->ip_info.ip));
        if (s_st.state != BSP_WIFI_STATE_PORTAL) {
            s_st.state = BSP_WIFI_STATE_CONNECTED;
            snprintf(s_st.status_msg, sizeof(s_st.status_msg), "已连接");
        }
        portEXIT_CRITICAL(&s_lock);
        ring_promote_active_to_mru();
        ESP_LOGI(TAG, "Wi-Fi got IP: %s", s_st.ip_str);
        sntp_start_or_restart();
    }
}

/* ================= Captive Portal DNS Server (UDP :53) ================= */

static void captive_dns_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0) {
        s_dns_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    struct timeval tv = { .tv_sec = 0, .tv_usec = 300000 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(sock);
        s_dns_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    uint8_t buf[256];
    while (s_dns_run) {
        struct sockaddr_in client;
        socklen_t clen = sizeof(client);
        int len = recvfrom(sock, buf, sizeof(buf) - 16, 0, (struct sockaddr *)&client, &clen);
        if (len < 12) continue;

        /* Build minimal DNS A-record response pointing to 192.168.4.1 */
        buf[2] = 0x81; /* QR=1, RD=1 */
        buf[3] = 0x80; /* RA=1 */
        buf[6] = 0x00; buf[7] = 0x01; /* ANCOUNT = 1 */
        buf[8] = 0x00; buf[9] = 0x00;
        buf[10] = 0x00; buf[11] = 0x00;

        /* Find end of question section */
        int pos = 12;
        while (pos < len && buf[pos] != 0) {
            pos += buf[pos] + 1;
        }
        pos += 5; /* null + QTYPE(2) + QCLASS(2) */
        if (pos > len || pos + 16 > (int)sizeof(buf)) continue;

        /* Answer: pointer to name (0xC00C), TYPE A, CLASS IN, TTL 60, RDLEN 4, 192.168.4.1 */
        uint8_t ans[16] = {
            0xC0, 0x0C, 0x00, 0x01, 0x00, 0x01,
            0x00, 0x00, 0x00, 0x3C, 0x00, 0x04,
            192, 168, 4, 1
        };
        memcpy(buf + pos, ans, sizeof(ans));
        sendto(sock, buf, pos + sizeof(ans), 0, (struct sockaddr *)&client, clen);
    }

    close(sock);
    s_dns_task = NULL;
    vTaskDelete(NULL);
}

/* ================= Captive Portal HTTP Server (:80) ================= */

static const char PORTAL_HTML[] =
"<!doctype html><html lang='zh-CN'><head><meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>TactOrb Wi-Fi 配网</title><style>"
"body{margin:0;background:#121216;color:#f3effa;font-family:system-ui,-apple-system,sans-serif;padding:22px 16px}"
".card{max-width:400px;margin:auto;background:#1e1d26;border-radius:24px;padding:20px}"
"h1{font-size:21px;margin:0 0 6px;color:#c8b9f4}p{font-size:13px;color:#ada8b8;margin:0 0 14px}"
"label{display:block;font-size:13px;color:#ada8b8;margin:12px 0 6px}"
"input,select{width:100%;box-sizing:border-box;padding:12px 14px;border-radius:14px;border:1px solid #353344;"
"background:#131318;color:#f3effa;font-size:15px}"
"button{width:100%;margin-top:14px;padding:13px;border:0;border-radius:16px;background:#c8b9f4;color:#2b2245;"
"font-size:16px;font-weight:700;cursor:pointer}"
".sub{background:#2c2a38;color:#f3effa;margin-top:10px;font-weight:500;font-size:14px}"
".saved{margin:10px 0 14px;display:flex;flex-direction:column;gap:8px}"
".srow{display:flex;align-items:center;justify-content:space-between;background:#15141c;padding:10px 12px;border-radius:14px;gap:8px}"
".sname{font-size:14px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;flex:1}"
".sbtn{width:auto;margin:0;padding:6px 12px;border-radius:10px;font-size:12px}"
".sdel{background:#3a2330;color:#f3a8c3}"
"#st{font-size:12px;color:#d4e5b6;margin-top:12px;min-height:18px}"
"</style></head><body><div class='card'>"
"<h1>TactOrb Wi-Fi</h1>"
"<p>已配置过的网络会自动记住，下次可一键重连或自动漫游。</p>"
"<div id='savedBox' style='display:none'><label>已记住的 Wi-Fi</label><div id='savedList' class='saved'></div></div>"
"<form method='POST' action='/save' onsubmit=\"document.getElementById('ts').value=Math.floor(Date.now()/1000)\">"
"<label>附近 2.4GHz Wi-Fi</label>"
"<select id='list' onchange=\"pickNet(this)\">"
"<option value=''>点击下方扫描或手动输入</option></select>"
"<button type='button' class='sub' onclick='scan()'>扫描附近 Wi-Fi</button>"
"<label>Wi-Fi 名称 (SSID)</label>"
"<input id='ssid' name='ssid' required maxlength='32' placeholder='输入 2.4GHz Wi-Fi 名称'>"
"<label>Wi-Fi 密码</label>"
"<input id='pass' name='pass' type='password' maxlength='64' placeholder='开放网络可留空；已存网络留空沿用原密码'>"
"<input id='ts' name='ts' type='hidden' value='0'>"
"<button type='submit'>保存并连接</button></form>"
"<hr style='border:0;border-top:1px solid #2e2c3a;margin:18px 0 12px'>"
"<label>TactOrb AI 服务器地址 (OTA 或 ws://)</label>"
"<input id='ai_url' maxlength='180' placeholder='http://8.137.126.255:8003/xiaozhi/ota/'>"
"<div style='display:flex;gap:8px;margin-top:8px'>"
"<button type='button' class='sub' style='margin:0;padding:8px;font-size:12px' onclick=\"setAi('http://8.137.126.255:8003/xiaozhi/ota/')\">阿里云自建</button>"
"<button type='button' class='sub' style='margin:0;padding:8px;font-size:12px' onclick=\"setAi('https://api.tenclass.net/xiaozhi/ota/')\">官方云</button>"
"<button type='button' class='sbtn' style='padding:8px 14px;font-size:12px' onclick='saveAi()'>保存 AI 地址</button>"
"</div>"
"<div id='st'></div></div><script>"
"function pickNet(el){if(el.value)document.getElementById('ssid').value=el.value;}"
"function setAi(u){document.getElementById('ai_url').value=u;}"
"async function loadAi(){try{const r=await fetch('/ai_cfg');const j=await r.json();document.getElementById('ai_url').value=j.url||'';}catch(e){}}"
"async function saveAi(){const u=document.getElementById('ai_url').value.trim();const st=document.getElementById('st');"
"try{const r=await fetch('/ai_save',{method:'POST',body:new URLSearchParams({url:u})});if(!r.ok||!(await r.json()).ok)throw Error();st.textContent='AI 地址已保存';}catch(e){st.textContent='AI 地址保存失败';}}"
"async function loadSaved(){try{const r=await fetch('/saved');const a=await r.json();"
"const box=document.getElementById('savedBox'),list=document.getElementById('savedList');"
"if(!a.length){box.style.display='none';return;}box.style.display='block';list.innerHTML='';"
"a.forEach(x=>{const d=document.createElement('div');d.className='srow';"
"const n=document.createElement('span');n.className='sname';n.textContent=(x.cur?'● ':'')+x.s;"
"const c=document.createElement('button');c.type='button';c.className='sbtn';c.textContent='连接';"
"c.onclick=()=>connSaved(x.s);"
"const del=document.createElement('button');del.type='button';del.className='sbtn sdel';del.textContent='删除';"
"del.onclick=()=>delSaved(x.s);d.append(n,c,del);list.appendChild(d);});}catch(e){}}"
"async function connSaved(s){const f=new URLSearchParams({ssid:s,ts:String(Math.floor(Date.now()/1000))});"
"const r=await fetch('/connect',{method:'POST',body:f});document.body.innerHTML=await r.text();}"
"async function delSaved(s){try{const r=await fetch('/delete',{method:'POST',body:new URLSearchParams({ssid:s})});if(!r.ok)throw Error();loadSaved();}catch(e){document.getElementById('st').textContent='删除失败';}}"
"async function scan(){const st=document.getElementById('st'),sel=document.getElementById('list');"
"st.textContent='正在扫描附近网络...';try{const r=await fetch('/scan');const a=await r.json();"
"sel.innerHTML='<option value=\"\">请选择网络 ('+a.length+')</option>';"
"a.forEach(x=>{const o=document.createElement('option');o.value=x.s;"
"o.textContent=(x.k?'★ ':'')+x.s+' ('+x.r+'dBm)'+(x.k?' · 已记住':'');sel.appendChild(o)});"
"st.textContent='扫描完成';}catch(e){st.textContent='扫描失败，请手动输入';}}"
"loadSaved();loadAi();scan();</script></body></html>";

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Decode exactly src_len bytes of x-www-form-urlencoded data.
 * Invalid %xx sequences are kept literally; %00 is dropped (no NUL injection). */
static void url_decode_n(const char *src, size_t src_len, char *dst, size_t dst_sz)
{
    size_t j = 0;
    for (size_t i = 0; i < src_len && src[i] && j + 1 < dst_sz; i++) {
        if (src[i] == '+') {
            dst[j++] = ' ';
        } else if (src[i] == '%' && i + 2 < src_len &&
                   hex_val(src[i + 1]) >= 0 && hex_val(src[i + 2]) >= 0) {
            char c = (char)((hex_val(src[i + 1]) << 4) | hex_val(src[i + 2]));
            i += 2;
            if (c != '\0') dst[j++] = c;
        } else {
            dst[j++] = src[i];
        }
    }
    dst[j] = '\0';
}

static bool form_get_field(const char *body, const char *key, char *out, size_t out_sz)
{
    size_t klen = strlen(key);
    const char *p = body;
    while (p && *p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char *v = p + klen + 1;
            const char *amp = strchr(v, '&');
            size_t vlen = amp ? (size_t)(amp - v) : strlen(v);
            url_decode_n(v, vlen, out, out_sz);
            return true;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    out[0] = '\0';
    return false;
}

/* Read the whole request body (httpd_req_recv may return partial chunks). */
static int http_recv_body(httpd_req_t *req, char *body, size_t body_sz)
{
    int total = req->content_len;
    if (total < 0 || (size_t)total >= body_sz) return -1;
    int got = 0;
    int retries = 0;
    while (got < total) {
        int r = httpd_req_recv(req, body + got, total - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++retries < 5) continue;
        if (r <= 0) return -2;
        got += r;
    }
    body[got] = '\0';
    return got;
}

static esp_err_t http_root_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, PORTAL_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t http_redirect_portal(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    return httpd_resp_send(req, "", 0);
}

static esp_err_t http_scan_get(httpd_req_t *req)
{
    wifi_scan_config_t scfg = { .show_hidden = false };
    esp_wifi_scan_start(&scfg, true);
    uint16_t ap_num = 0;
    esp_wifi_scan_get_ap_num(&ap_num);
    if (ap_num > 12) ap_num = 12;

    wifi_ap_record_t *recs = NULL;
    uint16_t fetch = ap_num;
    if (fetch > 0) {
        recs = calloc(fetch, sizeof(wifi_ap_record_t));
        if (recs) {
            if (esp_wifi_scan_get_ap_records(&fetch, recs) != ESP_OK) {
                fetch = 0;
            }
        } else {
            esp_wifi_clear_ap_list();
            fetch = 0;
        }
    }

    char *json = malloc(1024);
    if (!json) {
        free(recs);
        return httpd_resp_send_500(req);
    }
    size_t pos = 0;
    json[pos++] = '[';
    bool first = true;
    for (uint16_t i = 0; i < fetch; i++) {
        if (recs[i].ssid[0] == '\0') continue;
        /* Escape quotes/backslashes in SSID */
        char esc[68];
        size_t ep = 0;
        for (size_t k = 0; recs[i].ssid[k] && ep + 2 < sizeof(esc); k++) {
            unsigned char c = recs[i].ssid[k];
            if (c < 0x20) continue; /* strip JSON control chars */
            if (c == '"' || c == '\\') esc[ep++] = '\\';
            esc[ep++] = (char)c;
        }
        esc[ep] = '\0';
        bool known = ring_has_ssid((const char *)recs[i].ssid);
        int n = snprintf(json + pos, 1024 - pos, "%s{\"s\":\"%s\",\"r\":%d,\"k\":%d}",
                         first ? "" : ",", esc, (int)recs[i].rssi, known ? 1 : 0);
        if (n < 0 || pos + (size_t)n >= 1022) break;
        pos += (size_t)n;
        first = false;
    }
    free(recs);
    json[pos++] = ']';
    json[pos] = '\0';

    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_send(req, json, pos);
    free(json);
    return err;
}

static esp_err_t http_saved_get(httpd_req_t *req)
{
    wifi_keyring_t *snap = malloc(sizeof(*snap));
    char *json = malloc(768);
    if (!snap || !json) {
        free(snap);
        free(json);
        return httpd_resp_send_500(req);
    }
    portENTER_CRITICAL(&s_lock);
    *snap = s_ring;
    portEXIT_CRITICAL(&s_lock);

    size_t pos = 0;
    json[pos++] = '[';
    for (uint8_t i = 0; i < snap->count; i++) {
        char esc[68];
        size_t ep = 0;
        for (size_t k = 0; snap->items[i].ssid[k] && ep + 2 < sizeof(esc); k++) {
            unsigned char c = (unsigned char)snap->items[i].ssid[k];
            if (c < 0x20) continue; /* strip JSON control chars */
            if (c == '"' || c == '\\') esc[ep++] = '\\';
            esc[ep++] = (char)c;
        }
        esc[ep] = '\0';
        int n = snprintf(json + pos, 768 - pos, "%s{\"s\":\"%s\",\"cur\":%s}",
                         i == 0 ? "" : ",", esc, (i == snap->active_idx) ? "true" : "false");
        if (n < 0 || pos + (size_t)n >= 766) break;
        pos += (size_t)n;
    }
    free(snap);
    json[pos++] = ']';
    json[pos] = '\0';
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_send(req, json, pos);
    free(json);
    return err;
}

static esp_err_t portal_stop_now(void);

static void portal_stop_worker(void *arg)
{
    (void)arg;
    for (;;) {
        portENTER_CRITICAL(&s_lock);
        int64_t deadline = s_stop_at_us;
        portEXIT_CRITICAL(&s_lock);
        if (deadline <= esp_timer_get_time()) break;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    esp_err_t err = portal_stop_now();
    if (err != ESP_OK) ESP_LOGE(TAG, "Portal stop failed: %s", esp_err_to_name(err));
    portENTER_CRITICAL(&s_lock);
    s_stop_pending = false;
    portEXIT_CRITICAL(&s_lock);
    vTaskDelete(NULL);
}

static esp_err_t portal_request_stop(int64_t delay_us)
{
    int64_t deadline = esp_timer_get_time() + delay_us;
    portENTER_CRITICAL(&s_lock);
    bool pending = s_stop_pending;
    if (!pending || deadline < s_stop_at_us) s_stop_at_us = deadline;
    s_stop_pending = true;
    portEXIT_CRITICAL(&s_lock);
    if (pending) return ESP_OK;
    if (xTaskCreate(portal_stop_worker, "portal_stop", 4096, NULL, 3, NULL) == pdPASS)
        return ESP_OK;
    portENTER_CRITICAL(&s_lock);
    s_stop_pending = false;
    portEXIT_CRITICAL(&s_lock);
    return ESP_ERR_NO_MEM;
}

static void portal_apply_ts(const char *ts_str)
{
    long long ts = strtoll(ts_str, NULL, 10);
    if (ts >= MIN_VALID_EPOCH) {
        struct timeval tv = { .tv_sec = (time_t)ts, .tv_usec = 0 };
        settimeofday(&tv, NULL);
        portENTER_CRITICAL(&s_lock);
        s_st.time_synced = true;
        s_st.sync_seq++;
        portEXIT_CRITICAL(&s_lock);
        hw_rtc_save_now();
        ESP_LOGI(TAG, "Clock synced from phone browser timestamp=%lld", ts);
    }
}

static esp_err_t http_save_post(httpd_req_t *req)
{
    char body[384];
    int r = http_recv_body(req, body, sizeof(body));
    if (r == -1) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad request");
    if (r <= 0) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad request");

    char ssid[33] = {0}, pass[65] = {0}, ts_str[24] = {0};
    form_get_field(body, "ssid", ssid, sizeof(ssid));
    form_get_field(body, "pass", pass, sizeof(pass));
    form_get_field(body, "ts", ts_str, sizeof(ts_str));

    portal_apply_ts(ts_str);
    if (ssid[0] == '\0') {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty SSID");
    }
    /* If SSID is already remembered and password left blank, reuse saved password */
    const char *save_pass = (pass[0] == '\0' && ring_has_ssid(ssid)) ? NULL : pass;
    if (nvs_save_creds(ssid, save_pass) != ESP_OK) return httpd_resp_send_500(req);

    const char *ok_html =
        "<!doctype html><html lang='zh-CN'><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<style>body{background:#121216;color:#f3effa;font-family:system-ui;text-align:center;padding:60px 20px}"
        "h2{color:#d4e5b6}</style></head><body><h2>配置已保存</h2>"
        "<p>TactOrb 已记住此网络并正在连接，您可以关闭此页面。</p></body></html>";
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, ok_html, HTTPD_RESP_USE_STRLEN);

    return portal_request_stop(1200000);
}

static esp_err_t http_connect_post(httpd_req_t *req)
{
    char body[256];
    int r = http_recv_body(req, body, sizeof(body));
    if (r == -1) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad request");
    if (r <= 0) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad request");

    char ssid[33] = {0}, ts_str[24] = {0};
    form_get_field(body, "ssid", ssid, sizeof(ssid));
    form_get_field(body, "ts", ts_str, sizeof(ts_str));
    portal_apply_ts(ts_str);
    if (!ssid[0] || !ring_has_ssid(ssid)) {
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not saved");
    }
    if (nvs_save_creds(ssid, NULL) != ESP_OK) return httpd_resp_send_500(req);

    const char *ok_html =
        "<div style='text-align:center;padding:60px 20px;font-family:system-ui'>"
        "<h2 style='color:#d4e5b6'>正在切换网络</h2>"
        "<p style='color:#ada8b8'>TactOrb 正在使用已记住的密码连接，您可以关闭此页面。</p></div>";
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, ok_html, HTTPD_RESP_USE_STRLEN);
    return portal_request_stop(1200000);
}

static esp_err_t http_ai_cfg_get(httpd_req_t *req)
{
    char url[200] = {0};
    bsp_ai_get_server_url(url, sizeof(url));
    /* JSON-escape the URL (quotes, backslashes, control chars) */
    char esc[2 * sizeof(url)];
    size_t ep = 0;
    for (size_t k = 0; url[k] && ep + 7 < sizeof(esc); k++) {
        unsigned char c = (unsigned char)url[k];
        if (c == '"' || c == '\\') {
            esc[ep++] = '\\';
            esc[ep++] = (char)c;
        } else if (c < 0x20) {
            ep += (size_t)snprintf(esc + ep, sizeof(esc) - ep, "\\u%04x", c);
        } else {
            esc[ep++] = (char)c;
        }
    }
    esc[ep] = '\0';
    char json[sizeof(esc) + 16];
    snprintf(json, sizeof(json), "{\"url\":\"%s\"}", esc);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t http_ai_save_post(httpd_req_t *req)
{
    char body[640]; /* URL-encoded "http%3A%2F%2F..." can be ~3x the raw URL */
    int r = http_recv_body(req, body, sizeof(body));
    if (r == -1) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad request");
    if (r < 0) return httpd_resp_send_500(req);

    char url[200] = {0};
    if (!form_get_field(body, "url", url, sizeof(url))) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing URL");
    esp_err_t err = bsp_ai_set_server_url(url);
    httpd_resp_set_type(req, "application/json");
    if (err != ESP_OK) httpd_resp_set_status(req, "500 Internal Server Error");
    return httpd_resp_send(req, err == ESP_OK ? "{\"ok\":true}" : "{\"ok\":false}", HTTPD_RESP_USE_STRLEN);
}

static esp_err_t http_delete_post(httpd_req_t *req)
{
    char body[192];
    int r = http_recv_body(req, body, sizeof(body));
    if (r == -1) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad request");
    if (r <= 0) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad request");

    char ssid[33] = {0};
    form_get_field(body, "ssid", ssid, sizeof(ssid));
    if (bsp_wifi_time_forget_ssid(ssid) != ESP_OK) return httpd_resp_send_500(req);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}

static esp_err_t http_404_redirect(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    return http_redirect_portal(req);
}

/* ================= Public API ================= */

esp_err_t bsp_wifi_time_prepare(void)
{
    if (s_prepared) return ESP_OK;

    /* Always configure China Standard Time (UTC+8) first */
    setenv("TZ", "CST-8", 1);
    tzset();

    /* 1. Load hardware RTC (PCF85063 @ 0x51) if present on board */
    hw_rtc_probe_and_load();

    /* 2. Load saved Wi-Fi credentials from NVS */
    nvs_load_creds();

    portENTER_CRITICAL(&s_lock);
    if (s_saved_ssid[0] != '\0' && s_st.state == BSP_WIFI_STATE_UNCONFIGURED) {
        s_st.state = BSP_WIFI_STATE_CONNECTING;
        snprintf(s_st.status_msg, sizeof(s_st.status_msg), "等待连网…");
    }
    portEXIT_CRITICAL(&s_lock);

    s_prepared = true;
    ESP_LOGI(TAG, "bsp_wifi_time prepared (zero-RF, saved_ssid='%s', hw_rtc=%d)",
             s_saved_ssid, (int)s_st.has_hw_rtc);
    return ESP_OK;
}

esp_err_t bsp_wifi_time_init(void)
{
    if (s_inited) return ESP_OK;

    if (!s_init_mu) {
        SemaphoreHandle_t m = xSemaphoreCreateMutex();
        portENTER_CRITICAL(&s_lock);
        if (!s_init_mu) {
            s_init_mu = m;
            m = NULL;
        }
        portEXIT_CRITICAL(&s_lock);
        if (m) vSemaphoreDelete(m);
    }
    if (s_init_mu) xSemaphoreTake(s_init_mu, portMAX_DELAY);

    if (s_inited) {
        if (s_init_mu) xSemaphoreGive(s_init_mu);
        return ESP_OK;
    }

    bsp_wifi_time_prepare();

    /* 3. Init TCP/IP & default event loop (idempotent if already created) */
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) goto out;
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) goto out;

    if (!s_portal_mu) s_portal_mu = xSemaphoreCreateMutex();
    if (!s_sntp_mu) s_sntp_mu = xSemaphoreCreateMutex();
    if (!s_sta_netif) s_sta_netif = esp_netif_create_default_wifi_sta();
    if (!s_ap_netif) s_ap_netif = esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&cfg);
    if (err != ESP_OK) goto out;
    err = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL);
    if (err != ESP_OK) goto out;
    err = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL);
    if (err != ESP_OK) goto out;

    err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (err != ESP_OK) goto out;
    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK) goto out;
    err = esp_wifi_start();
    if (err != ESP_OK) goto out;

    /* Cap Wi-Fi peak TX power (0.25 dBm/step) to reduce brownout-inducing RF surges:
     * 15 dBm (60) on low battery (<3.65V), 17 dBm (68) normal (plenty for indoor APs). */
    bsp_battery_info_t bat = {0};
    int8_t tx_qdbm = 68;
    if (bsp_power_read_battery(&bat) == ESP_OK &&
        bat.voltage_mv >= 1500 && bat.voltage_mv < 3650) {
        tx_qdbm = 60;
    }
    esp_wifi_set_max_tx_power(tx_qdbm);

    s_inited = true;
    ESP_LOGI(TAG, "bsp_wifi_time initialized (saved_ssid='%s', hw_rtc=%d, max_tx=%.2fdBm)",
             s_saved_ssid, (int)s_st.has_hw_rtc, (float)tx_qdbm * 0.25f);
    err = ESP_OK;

out:
    if (s_init_mu) xSemaphoreGive(s_init_mu);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "bsp_wifi_time_init failed: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t bsp_wifi_time_start_portal(void)
{
    if (!s_inited) {
        ESP_RETURN_ON_ERROR(bsp_wifi_time_init(), TAG, "lazy init");
    }
    if (s_portal_mu && xSemaphoreTake(s_portal_mu, pdMS_TO_TICKS(1500)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t ret = ESP_FAIL;
    portENTER_CRITICAL(&s_lock);
    bool stopping = s_stop_pending;
    portEXIT_CRITICAL(&s_lock);
    if (stopping) {
        ret = ESP_ERR_INVALID_STATE;
        goto done;
    }
    if (s_httpd) {
        ret = ESP_OK; /* already running */
        goto done;
    }

    portENTER_CRITICAL(&s_lock);
    s_st.state = BSP_WIFI_STATE_PORTAL;
    snprintf(s_st.status_msg, sizeof(s_st.status_msg), "热点已开启");
    portEXIT_CRITICAL(&s_lock);

    esp_wifi_disconnect();
    ret = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (ret != ESP_OK) goto rollback;

    wifi_config_t ap_cfg = {0};
    snprintf((char *)ap_cfg.ap.ssid, sizeof(ap_cfg.ap.ssid), "%s", PORTAL_AP_SSID);
    ap_cfg.ap.ssid_len = (uint8_t)strlen(PORTAL_AP_SSID);
    ap_cfg.ap.channel = 1;
    ap_cfg.ap.max_connection = 4;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;
    ret = esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
    if (ret != ESP_OK) goto rollback;

    /* Start Captive Portal DNS task */
    if (!s_dns_task) {
        s_dns_run = true;
        xTaskCreatePinnedToCore(captive_dns_task, "portal_dns", 3072, NULL, 3, (TaskHandle_t *)&s_dns_task, 0);
    }

    /* Start HTTP server */
    httpd_config_t hcfg = HTTPD_DEFAULT_CONFIG();
    hcfg.max_uri_handlers = 14;
    hcfg.stack_size = 6144; /* form bodies + JSON escape buffers live on this stack */
    hcfg.lru_purge_enable = true;
    ret = httpd_start(&s_httpd, &hcfg);
    if (ret == ESP_OK) {
        static const httpd_uri_t uri_root = { .uri = "/", .method = HTTP_GET, .handler = http_root_get };
        static const httpd_uri_t uri_scan = { .uri = "/scan", .method = HTTP_GET, .handler = http_scan_get };
        static const httpd_uri_t uri_saved = { .uri = "/saved", .method = HTTP_GET, .handler = http_saved_get };
        static const httpd_uri_t uri_ai_cfg = { .uri = "/ai_cfg", .method = HTTP_GET, .handler = http_ai_cfg_get };
        static const httpd_uri_t uri_save = { .uri = "/save", .method = HTTP_POST, .handler = http_save_post };
        static const httpd_uri_t uri_ai_save = { .uri = "/ai_save", .method = HTTP_POST, .handler = http_ai_save_post };
        static const httpd_uri_t uri_conn = { .uri = "/connect", .method = HTTP_POST, .handler = http_connect_post };
        static const httpd_uri_t uri_del  = { .uri = "/delete", .method = HTTP_POST, .handler = http_delete_post };
        static const httpd_uri_t uri_204  = { .uri = "/generate_204", .method = HTTP_GET, .handler = http_redirect_portal };
        static const httpd_uri_t uri_ios  = { .uri = "/hotspot-detect.html", .method = HTTP_GET, .handler = http_root_get };
        httpd_register_uri_handler(s_httpd, &uri_root);
        httpd_register_uri_handler(s_httpd, &uri_scan);
        httpd_register_uri_handler(s_httpd, &uri_saved);
        httpd_register_uri_handler(s_httpd, &uri_ai_cfg);
        httpd_register_uri_handler(s_httpd, &uri_save);
        httpd_register_uri_handler(s_httpd, &uri_ai_save);
        httpd_register_uri_handler(s_httpd, &uri_conn);
        httpd_register_uri_handler(s_httpd, &uri_del);
        httpd_register_uri_handler(s_httpd, &uri_204);
        httpd_register_uri_handler(s_httpd, &uri_ios);
        httpd_register_err_handler(s_httpd, HTTPD_404_NOT_FOUND, http_404_redirect);
        ESP_LOGI(TAG, "Captive Portal started: SSID='%s' http://192.168.4.1", PORTAL_AP_SSID);
        goto done;
    }

rollback:
    s_dns_run = false;
    for (int i = 0; i < 10 && s_dns_task; ++i) vTaskDelay(pdMS_TO_TICKS(50));
    esp_wifi_set_mode(WIFI_MODE_STA);
    portENTER_CRITICAL(&s_lock);
    s_st.state = s_saved_ssid[0] ? BSP_WIFI_STATE_CONNECTING : BSP_WIFI_STATE_UNCONFIGURED;
    snprintf(s_st.status_msg, sizeof(s_st.status_msg), s_saved_ssid[0] ? "连接中…" : "未配置");
    portEXIT_CRITICAL(&s_lock);
done:
    if (s_portal_mu) xSemaphoreGive(s_portal_mu);
    return ret;
}

esp_err_t bsp_wifi_time_stop_portal(void)
{
    return portal_request_stop(0);
}

static esp_err_t portal_stop_now(void)
{
    if (s_portal_mu && xSemaphoreTake(s_portal_mu, pdMS_TO_TICKS(1500)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    if (s_httpd) {
        esp_err_t herr = httpd_stop(s_httpd);
        if (herr != ESP_OK) {
            ESP_LOGW(TAG, "httpd_stop returned %s; continuing cleanup", esp_err_to_name(herr));
        }
        s_httpd = NULL;
    }
    s_dns_run = false;
    for (int i = 0; i < 10 && s_dns_task; ++i) vTaskDelay(pdMS_TO_TICKS(50));

    if (s_inited) {
        esp_wifi_set_mode(WIFI_MODE_STA);
        portENTER_CRITICAL(&s_lock);
        bool has_saved = (s_saved_ssid[0] != '\0');
        s_st.state = has_saved ? BSP_WIFI_STATE_CONNECTING : BSP_WIFI_STATE_UNCONFIGURED;
        snprintf(s_st.status_msg, sizeof(s_st.status_msg),
                 has_saved ? "连接中…" : "未配置");
        portEXIT_CRITICAL(&s_lock);
        if (has_saved) {
            wifi_apply_sta_and_connect();
        }
    }
    if (s_portal_mu) xSemaphoreGive(s_portal_mu);
    ESP_LOGI(TAG, "Captive Portal stopped");
    return ESP_OK;
}

esp_err_t bsp_wifi_time_sync_now(void)
{
    if (!s_inited) return ESP_ERR_INVALID_STATE;
    if (s_st.state != BSP_WIFI_STATE_CONNECTED) return ESP_ERR_INVALID_STATE;
    sntp_start_or_restart();
    return ESP_OK;
}

size_t bsp_wifi_time_get_saved_count(void)
{
    portENTER_CRITICAL(&s_lock);
    size_t c = s_ring.count;
    portEXIT_CRITICAL(&s_lock);
    return c;
}

bool bsp_wifi_time_get_saved_ssid(size_t idx, char *out_ssid, size_t out_sz)
{
    if (!out_ssid || out_sz == 0) return false;
    bool ok = false;
    portENTER_CRITICAL(&s_lock);
    if (idx < s_ring.count) {
        snprintf(out_ssid, out_sz, "%s", s_ring.items[idx].ssid);
        ok = true;
    }
    portEXIT_CRITICAL(&s_lock);
    return ok;
}

esp_err_t bsp_wifi_time_connect_saved(size_t idx)
{
    wifi_keyring_t *next = ring_snapshot();
    if (!next) return ESP_ERR_NO_MEM;
    if (idx >= next->count) {
        ring_release(next);
        return ESP_ERR_INVALID_ARG;
    }
    next->active_idx = (uint8_t)idx;
    ESP_RETURN_ON_ERROR(ring_store(next, true), TAG, "save selected network");
    s_roam_tried = false;
    if (s_httpd) {
        return bsp_wifi_time_stop_portal();
    }
    if (s_inited) {
        esp_wifi_disconnect();
        wifi_apply_sta_and_connect();
    }
    return ESP_OK;
}

esp_err_t bsp_wifi_time_forget_ssid(const char *ssid)
{
    if (!ssid || !ssid[0]) return ESP_ERR_INVALID_ARG;
    bool removed = false;
    bool was_active = false;
    uint8_t remain = 0;

    wifi_keyring_t *next = ring_snapshot();
    if (!next) return ESP_ERR_NO_MEM;
    for (int i = 0; i < (int)next->count; i++) {
        if (strcmp(next->items[i].ssid, ssid) == 0) {
            was_active = (i == (int)next->active_idx);
            for (int j = i; j + 1 < (int)next->count; j++) {
                next->items[j] = next->items[j + 1];
            }
            next->count--;
            if (next->active_idx >= next->count) next->active_idx = 0;
            else if (i < (int)next->active_idx) next->active_idx--;
            memset(&next->items[next->count], 0, sizeof(next->items[0]));
            remain = next->count;
            removed = true;
            break;
        }
    }
    if (!removed) {
        ring_release(next);
        return ESP_ERR_NOT_FOUND;
    }
    ESP_RETURN_ON_ERROR(ring_store(next, true), TAG, "forget network");
    if (was_active && !s_httpd && s_inited) {
        esp_wifi_disconnect();
        if (remain > 0) {
            s_roam_tried = false;
            wifi_apply_sta_and_connect();
        } else {
            portENTER_CRITICAL(&s_lock);
            s_st.ip_str[0] = '\0';
            s_st.state = BSP_WIFI_STATE_UNCONFIGURED;
            snprintf(s_st.status_msg, sizeof(s_st.status_msg), "未配置");
            portEXIT_CRITICAL(&s_lock);
        }
    }
    ESP_LOGI(TAG, "Forgot saved Wi-Fi '%s' (remaining=%u)", ssid, (unsigned)remain);
    return ESP_OK;
}

esp_err_t bsp_wifi_time_forget(void)
{
    char cur[33] = {0};
    portENTER_CRITICAL(&s_lock);
    snprintf(cur, sizeof(cur), "%s", s_saved_ssid);
    portEXIT_CRITICAL(&s_lock);
    if (cur[0]) {
        return bsp_wifi_time_forget_ssid(cur);
    }
    return ESP_OK;
}

void bsp_wifi_time_get_status(bsp_wifi_time_status_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_lock);
    *out = s_st;
    portEXIT_CRITICAL(&s_lock);
}
