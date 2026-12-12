#include "bsp_wifi_time.h"
#include "bsp_i2c.h"
#include "bsp_pins.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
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
#define PORTAL_AP_SSID      "TactOrb-Setup"
#define MIN_VALID_EPOCH     1735689600LL /* 2025-01-01 00:00:00 UTC */

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static bsp_wifi_time_status_t s_st = {
    .state = BSP_WIFI_STATE_UNCONFIGURED,
    .status_msg = "未配置",
};

static bool s_inited = false;
static bool s_sntp_started = false;
static char s_saved_ssid[33] = {0};
static char s_saved_pass[65] = {0};
static int s_retry_cnt = 0;

static esp_netif_t *s_sta_netif = NULL;
static esp_netif_t *s_ap_netif = NULL;
static httpd_handle_t s_httpd = NULL;
static volatile bool s_dns_run = false;
static TaskHandle_t s_dns_task = NULL;
static esp_timer_handle_t s_portal_stop_timer = NULL;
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

/* ================= NVS Wi-Fi Credentials ================= */

static void nvs_load_creds(void)
{
    s_saved_ssid[0] = '\0';
    s_saved_pass[0] = '\0';
    nvs_handle_t h;
    if (nvs_open(WIFI_NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    size_t slen = sizeof(s_saved_ssid);
    size_t plen = sizeof(s_saved_pass);
    if (nvs_get_str(h, WIFI_NVS_KEY_SSID, s_saved_ssid, &slen) != ESP_OK) {
        s_saved_ssid[0] = '\0';
    }
    if (nvs_get_str(h, WIFI_NVS_KEY_PASS, s_saved_pass, &plen) != ESP_OK) {
        s_saved_pass[0] = '\0';
    }
    nvs_close(h);

    portENTER_CRITICAL(&s_lock);
    s_st.has_saved_ssid = (s_saved_ssid[0] != '\0');
    snprintf(s_st.ssid, sizeof(s_st.ssid), "%s", s_saved_ssid);
    portEXIT_CRITICAL(&s_lock);
}

static esp_err_t nvs_save_creds(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(WIFI_NVS_NS, NVS_READWRITE, &h), TAG, "nvs_open");
    esp_err_t err = nvs_set_str(h, WIFI_NVS_KEY_SSID, ssid);
    if (err == ESP_OK) err = nvs_set_str(h, WIFI_NVS_KEY_PASS, pass ? pass : "");
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err == ESP_OK) {
        snprintf(s_saved_ssid, sizeof(s_saved_ssid), "%s", ssid);
        snprintf(s_saved_pass, sizeof(s_saved_pass), "%s", pass ? pass : "");
        portENTER_CRITICAL(&s_lock);
        s_st.has_saved_ssid = (s_saved_ssid[0] != '\0');
        snprintf(s_st.ssid, sizeof(s_st.ssid), "%s", s_saved_ssid);
        portEXIT_CRITICAL(&s_lock);
    }
    return err;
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
}

/* ================= Wi-Fi Event Handler ================= */

static void wifi_apply_sta_and_connect(void)
{
    if (s_saved_ssid[0] == '\0') {
        portENTER_CRITICAL(&s_lock);
        s_st.state = BSP_WIFI_STATE_UNCONFIGURED;
        s_st.ip_str[0] = '\0';
        snprintf(s_st.status_msg, sizeof(s_st.status_msg), "未配置");
        portEXIT_CRITICAL(&s_lock);
        return;
    }

    wifi_config_t wcfg = {0};
    size_t slen = strlen(s_saved_ssid);
    if (slen > sizeof(wcfg.sta.ssid)) slen = sizeof(wcfg.sta.ssid);
    memcpy(wcfg.sta.ssid, s_saved_ssid, slen);
    size_t plen = strlen(s_saved_pass);
    if (plen > sizeof(wcfg.sta.password)) plen = sizeof(wcfg.sta.password);
    memcpy(wcfg.sta.password, s_saved_pass, plen);
    wcfg.sta.threshold.authmode = (s_saved_pass[0] != '\0') ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    wcfg.sta.pmf_cfg.capable = true;
    wcfg.sta.pmf_cfg.required = false;

    s_retry_cnt = 0;
    portENTER_CRITICAL(&s_lock);
    if (s_st.state != BSP_WIFI_STATE_PORTAL) {
        s_st.state = BSP_WIFI_STATE_CONNECTING;
        snprintf(s_st.status_msg, sizeof(s_st.status_msg), "连接中…");
    }
    portEXIT_CRITICAL(&s_lock);

    esp_wifi_set_config(WIFI_IF_STA, &wcfg);
    esp_wifi_connect();
    ESP_LOGI(TAG, "Connecting STA to '%s'...", s_saved_ssid);
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (s_saved_ssid[0] != '\0' && s_st.state != BSP_WIFI_STATE_PORTAL) {
            wifi_apply_sta_and_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        bool in_portal = false;
        portENTER_CRITICAL(&s_lock);
        in_portal = (s_st.state == BSP_WIFI_STATE_PORTAL);
        if (!in_portal) {
            s_st.ip_str[0] = '\0';
            if (s_saved_ssid[0] == '\0') {
                s_st.state = BSP_WIFI_STATE_UNCONFIGURED;
                snprintf(s_st.status_msg, sizeof(s_st.status_msg), "未配置");
            } else if (s_retry_cnt < 5) {
                s_st.state = BSP_WIFI_STATE_CONNECTING;
                snprintf(s_st.status_msg, sizeof(s_st.status_msg), "重连中…");
            } else {
                s_st.state = BSP_WIFI_STATE_FAILED;
                snprintf(s_st.status_msg, sizeof(s_st.status_msg), "连接失败");
            }
        }
        portEXIT_CRITICAL(&s_lock);

        if (!in_portal && s_saved_ssid[0] != '\0' && s_retry_cnt < 5) {
            s_retry_cnt++;
            esp_wifi_connect();
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        s_retry_cnt = 0;
        portENTER_CRITICAL(&s_lock);
        snprintf(s_st.ip_str, sizeof(s_st.ip_str), IPSTR, IP2STR(&ev->ip_info.ip));
        if (s_st.state != BSP_WIFI_STATE_PORTAL) {
            s_st.state = BSP_WIFI_STATE_CONNECTED;
            snprintf(s_st.status_msg, sizeof(s_st.status_msg), "已连接");
        }
        portEXIT_CRITICAL(&s_lock);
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
"body{margin:0;background:#121216;color:#f3effa;font-family:system-ui,-apple-system,sans-serif;padding:24px 18px}"
".card{max-width:400px;margin:auto;background:#1e1d26;border-radius:24px;padding:22px}"
"h1{font-size:22px;margin:0 0 6px;color:#c8b9f4}p{font-size:13px;color:#ada8b8;margin:0 0 18px}"
"label{display:block;font-size:13px;color:#ada8b8;margin:12px 0 6px}"
"input,select{width:100%;box-sizing:border-box;padding:12px 14px;border-radius:14px;border:1px solid #353344;"
"background:#131318;color:#f3effa;font-size:15px}"
"button{width:100%;margin-top:16px;padding:13px;border:0;border-radius:16px;background:#c8b9f4;color:#2b2245;"
"font-size:16px;font-weight:700;cursor:pointer}"
".sub{background:#2c2a38;color:#f3effa;margin-top:10px;font-weight:500;font-size:14px}"
"#st{font-size:12px;color:#d4e5b6;margin-top:12px;min-height:18px}"
"</style></head><body><div class='card'>"
"<h1>TactOrb Wi-Fi</h1>"
"<p>选择 2.4GHz Wi-Fi 后保存，设备将自动连接网络。</p>"
"<form method='POST' action='/save' onsubmit=\"document.getElementById('ts').value=Math.floor(Date.now()/1000)\">"
"<label>附近 2.4GHz Wi-Fi</label>"
"<select id='list' onchange=\"if(this.value)document.getElementById('ssid').value=this.value\">"
"<option value=''>点击下方扫描或手动输入</option></select>"
"<button type='button' class='sub' onclick='scan()'>扫描附近 Wi-Fi</button>"
"<label>Wi-Fi 名称 (SSID)</label>"
"<input id='ssid' name='ssid' required maxlength='32' placeholder='输入 2.4GHz Wi-Fi 名称'>"
"<label>Wi-Fi 密码</label>"
"<input id='pass' name='pass' type='password' maxlength='64' placeholder='开放网络可留空'>"
"<input id='ts' name='ts' type='hidden' value='0'>"
"<button type='submit'>保存并连接</button></form>"
"<div id='st'></div></div><script>"
"async function scan(){const st=document.getElementById('st'),sel=document.getElementById('list');"
"st.textContent='正在扫描附近网络...';try{const r=await fetch('/scan');const a=await r.json();"
"sel.innerHTML='<option value=\"\">请选择网络 ('+a.length+')</option>';"
"a.forEach(x=>{const o=document.createElement('option');o.value=x.s;o.textContent=x.s+' ('+x.r+'dBm)';sel.appendChild(o)});"
"st.textContent='扫描完成';}catch(e){st.textContent='扫描失败，请手动输入';}}"
"scan();</script></body></html>";

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(const char *src, char *dst, size_t dst_sz)
{
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 1 < dst_sz; i++) {
        if (src[i] == '+') {
            dst[j++] = ' ';
        } else if (src[i] == '%' && src[i + 1] && src[i + 2]) {
            int hi = hex_val(src[i + 1]), lo = hex_val(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                dst[j++] = (char)((hi << 4) | lo);
                i += 2;
            }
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
            char tmp[192];
            if (vlen >= sizeof(tmp)) vlen = sizeof(tmp) - 1;
            memcpy(tmp, v, vlen);
            tmp[vlen] = '\0';
            url_decode(tmp, out, out_sz);
            return true;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    out[0] = '\0';
    return false;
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

    wifi_ap_record_t recs[12];
    uint16_t fetch = ap_num;
    if (fetch > 0) esp_wifi_scan_get_ap_records(&fetch, recs);

    char *json = malloc(1024);
    if (!json) return httpd_resp_send_500(req);
    size_t pos = 0;
    json[pos++] = '[';
    bool first = true;
    for (uint16_t i = 0; i < fetch; i++) {
        if (recs[i].ssid[0] == '\0') continue;
        /* Escape quotes/backslashes in SSID */
        char esc[68];
        size_t ep = 0;
        for (size_t k = 0; recs[i].ssid[k] && ep + 2 < sizeof(esc); k++) {
            char c = (char)recs[i].ssid[k];
            if (c == '"' || c == '\\') esc[ep++] = '\\';
            esc[ep++] = c;
        }
        esc[ep] = '\0';
        int n = snprintf(json + pos, 1024 - pos, "%s{\"s\":\"%s\",\"r\":%d}",
                         first ? "" : ",", esc, (int)recs[i].rssi);
        if (n < 0 || pos + (size_t)n >= 1022) break;
        pos += (size_t)n;
        first = false;
    }
    json[pos++] = ']';
    json[pos] = '\0';

    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_send(req, json, pos);
    free(json);
    return err;
}

static void portal_stop_timer_cb(void *arg)
{
    (void)arg;
    bsp_wifi_time_stop_portal();
}

static esp_err_t http_save_post(httpd_req_t *req)
{
    char body[384];
    int total = req->content_len;
    if (total <= 0 || total >= (int)sizeof(body)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad request");
    }
    int r = httpd_req_recv(req, body, total);
    if (r <= 0) return httpd_resp_send_500(req);
    body[r] = '\0';

    char ssid[33] = {0}, pass[65] = {0}, ts_str[24] = {0};
    form_get_field(body, "ssid", ssid, sizeof(ssid));
    form_get_field(body, "pass", pass, sizeof(pass));
    form_get_field(body, "ts", ts_str, sizeof(ts_str));

    /* Apply phone's browser timestamp immediately so clock is accurate right away */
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

    if (ssid[0] == '\0') {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty SSID");
    }
    nvs_save_creds(ssid, pass);

    const char *ok_html =
        "<!doctype html><html lang='zh-CN'><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<style>body{background:#121216;color:#f3effa;font-family:system-ui;text-align:center;padding:60px 20px}"
        "h2{color:#d4e5b6}</style></head><body><h2>配置已保存</h2>"
        "<p>TactOrb 正在连接 Wi-Fi，您可以关闭此页面。</p></body></html>";
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, ok_html, HTTPD_RESP_USE_STRLEN);

    /* Stop portal and switch to STA 1.2s later so the HTTP response finishes cleanly */
    if (!s_portal_stop_timer) {
        esp_timer_create_args_t ta = {
            .callback = portal_stop_timer_cb,
            .name = "portal_stop",
        };
        esp_timer_create(&ta, &s_portal_stop_timer);
    }
    if (s_portal_stop_timer) {
        esp_timer_stop(s_portal_stop_timer);
        esp_timer_start_once(s_portal_stop_timer, 1200000ULL);
    }
    return ESP_OK;
}

static esp_err_t http_404_redirect(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    return http_redirect_portal(req);
}

/* ================= Public API ================= */

esp_err_t bsp_wifi_time_init(void)
{
    if (s_inited) return ESP_OK;

    /* Always configure China Standard Time (UTC+8) first */
    setenv("TZ", "CST-8", 1);
    tzset();

    /* 1. Load hardware RTC (PCF85063 @ 0x51) if present on board */
    hw_rtc_probe_and_load();

    /* 2. Load saved Wi-Fi credentials from NVS */
    nvs_load_creds();

    /* 3. Init TCP/IP & default event loop (idempotent if already created) */
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;

    s_sta_netif = esp_netif_create_default_wifi_sta();
    s_ap_netif = esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&cfg), TAG, "esp_wifi_init");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL),
                        TAG, "reg WIFI_EVENT");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL),
                        TAG, "reg IP_EVENT");

    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "set_storage");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "set_mode STA");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "esp_wifi_start");

    s_inited = true;
    ESP_LOGI(TAG, "bsp_wifi_time initialized (saved_ssid='%s', hw_rtc=%d)",
             s_saved_ssid, (int)s_st.has_hw_rtc);
    return ESP_OK;
}

esp_err_t bsp_wifi_time_start_portal(void)
{
    if (!s_inited) {
        ESP_RETURN_ON_ERROR(bsp_wifi_time_init(), TAG, "lazy init");
    }
    if (s_httpd) return ESP_OK; /* already running */

    portENTER_CRITICAL(&s_lock);
    s_st.state = BSP_WIFI_STATE_PORTAL;
    snprintf(s_st.status_msg, sizeof(s_st.status_msg), "热点已开启");
    portEXIT_CRITICAL(&s_lock);

    esp_wifi_disconnect();
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_APSTA), TAG, "set APSTA");

    wifi_config_t ap_cfg = {0};
    snprintf((char *)ap_cfg.ap.ssid, sizeof(ap_cfg.ap.ssid), "%s", PORTAL_AP_SSID);
    ap_cfg.ap.ssid_len = (uint8_t)strlen(PORTAL_AP_SSID);
    ap_cfg.ap.channel = 1;
    ap_cfg.ap.max_connection = 4;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg), TAG, "set AP cfg");

    /* Start Captive Portal DNS task */
    if (!s_dns_task) {
        s_dns_run = true;
        xTaskCreatePinnedToCore(captive_dns_task, "portal_dns", 3072, NULL, 3, &s_dns_task, 0);
    }

    /* Start HTTP server */
    httpd_config_t hcfg = HTTPD_DEFAULT_CONFIG();
    hcfg.max_uri_handlers = 8;
    hcfg.lru_purge_enable = true;
    if (httpd_start(&s_httpd, &hcfg) == ESP_OK) {
        static const httpd_uri_t uri_root = { .uri = "/", .method = HTTP_GET, .handler = http_root_get };
        static const httpd_uri_t uri_scan = { .uri = "/scan", .method = HTTP_GET, .handler = http_scan_get };
        static const httpd_uri_t uri_save = { .uri = "/save", .method = HTTP_POST, .handler = http_save_post };
        static const httpd_uri_t uri_204  = { .uri = "/generate_204", .method = HTTP_GET, .handler = http_redirect_portal };
        static const httpd_uri_t uri_ios  = { .uri = "/hotspot-detect.html", .method = HTTP_GET, .handler = http_root_get };
        httpd_register_uri_handler(s_httpd, &uri_root);
        httpd_register_uri_handler(s_httpd, &uri_scan);
        httpd_register_uri_handler(s_httpd, &uri_save);
        httpd_register_uri_handler(s_httpd, &uri_204);
        httpd_register_uri_handler(s_httpd, &uri_ios);
        httpd_register_err_handler(s_httpd, HTTPD_404_NOT_FOUND, http_404_redirect);
        ESP_LOGI(TAG, "Captive Portal started: SSID='%s' http://192.168.4.1", PORTAL_AP_SSID);
        return ESP_OK;
    }
    return ESP_FAIL;
}

esp_err_t bsp_wifi_time_stop_portal(void)
{
    if (s_portal_stop_timer) {
        esp_timer_stop(s_portal_stop_timer);
    }
    if (s_httpd) {
        httpd_stop(s_httpd);
        s_httpd = NULL;
    }
    s_dns_run = false;

    if (s_inited) {
        esp_wifi_set_mode(WIFI_MODE_STA);
        portENTER_CRITICAL(&s_lock);
        s_st.state = s_saved_ssid[0] ? BSP_WIFI_STATE_CONNECTING : BSP_WIFI_STATE_UNCONFIGURED;
        snprintf(s_st.status_msg, sizeof(s_st.status_msg),
                 s_saved_ssid[0] ? "连接中…" : "未配置");
        portEXIT_CRITICAL(&s_lock);
        if (s_saved_ssid[0]) {
            wifi_apply_sta_and_connect();
        }
    }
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

esp_err_t bsp_wifi_time_forget(void)
{
    nvs_handle_t h;
    if (nvs_open(WIFI_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
    s_saved_ssid[0] = '\0';
    s_saved_pass[0] = '\0';
    if (s_httpd) {
        bsp_wifi_time_stop_portal();
    } else if (s_inited) {
        esp_wifi_disconnect();
    }
    portENTER_CRITICAL(&s_lock);
    s_st.has_saved_ssid = false;
    s_st.ssid[0] = '\0';
    s_st.ip_str[0] = '\0';
    s_st.state = BSP_WIFI_STATE_UNCONFIGURED;
    snprintf(s_st.status_msg, sizeof(s_st.status_msg), "未配置");
    portEXIT_CRITICAL(&s_lock);
    ESP_LOGI(TAG, "Saved Wi-Fi credentials cleared");
    return ESP_OK;
}

void bsp_wifi_time_get_status(bsp_wifi_time_status_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_lock);
    *out = s_st;
    portEXIT_CRITICAL(&s_lock);
}
