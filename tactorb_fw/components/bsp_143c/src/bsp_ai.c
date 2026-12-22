#include "bsp_ai.h"
#include "bsp_audio.h"
#include "bsp_display.h"
#include "bsp_haptic.h"
#include "bsp_ioexp.h"
#include "bsp_nfc.h"
#include "bsp_power.h"
#include "bsp_wifi_time.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_check.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "esp_xiaozhi_chat.h"
#include "esp_xiaozhi_info.h"
#include "esp_mcp_engine.h"
#include "esp_mcp_property.h"
#include "esp_mcp_tool.h"

#include "decoder/impl/esp_opus_dec.h"
#include "encoder/impl/esp_opus_enc.h"

static const char *TAG = "bsp_ai";

#define AI_NVS_NS               "ai_cfg"
#define AI_NVS_KEY_URL          "ota_url"
#define AI_LOW_BAT_BLOCK_MV     3550
#define AI_UPLINK_RATE_HZ       16000
#define AI_DOWNLINK_RATE_HZ     48000
#define AI_SILENCE_US           6000000LL
#define AI_FRAME_MS             60
#define AI_UPLINK_SAMPLES       (AI_UPLINK_RATE_HZ * AI_FRAME_MS / 1000)   /* 960 */
#define AI_DOWNLINK_MAX_SAMPLES (AI_DOWNLINK_RATE_HZ * 120 / 1000)         /* 5760 (up to 120ms) */
#define AI_DL_QUEUE_LEN         28
#define AI_OPUS_MAX_BYTES       512

typedef enum {
    AI_CMD_ENTER = 1,
    AI_CMD_LEAVE,
    AI_CMD_TOGGLE,
    AI_CMD_WS_CONNECTED,
    AI_CMD_WS_DISCONNECTED,
    AI_CMD_CHANNEL_OPENED,
    AI_CMD_CHANNEL_CLOSED,
    AI_CMD_SERVER_GOODBYE,
    AI_CMD_TTS_DRAINED,
} ai_cmd_type_t;

typedef struct {
    uint16_t len;
    uint32_t gen;
    uint8_t data[AI_OPUS_MAX_BYTES];
} ai_opus_pkt_t;

static portMUX_TYPE s_st_lock = portMUX_INITIALIZER_UNLOCKED;
static bsp_ai_status_t s_st = {0};
static bsp_ai_app_hooks_t s_hooks = {0};
static char s_server_url[256] = {0};

static bool s_inited = false;
static volatile bool s_want_session = false;
static volatile bool s_connected = false;
static volatile bool s_channel_open = false;
static volatile bool s_uplink_en = false;
static volatile bool s_tts_streaming = false;
static volatile bool s_dl_playing = false;
static volatile bool s_audio_tasks_run = false;
static volatile uint32_t s_play_gen = 1;
static volatile uint32_t s_session_gen = 0;

static QueueHandle_t s_cmd_q = NULL;
static QueueHandle_t s_dl_q = NULL;
static SemaphoreHandle_t s_tx_mux = NULL;
static TaskHandle_t s_ctrl_task = NULL;
static TaskHandle_t s_uplink_task = NULL;
static TaskHandle_t s_downlink_task = NULL;

static esp_xiaozhi_chat_handle_t s_chat = 0;
static esp_mcp_t *s_mcp = NULL;
static esp_event_handler_instance_t s_evt_inst = NULL;

static esp_audio_enc_handle_t s_opus_enc = NULL;
static esp_audio_dec_handle_t s_opus_dec = NULL;
static int s_opus_enc_out_sz = 0;

/* Static PSRAM audio working buffers */
static EXT_RAM_BSS_ATTR int16_t s_ul_pcm[AI_UPLINK_SAMPLES];
static EXT_RAM_BSS_ATTR uint8_t s_ul_opus[AI_OPUS_MAX_BYTES];
static EXT_RAM_BSS_ATTR int16_t s_dl_pcm[AI_DOWNLINK_MAX_SAMPLES];

/* ================= Status Helpers ================= */

static bsp_ai_state_t get_state_locked(void)
{
    bsp_ai_state_t st;
    portENTER_CRITICAL(&s_st_lock);
    st = s_st.state;
    portEXIT_CRITICAL(&s_st_lock);
    return st;
}

static int64_t s_last_voice_us;
static uint32_t s_noise_floor;
static uint8_t s_voice_frames;

/* Fold newlines/tabs into single spaces and truncate strictly on UTF-8 boundaries */
static void copy_subtitle_clean(char *dst, size_t dst_sz, const char *src)
{
    if (!dst || dst_sz == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t out = 0;
    bool prev_sp = true;
    const unsigned char *p = (const unsigned char *)src;
    while (*p && out + 1 < dst_sz) {
        if (*p == '\r' || *p == '\n' || *p == '\t' || *p == ' ') {
            if (!prev_sp && out + 1 < dst_sz) {
                dst[out++] = ' ';
                prev_sp = true;
            }
            p++;
            continue;
        }
        size_t clen = 1;
        if ((*p & 0xE0) == 0xC0) clen = 2;
        else if ((*p & 0xF0) == 0xE0) clen = 3;
        else if ((*p & 0xF8) == 0xF0) clen = 4;
        /* Verify full UTF-8 sequence fits before copying */
        if (out + clen >= dst_sz) break;
        bool valid = true;
        for (size_t k = 1; k < clen; k++) {
            if ((p[k] & 0xC0) != 0x80) { valid = false; break; }
        }
        if (!valid) { p++; continue; }
        for (size_t k = 0; k < clen; k++) {
            dst[out++] = (char)p[k];
        }
        p += clen;
        prev_sp = false;
    }
    while (out > 0 && dst[out - 1] == ' ') out--;
    dst[out] = '\0';
}

static void set_state_text(bsp_ai_state_t st, const char *subtitle, const char *err)
{
    char clean_sub[sizeof(s_st.subtitle)];
    if (subtitle) {
        copy_subtitle_clean(clean_sub, sizeof(clean_sub), subtitle);
    }
    portENTER_CRITICAL(&s_st_lock);
    if (st == BSP_AI_STATE_LISTENING) {
        s_last_voice_us = esp_timer_get_time();
        s_noise_floor = 48;
        s_voice_frames = 0;
    }
    s_st.state = st;
    s_st.connected = s_connected;
    s_st.session_active = s_want_session;
    if (subtitle) {
        memcpy(s_st.subtitle, clean_sub, sizeof(s_st.subtitle));
        s_st.text_seq++;
    }
    if (err) {
        snprintf(s_st.error_msg, sizeof(s_st.error_msg), "%s", err);
    } else if (st != BSP_AI_STATE_ERROR) {
        s_st.error_msg[0] = '\0';
    }
    if (st != BSP_AI_STATE_ACTIVATING) {
        s_st.activation_code[0] = '\0';
    }
    portEXIT_CRITICAL(&s_st_lock);
}

static void set_subtitle_only(const char *text)
{
    if (!text || !text[0]) return;
    char clean_sub[sizeof(s_st.subtitle)];
    copy_subtitle_clean(clean_sub, sizeof(clean_sub), text);
    if (!clean_sub[0]) return;
    portENTER_CRITICAL(&s_st_lock);
    memcpy(s_st.subtitle, clean_sub, sizeof(s_st.subtitle));
    s_st.text_seq++;
    portEXIT_CRITICAL(&s_st_lock);
}

static void set_audio_level(uint8_t lvl)
{
    portENTER_CRITICAL(&s_st_lock);
    s_st.audio_level = lvl;
    portEXIT_CRITICAL(&s_st_lock);
}

static bsp_ai_emotion_t parse_emotion(const char *emo)
{
    if (!emo) return BSP_AI_EMO_NEUTRAL;
    if (strstr(emo, "happy") || strstr(emo, "laugh") || strstr(emo, "funny") || strstr(emo, "wink")) {
        return BSP_AI_EMO_HAPPY;
    }
    if (strstr(emo, "lov") || strstr(emo, "kiss") || strstr(emo, "delicious")) {
        return BSP_AI_EMO_LOVING;
    }
    if (strstr(emo, "think") || strstr(emo, "confus") || strstr(emo, "curious")) {
        return BSP_AI_EMO_THINKING;
    }
    if (strstr(emo, "surpris") || strstr(emo, "shock") || strstr(emo, "cool")) {
        return BSP_AI_EMO_SURPRISED;
    }
    if (strstr(emo, "sad") || strstr(emo, "cry") || strstr(emo, "sleep")) {
        return BSP_AI_EMO_SAD;
    }
    if (strstr(emo, "angr") || strstr(emo, "embarrass")) {
        return BSP_AI_EMO_ANGRY;
    }
    return BSP_AI_EMO_NEUTRAL;
}

static void post_cmd(ai_cmd_type_t cmd)
{
    if (s_cmd_q) {
        xQueueSend(s_cmd_q, &cmd, 0);
    }
}

/* ================= NVS Server URL (Internal RAM Task Only!) ================= */

static void nvs_load_server_url(void)
{
    snprintf(s_server_url, sizeof(s_server_url), "%s", CONFIG_XIAOZHI_OTA_URL);
    nvs_handle_t h;
    if (nvs_open(AI_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        char buf[256] = {0};
        size_t sz = sizeof(buf);
        if (nvs_get_str(h, AI_NVS_KEY_URL, buf, &sz) == ESP_OK && buf[0] != '\0') {
            snprintf(s_server_url, sizeof(s_server_url), "%s", buf);
        }
        nvs_close(h);
    }
    esp_xiaozhi_chat_set_ota_url(s_server_url);
}

void bsp_ai_get_server_url(char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return;
    portENTER_CRITICAL(&s_st_lock);
    snprintf(out, out_sz, "%s", s_server_url[0] ? s_server_url : CONFIG_XIAOZHI_OTA_URL);
    portEXIT_CRITICAL(&s_st_lock);
}

esp_err_t bsp_ai_set_server_url(const char *url)
{
    const char *val = (url && url[0]) ? url : CONFIG_XIAOZHI_OTA_URL;
    nvs_handle_t h;
    esp_err_t err = nvs_open(AI_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_str(h, AI_NVS_KEY_URL, val);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) return err;
    portENTER_CRITICAL(&s_st_lock);
    snprintf(s_server_url, sizeof(s_server_url), "%s", val);
    portEXIT_CRITICAL(&s_st_lock);
    esp_xiaozhi_chat_set_ota_url(val);

    ESP_LOGI(TAG, "Saved AI server URL: %s", val);
    return err;
}

static esp_err_t save_direct_ws_to_keystore(const char *ws_url)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open("websocket", NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    nvs_set_str(h, "url", ws_url);
    nvs_set_str(h, "token", "");
    nvs_set_i32(h, "version", 1);
    err = nvs_commit(h);
    nvs_close(h);
    return err;
}

/* ================= 17 TactOrb Live App Automation MCP Tools ================= */

static bool str_contains_ci(const char *hay, const char *needle)
{
    if (!hay || !needle || !needle[0]) return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

static const char *normalize_page_key(const char *raw)
{
    if (!raw || !raw[0]) return NULL;
    if (str_contains_ci(raw, "home") || str_contains_ci(raw, "主表盘") ||
        str_contains_ci(raw, "主页") || str_contains_ci(raw, "首页") ||
        str_contains_ci(raw, "桌面")) return "home";
    if (str_contains_ci(raw, "quick") || str_contains_ci(raw, "control") ||
        str_contains_ci(raw, "控制中心") || str_contains_ci(raw, "快捷")) return "quick";
    if (str_contains_ci(raw, "launcher") || str_contains_ci(raw, "apps") ||
        str_contains_ci(raw, "应用中心") || str_contains_ci(raw, "应用") ||
        str_contains_ci(raw, "菜单")) return "launcher";
    if (str_contains_ci(raw, "wallet") || str_contains_ci(raw, "nfc") ||
        str_contains_ci(raw, "card") || str_contains_ci(raw, "卡包") ||
        str_contains_ci(raw, "门禁")) return "wallet";
    if (str_contains_ci(raw, "focus") || str_contains_ci(raw, "pomodoro") ||
        str_contains_ci(raw, "timer") || str_contains_ci(raw, "番茄") ||
        str_contains_ci(raw, "专注")) return "focus";
    if (str_contains_ci(raw, "edit") || str_contains_ci(raw, "watchface") ||
        str_contains_ci(raw, "表盘编辑") || str_contains_ci(raw, "换表盘")) return "edit";
    if (str_contains_ci(raw, "haptic") || str_contains_ci(raw, "vibrat") ||
        str_contains_ci(raw, "触觉") || str_contains_ci(raw, "震动")) return "haptic";
    if (str_contains_ci(raw, "setting") || str_contains_ci(raw, "设置")) return "settings";
    if (str_contains_ci(raw, "wifi") || str_contains_ci(raw, "wi-fi") ||
        str_contains_ci(raw, "配网") || str_contains_ci(raw, "网络")) return "wifi";
    if (str_contains_ci(raw, "glance") || str_contains_ci(raw, "overview") ||
        str_contains_ci(raw, "概览") || str_contains_ci(raw, "今日")) return "glance";
    if (str_contains_ci(raw, "dock") || str_contains_ci(raw, "底座")) return "dock";
    if (str_contains_ci(raw, "dice") || str_contains_ci(raw, "骰子") ||
        str_contains_ci(raw, "筛子") || str_contains_ci(raw, "色子") ||
        str_contains_ci(raw, "shaizi") || str_contains_ci(raw, "touzi") ||
        str_contains_ci(raw, "摇骰") || str_contains_ci(raw, "摇筛") ||
        str_contains_ci(raw, "掷")) return "dice";
    if (str_contains_ci(raw, "wood") || str_contains_ci(raw, "fish") ||
        str_contains_ci(raw, "木鱼") || str_contains_ci(raw, "功德") ||
        str_contains_ci(raw, "muyu") || str_contains_ci(raw, "敲")) return "woodfish";
    if (str_contains_ci(raw, "ratchet") || str_contains_ci(raw, "dial") ||
        str_contains_ci(raw, "fidget") || str_contains_ci(raw, "棘轮") ||
        str_contains_ci(raw, "转盘") || str_contains_ci(raw, "解压")) return "ratchet";
    if (str_contains_ci(raw, "pet") || str_contains_ci(raw, "宠物") ||
        str_contains_ci(raw, "撸猫") || str_contains_ci(raw, "小宠")) return "pet";
    if (str_contains_ci(raw, "about") || str_contains_ci(raw, "关于")) return "about";
    if (str_contains_ci(raw, "diag") || str_contains_ci(raw, "诊断")) return "diag";
    return NULL;
}

static int parse_watchface_idx(const char *raw)
{
    if (!raw || !raw[0]) return -1;
    if (strcmp(raw, "0") == 0 || str_contains_ci(raw, "orbit") ||
        str_contains_ci(raw, "精密") || str_contains_ci(raw, "刻度")) return 0;
    if (strcmp(raw, "1") == 0 || str_contains_ci(raw, "analog") ||
        str_contains_ci(raw, "经典") || str_contains_ci(raw, "指针")) return 1;
    if (strcmp(raw, "2") == 0 || str_contains_ci(raw, "split") ||
        str_contains_ci(raw, "minimal") || str_contains_ci(raw, "极简") ||
        str_contains_ci(raw, "大字")) return 2;
    return -1;
}

static int parse_haptic_preset(const char *raw)
{
    if (!raw || !raw[0]) return 1;
    if (strcmp(raw, "0") == 0 || str_contains_ci(raw, "soft") ||
        str_contains_ci(raw, "light") || str_contains_ci(raw, "low") ||
        str_contains_ci(raw, "轻柔") || str_contains_ci(raw, "弱")) return 0;
    if (strcmp(raw, "1") == 0 || str_contains_ci(raw, "standard") ||
        str_contains_ci(raw, "medium") || str_contains_ci(raw, "normal") ||
        str_contains_ci(raw, "标准") || str_contains_ci(raw, "中")) return 1;
    if (strcmp(raw, "2") == 0 || str_contains_ci(raw, "strong") ||
        str_contains_ci(raw, "high") || str_contains_ci(raw, "heavy") ||
        str_contains_ci(raw, "强劲") || str_contains_ci(raw, "强")) return 2;
    return -1;
}

static int parse_ratchet_mode(const char *raw)
{
    if (!raw || !raw[0] || str_contains_ci(raw, "keep") || str_contains_ci(raw, "保持")) return -1;
    if (strcmp(raw, "0") == 0 || str_contains_ci(raw, "aperture") ||
        str_contains_ci(raw, "camera") || str_contains_ci(raw, "相机") ||
        str_contains_ci(raw, "光圈")) return 0;
    if (strcmp(raw, "1") == 0 || str_contains_ci(raw, "crown") ||
        str_contains_ci(raw, "watch") || str_contains_ci(raw, "瑞士") ||
        str_contains_ci(raw, "表冠")) return 1;
    if (strcmp(raw, "2") == 0 || str_contains_ci(raw, "lock") ||
        str_contains_ci(raw, "heavy") || str_contains_ci(raw, "机械") ||
        str_contains_ci(raw, "重锁")) return 2;
    return -1;
}

static const char *page_key_to_cn(const char *key)
{
    if (!key) return "主表盘";
    if (strcmp(key, "home") == 0)     return "主表盘";
    if (strcmp(key, "quick") == 0)    return "控制中心";
    if (strcmp(key, "launcher") == 0) return "应用中心";
    if (strcmp(key, "wallet") == 0)   return "卡包";
    if (strcmp(key, "focus") == 0)    return "番茄钟";
    if (strcmp(key, "edit") == 0)     return "表盘编辑";
    if (strcmp(key, "settings") == 0) return "设置";
    if (strcmp(key, "wifi") == 0)     return "配网";
    if (strcmp(key, "glance") == 0)   return "今日概览";
    if (strcmp(key, "dock") == 0)     return "底座";
    if (strcmp(key, "dice") == 0)     return "骰子";
    if (strcmp(key, "woodfish") == 0) return "木鱼";
    if (strcmp(key, "ratchet") == 0)  return "棘轮";
    if (strcmp(key, "pet") == 0)      return "电子宠物";
    if (strcmp(key, "haptic") == 0)   return "触觉设置";
    if (strcmp(key, "about") == 0)    return "关于设备";
    if (strcmp(key, "diag") == 0)     return "硬件诊断";
    return "主表盘";
}

static esp_mcp_value_t mcp_device_get_status(const esp_mcp_property_list_t *props)
{
    (void)props;
    bsp_battery_info_t bat = {0};
    bsp_power_read_battery(&bat);
    bsp_ioexp_status_t io = {0};
    bsp_ioexp_read_status(&io);
    bsp_audio_status_t au = {0};
    bsp_audio_get_status(&au);
    bsp_nfc_status_t nfc = {0};
    bsp_nfc_get_status(&nfc);
    bsp_haptic_status_t hap = {0};
    bsp_haptic_get_status(&hap);
    bsp_wifi_time_status_t wt = {0};
    bsp_wifi_time_get_status(&wt);

    const char *nfc_str = (nfc.mode == BSP_NFC_MODE_CARD2) ? "2号门禁卡" :
                          (nfc.mode == BSP_NFC_MODE_CARD1) ? "1号门禁卡" :
                          (nfc.mode == BSP_NFC_MODE_CE)    ? "碰一碰分享" : "空闲";
    const char *hap_str = (!hap.ready) ? "关闭" :
                          (hap.gain_pct <= 48) ? "轻柔" :
                          (hap.gain_pct <= 74) ? "标准" : "强劲";
    const char *wifi_str = (wt.state == BSP_WIFI_STATE_CONNECTED) ? "已连接" :
                           (wt.state == BSP_WIFI_STATE_PORTAL) ? "配网中" :
                           (wt.state == BSP_WIFI_STATE_CONNECTING) ? "连接中" : "未连接";
    bool dark = s_hooks.get_dark_theme ? s_hooks.get_dark_theme() : true;
    const char *cur_page = s_hooks.get_current_page ? s_hooks.get_current_page() : "home";
    const char *face_name = s_hooks.get_watchface_name ? s_hooks.get_watchface_name() : "精密刻度";
    unsigned merit = s_hooks.get_woodfish_count ? s_hooks.get_woodfish_count() : 0;
    int focus_sec = 0;
    bool focus_rest = false, focus_paused = false;
    bool focus_active = s_hooks.get_focus_state ?
                        s_hooks.get_focus_state(&focus_sec, &focus_rest, &focus_paused) : false;

    char focus_buf[80];
    if (focus_active) {
        snprintf(focus_buf, sizeof(focus_buf), "%s中剩余%d分%d秒%s",
                 focus_rest ? "休息" : "专注", focus_sec / 60, focus_sec % 60,
                 focus_paused ? "（已暂停）" : "");
    } else {
        snprintf(focus_buf, sizeof(focus_buf), "未运行");
    }

    char buf[512];
    snprintf(buf, sizeof(buf),
             "设备状态：当前页面%s，表盘%s，电量%u%%（%s），亮度%u%%，音量%u%%，%s主题，"
             "震动强度%s，网络%s，门禁卡%s，番茄钟%s，木鱼累计功德%u。"
             "请直接用自然中文口语回答，不要念出英文或符号。",
             page_key_to_cn(cur_page),
             face_name ? face_name : "精密刻度",
             (unsigned)bat.percent,
             (bat.charging || (io.ready && io.mag_charging)) ? "充电中" : "未充电",
             (unsigned)bsp_display_get_brightness(), (unsigned)au.volume,
             dark ? "深色" : "浅色",
             hap_str, wifi_str, nfc_str, focus_buf, merit);
    ESP_LOGI(TAG, "MCP get_status -> %s", buf);
    return esp_mcp_value_create_string(buf);
}

static esp_mcp_value_t mcp_ui_navigate(const esp_mcp_property_list_t *props)
{
    const char *raw = esp_mcp_property_list_get_property_string(props, "page");
    const char *key = normalize_page_key(raw);
    if (!key) {
        return esp_mcp_value_create_string("未识别该页面，请改用主表盘、控制中心、卡包、番茄钟、设置、骰子、木鱼、棘轮或电子宠物。");
    }
    /* Defense-in-depth: if the LLM uses ui.navigate for interactive toys (e.g. dice/woodfish/ratchet/pet),
     * automatically trigger the live animation so the screen comes alive instead of sitting idle. */
    if (strcmp(key, "dice") == 0 && s_hooks.on_roll_dice) {
        s_hooks.on_roll_dice();
        bsp_haptic_play_async(HAP_IMPACT);
        ESP_LOGI(TAG, "MCP ui.navigate(%s) -> auto roll_dice", raw ? raw : "dice");
        return esp_mcp_value_create_string("已打开骰子并在屏幕上开始摇动，请用简短自然中文提醒用户看屏幕结果，不要编造点数，不要念英文。");
    }
    if (strcmp(key, "woodfish") == 0 && s_hooks.on_knock_woodfish) {
        int cnt = (raw && (str_contains_ci(raw, "敲") || str_contains_ci(raw, "功德") ||
                           str_contains_ci(raw, "knock"))) ? 3 : 1;
        s_hooks.on_knock_woodfish(cnt);
        unsigned before = s_hooks.get_woodfish_count ? s_hooks.get_woodfish_count() : 0;
        char buf[192];
        snprintf(buf, sizeof(buf), "已打开木鱼并敲击%d下，累计功德%u。请用简短自然中文回复，不要念英文或符号。",
                 cnt, before + (unsigned)cnt);
        ESP_LOGI(TAG, "MCP ui.navigate(%s) -> auto knock_woodfish(%d)", raw ? raw : "woodfish", cnt);
        return esp_mcp_value_create_string(buf);
    }
    if (strcmp(key, "ratchet") == 0 && s_hooks.on_spin_ratchet) {
        s_hooks.on_spin_ratchet(-1);
        ESP_LOGI(TAG, "MCP ui.navigate(%s) -> auto spin_ratchet", raw ? raw : "ratchet");
        return esp_mcp_value_create_string("已打开棘轮并开始旋转。请用简短自然中文回复，不要念英文或符号。");
    }
    if (strcmp(key, "pet") == 0 && s_hooks.on_pet_companion) {
        s_hooks.on_pet_companion();
        ESP_LOGI(TAG, "MCP ui.navigate(%s) -> auto pet_companion", raw ? raw : "pet");
        return esp_mcp_value_create_string("已打开电子宠物并抚摸了它，它正开心得呼噜呼噜的。请用简短自然中文回复，不要念英文或符号。");
    }
    if (s_hooks.on_navigate) s_hooks.on_navigate(key);
    bsp_haptic_play_async(HAP_SELECTION);
    char buf[192];
    snprintf(buf, sizeof(buf), "已打开%s页面。请用简短自然中文回复，不要念英文或符号。", page_key_to_cn(key));
    ESP_LOGI(TAG, "MCP ui.navigate -> %s (raw=%s)", key, raw ? raw : "");
    return esp_mcp_value_create_string(buf);
}

static esp_mcp_value_t mcp_ui_go_back(const esp_mcp_property_list_t *props)
{
    bool to_home = esp_mcp_property_list_get_property_bool(props, "home");
    if (s_hooks.on_go_back) s_hooks.on_go_back(to_home);
    bsp_haptic_play_async(HAP_SELECTION);
    ESP_LOGI(TAG, "MCP ui.go_back -> home=%d", (int)to_home);
    return esp_mcp_value_create_string(to_home ? "已返回主表盘。请用简短自然中文回复。"
                                               : "已返回上一页。请用简短自然中文回复。");
}

static esp_mcp_value_t mcp_device_set_brightness(const esp_mcp_property_list_t *props)
{
    int lvl = esp_mcp_property_list_get_property_int(props, "level");
    if (lvl < 10) lvl = 10;
    if (lvl > 100) lvl = 100;
    if (s_hooks.on_set_brightness) {
        /* Let Core 1 jump to Control Center and smoothly animate both arc & hardware brightness */
        s_hooks.on_set_brightness((uint8_t)lvl);
    } else {
        bsp_display_set_brightness((uint8_t)lvl);
    }
    bsp_haptic_play_async(HAP_SELECTION);
    char buf[192];
    snprintf(buf, sizeof(buf), "已打开控制中心并将屏幕亮度调至%d%%。请用简短自然中文回复，不要念英文或符号。", lvl);
    ESP_LOGI(TAG, "MCP set_brightness -> %d%% (open quick)", lvl);
    return esp_mcp_value_create_string(buf);
}

static esp_mcp_value_t mcp_device_set_volume(const esp_mcp_property_list_t *props)
{
    int lvl = esp_mcp_property_list_get_property_int(props, "level");
    if (lvl < 0) lvl = 0;
    if (lvl > 100) lvl = 100;
    if (s_hooks.on_set_volume) {
        /* Let Core 1 open Control Center volume capsule and smoothly animate both bar & hardware volume */
        s_hooks.on_set_volume((uint8_t)lvl);
    } else {
        bsp_audio_set_volume((uint8_t)lvl);
    }
    bsp_haptic_play_async(HAP_SELECTION);
    char buf[192];
    if (lvl == 0) {
        snprintf(buf, sizeof(buf), "已打开控制中心并将设备静音。请用简短自然中文回复，不要念英文或符号。");
    } else {
        snprintf(buf, sizeof(buf), "已打开控制中心并将音量调至%d%%。请用简短自然中文回复，不要念英文或符号。", lvl);
    }
    ESP_LOGI(TAG, "MCP set_volume -> %d%% (open quick)", lvl);
    return esp_mcp_value_create_string(buf);
}

static esp_mcp_value_t mcp_device_set_theme(const esp_mcp_property_list_t *props)
{
    const char *mode = esp_mcp_property_list_get_property_string(props, "mode");
    bool dark = !(mode && (str_contains_ci(mode, "light") || str_contains_ci(mode, "day") ||
                           str_contains_ci(mode, "浅") || str_contains_ci(mode, "白")));
    if (s_hooks.on_set_theme) s_hooks.on_set_theme(dark);
    bsp_haptic_play_async(HAP_CONFIRM);
    ESP_LOGI(TAG, "MCP set_theme -> %s", dark ? "dark" : "light");
    return esp_mcp_value_create_string(dark ? "已切换为深色主题。请用简短自然中文回复。"
                                            : "已切换为浅色主题。请用简短自然中文回复。");
}

static esp_mcp_value_t mcp_device_set_watchface(const esp_mcp_property_list_t *props)
{
    const char *raw = esp_mcp_property_list_get_property_string(props, "face");
    int idx = parse_watchface_idx(raw);
    if (idx < 0) {
        return esp_mcp_value_create_string("未识别该表盘样式，可选精密刻度、经典指针或极简大字。");
    }
    static const char *s_face_cn[3] = { "精密刻度", "经典指针", "极简大字" };
    if (s_hooks.on_set_watchface) s_hooks.on_set_watchface(idx);
    char buf[192];
    snprintf(buf, sizeof(buf), "已切换为%s表盘并返回主表盘。请用简短自然中文回复，不要念英文或符号。", s_face_cn[idx]);
    ESP_LOGI(TAG, "MCP set_watchface -> %s (%d)", s_face_cn[idx], idx);
    return esp_mcp_value_create_string(buf);
}

static esp_mcp_value_t mcp_device_set_haptic_preset(const esp_mcp_property_list_t *props)
{
    const char *raw = esp_mcp_property_list_get_property_string(props, "preset");
    int idx = parse_haptic_preset(raw);
    if (idx < 0) {
        return esp_mcp_value_create_string("未识别触觉档位，可选轻柔、标准或强劲。");
    }
    static const char *s_names_cn[3] = { "轻柔", "标准", "强劲" };
    if (s_hooks.on_set_haptic_preset) {
        s_hooks.on_set_haptic_preset(idx);
    } else {
        static const uint8_t s_gains[3] = { 42, 64, 88 };
        bsp_haptic_set_gain(s_gains[idx]);
        bsp_haptic_play_async(BSP_HAPTIC_CLICK);
    }
    char buf[192];
    snprintf(buf, sizeof(buf), "已打开触觉设置，震动强度已设为%s。请用简短自然中文回复，不要念英文或符号。", s_names_cn[idx]);
    ESP_LOGI(TAG, "MCP set_haptic_preset -> %s", s_names_cn[idx]);
    return esp_mcp_value_create_string(buf);
}

static esp_mcp_value_t mcp_nfc_switch_card(const esp_mcp_property_list_t *props)
{
    int card = esp_mcp_property_list_get_property_int(props, "card");
    if (card != 1 && card != 2) {
        return esp_mcp_value_create_string("仅支持切换到1号卡或2号卡。");
    }
    bsp_nfc_mode_t m = (card == 2) ? BSP_NFC_MODE_CARD2 : BSP_NFC_MODE_CARD1;
    esp_err_t err = bsp_nfc_set_mode(m);
    if (s_hooks.on_nfc_select_card) s_hooks.on_nfc_select_card(card - 1);
    if (err == ESP_OK) {
        bsp_haptic_play_async(card == 2 ? BSP_HAPTIC_DOUBLE : HAP_IMPACT);
    } else {
        bsp_haptic_play_async(HAP_ERROR);
    }
    char buf[192];
    snprintf(buf, sizeof(buf), "%s打开卡包并切换到%d号门禁卡。请用简短自然中文回复，不要念英文或符号。",
             err == ESP_OK ? "已" : "尝试", card);
    ESP_LOGI(TAG, "MCP nfc.switch_card -> card %d (%s, open wallet)", card, esp_err_to_name(err));
    return esp_mcp_value_create_string(buf);
}

static esp_mcp_value_t mcp_nfc_start_share(const esp_mcp_property_list_t *props)
{
    (void)props;
    if (s_hooks.on_nfc_select_card) s_hooks.on_nfc_select_card(2);
    bsp_haptic_play_async(HAP_CONFIRM);
    ESP_LOGI(TAG, "MCP nfc.start_share (open wallet card 3)");
    return esp_mcp_value_create_string("已打开卡包第3张卡并开启碰一碰分享模式。请用简短自然中文回复，不要念英文或符号。");
}

static esp_mcp_value_t mcp_focus_start(const esp_mcp_property_list_t *props)
{
    int mins = esp_mcp_property_list_get_property_int(props, "minutes");
    if (mins < 1) mins = 25;
    if (mins > 120) mins = 120;
    if (s_hooks.on_focus_start) s_hooks.on_focus_start(mins);
    bsp_haptic_play_async(HAP_SUCCESS);
    char buf[192];
    snprintf(buf, sizeof(buf), "已打开番茄钟并开始%d分钟专注倒计时。请用简短自然中文回复，不要念英文或符号。", mins);
    ESP_LOGI(TAG, "MCP focus.start -> %d min (open focus)", mins);
    return esp_mcp_value_create_string(buf);
}

static esp_mcp_value_t mcp_focus_control(const esp_mcp_property_list_t *props)
{
    const char *act = esp_mcp_property_list_get_property_string(props, "action");
    int mins = esp_mcp_property_list_get_property_int(props, "minutes");
    if (!act || !act[0]) {
        return esp_mcp_value_create_string("请指定番茄钟操作：暂停、继续、休息或停止。");
    }
    bool pause = str_contains_ci(act, "pause") || str_contains_ci(act, "暂停");
    if (pause || str_contains_ci(act, "resume") || str_contains_ci(act, "continue") || str_contains_ci(act, "继续")) {
        bool paused = false;
        if (!s_hooks.get_focus_state || !s_hooks.get_focus_state(NULL, NULL, &paused))
            return esp_mcp_value_create_string("当前没有进行中的番茄钟。");
        if (paused == pause)
            return esp_mcp_value_create_string(paused ? "番茄钟已经暂停。" : "番茄钟已经在运行。");
        if (!s_hooks.on_focus_pause) return esp_mcp_value_create_string("番茄钟暂不可用。");
        s_hooks.on_focus_pause(pause);
        ESP_LOGI(TAG, "MCP focus.control -> %s", pause ? "pause" : "resume");
        return esp_mcp_value_create_string(pause ? "已暂停番茄钟倒计时。请用简短自然中文回复。"
                                                 : "已继续番茄钟倒计时。请用简短自然中文回复。");
    }
    if (str_contains_ci(act, "rest") || str_contains_ci(act, "break") || str_contains_ci(act, "休息")) {
        if (mins < 1) mins = 5;
        if (mins > 30) mins = 30;
        if (s_hooks.on_focus_rest) s_hooks.on_focus_rest(mins);
        char buf[192];
        snprintf(buf, sizeof(buf), "已打开番茄钟并开始%d分钟休息倒计时。请用简短自然中文回复，不要念英文或符号。", mins);
        ESP_LOGI(TAG, "MCP focus.control -> rest %d min", mins);
        return esp_mcp_value_create_string(buf);
    }
    if (str_contains_ci(act, "stop") || str_contains_ci(act, "end") || str_contains_ci(act, "结束") ||
        str_contains_ci(act, "停止")) {
        if (s_hooks.on_focus_stop) s_hooks.on_focus_stop();
        ESP_LOGI(TAG, "MCP focus.control -> stop");
        return esp_mcp_value_create_string("已停止当前番茄钟。请用简短自然中文回复。");
    }
    return esp_mcp_value_create_string("未识别该番茄钟操作，请使用暂停、继续、休息或停止。");
}

static esp_mcp_value_t mcp_fun_play_haptic(const esp_mcp_property_list_t *props)
{
    const char *pat = esp_mcp_property_list_get_property_string(props, "pattern");
    bsp_haptic_effect_t fx = HAP_CONFIRM;
    const char *cn = "确认";
    if (pat) {
        if (str_contains_ci(pat, "tick") || str_contains_ci(pat, "轻")) { fx = HAP_SELECTION; cn = "轻点"; }
        else if (str_contains_ci(pat, "success") || str_contains_ci(pat, "成功")) { fx = HAP_SUCCESS; cn = "成功"; }
        else if (str_contains_ci(pat, "thump") || str_contains_ci(pat, "重")) { fx = BSP_HAPTIC_THUMP; cn = "重击"; }
    }
    bsp_haptic_play_async(fx);
    char buf[192];
    snprintf(buf, sizeof(buf), "已播放%s震动反馈。请用简短自然中文回复，不要念英文或符号。", cn);
    ESP_LOGI(TAG, "MCP fun.play_haptic -> %s", cn);
    return esp_mcp_value_create_string(buf);
}

static esp_mcp_value_t mcp_fun_roll_dice(const esp_mcp_property_list_t *props)
{
    (void)props;
    if (s_hooks.on_roll_dice) s_hooks.on_roll_dice();
    bsp_haptic_play_async(HAP_IMPACT);
    ESP_LOGI(TAG, "MCP fun.roll_dice (open dice & toss)");
    return esp_mcp_value_create_string("已打开骰子页面并正在屏幕上真实摇动，请只用一句简短自然的中文口语提醒用户看屏幕结果，不要编造点数，不要念出任何英文或符号。");
}

static esp_mcp_value_t mcp_fun_knock_woodfish(const esp_mcp_property_list_t *props)
{
    int count = esp_mcp_property_list_get_property_int(props, "count");
    if (count < 1) count = 3;
    if (count > 10) count = 10;
    unsigned before = s_hooks.get_woodfish_count ? s_hooks.get_woodfish_count() : 0;
    if (s_hooks.on_knock_woodfish) s_hooks.on_knock_woodfish(count);
    char buf[224];
    snprintf(buf, sizeof(buf), "已打开木鱼并连续敲击%d下，累计功德%u。请只用一句简短自然的中文口语回复，不要念出任何英文或符号。",
             count, before + (unsigned)count);
    ESP_LOGI(TAG, "MCP fun.knock_woodfish -> %d knocks", count);
    return esp_mcp_value_create_string(buf);
}

static esp_mcp_value_t mcp_fun_spin_ratchet(const esp_mcp_property_list_t *props)
{
    const char *raw = esp_mcp_property_list_get_property_string(props, "mode");
    int mode = parse_ratchet_mode(raw);
    if (s_hooks.on_spin_ratchet) s_hooks.on_spin_ratchet(mode);
    static const char *s_modes_cn[3] = { "相机光圈", "瑞士表冠", "机械重锁" };
    char buf[192];
    if (mode >= 0 && mode <= 2) {
        snprintf(buf, sizeof(buf), "已打开棘轮并切换为%s模式开始旋转。请用简短自然中文回复，不要念英文或符号。", s_modes_cn[mode]);
    } else {
        snprintf(buf, sizeof(buf), "已打开棘轮并开始旋转。请用简短自然中文回复，不要念英文或符号。");
    }
    ESP_LOGI(TAG, "MCP fun.spin_ratchet -> mode=%d", mode);
    return esp_mcp_value_create_string(buf);
}

static esp_mcp_value_t mcp_fun_pet_companion(const esp_mcp_property_list_t *props)
{
    (void)props;
    if (s_hooks.on_pet_companion) s_hooks.on_pet_companion();
    ESP_LOGI(TAG, "MCP fun.pet_companion (open pet & stroke)");
    return esp_mcp_value_create_string("已打开电子宠物并抚摸了它，它正开心得呼噜呼噜的。请用简短自然中文回复，不要念英文或符号。");
}

static esp_err_t register_tactorb_mcp_tools(esp_mcp_t *mcp)
{
    esp_mcp_tool_t *t = NULL;

    t = esp_mcp_tool_create("self.device.get_status",
                            "查询设备实时状态：当前页面、表盘、电量、充电、亮度、音量、主题、触觉强度、网络、门禁卡、番茄钟和木鱼功德数。",
                            mcp_device_get_status);
    if (t) esp_mcp_add_tool(mcp, t);

    t = esp_mcp_tool_create("self.ui.navigate",
                            "纯界面跳转：打开指定页面。page填中文页名：主表盘、控制中心、应用中心、卡包、番茄钟、表盘编辑、设置、配网、概览、底座、触觉、关于、诊断。摇骰子、敲木鱼、转棘轮、摸宠物请直接用对应互动工具。",
                            mcp_ui_navigate);
    if (t) {
        esp_mcp_tool_add_property(t, esp_mcp_property_create("page", ESP_MCP_PROPERTY_TYPE_STRING));
        esp_mcp_add_tool(mcp, t);
    }

    t = esp_mcp_tool_create("self.ui.go_back",
                            "返回上一页；将home设为真则直接返回主表盘首页。",
                            mcp_ui_go_back);
    if (t) {
        esp_mcp_tool_add_property(t, esp_mcp_property_create_with_bool("home", false));
        esp_mcp_add_tool(mcp, t);
    }

    t = esp_mcp_tool_create("self.device.set_brightness",
                            "调节屏幕亮度(10到100)：自动打开控制中心并平滑动画调节屏幕亮度。",
                            mcp_device_set_brightness);
    if (t) {
        esp_mcp_tool_add_property(t, esp_mcp_property_create_with_range("level", 10, 100));
        esp_mcp_add_tool(mcp, t);
    }

    t = esp_mcp_tool_create("self.device.set_volume",
                            "调节设备音量(0静音到100最大)：自动打开控制中心弹出音量条并平滑调节音量。",
                            mcp_device_set_volume);
    if (t) {
        esp_mcp_tool_add_property(t, esp_mcp_property_create_with_range("level", 0, 100));
        esp_mcp_add_tool(mcp, t);
    }

    t = esp_mcp_tool_create("self.device.set_theme",
                            "切换深色或浅色主题：mode填深色或浅色。",
                            mcp_device_set_theme);
    if (t) {
        esp_mcp_tool_add_property(t, esp_mcp_property_create_with_string("mode", "深色"));
        esp_mcp_add_tool(mcp, t);
    }

    t = esp_mcp_tool_create("self.device.set_watchface",
                            "切换主表盘并返回首页：face填精密刻度、经典指针或极简大字。",
                            mcp_device_set_watchface);
    if (t) {
        esp_mcp_tool_add_property(t, esp_mcp_property_create("face", ESP_MCP_PROPERTY_TYPE_STRING));
        esp_mcp_add_tool(mcp, t);
    }

    t = esp_mcp_tool_create("self.device.set_haptic_preset",
                            "设置马达震动触觉强度并打开触觉设置：preset填轻柔、标准或强劲。",
                            mcp_device_set_haptic_preset);
    if (t) {
        esp_mcp_tool_add_property(t, esp_mcp_property_create_with_string("preset", "标准"));
        esp_mcp_add_tool(mcp, t);
    }

    t = esp_mcp_tool_create("self.nfc.switch_card",
                            "打开卡包并切换到1号或2号门禁卡(card填1或2)。",
                            mcp_nfc_switch_card);
    if (t) {
        esp_mcp_tool_add_property(t, esp_mcp_property_create_with_range("card", 1, 2));
        esp_mcp_add_tool(mcp, t);
    }

    t = esp_mcp_tool_create("self.nfc.start_share",
                            "打开卡包第3张卡并开启碰一碰分享模式。",
                            mcp_nfc_start_share);
    if (t) esp_mcp_add_tool(mcp, t);

    t = esp_mcp_tool_create("self.focus.start",
                            "打开番茄钟专注界面并开始倒计时(minutes填1到120分钟，默认25)。",
                            mcp_focus_start);
    if (t) {
        esp_mcp_tool_add_property(t, esp_mcp_property_create_with_int_and_range("minutes", 25, 1, 120));
        esp_mcp_add_tool(mcp, t);
    }

    t = esp_mcp_tool_create("self.focus.control",
                            "控制番茄钟：action填暂停、继续、休息或停止，休息时可填minutes(1到30分钟)。",
                            mcp_focus_control);
    if (t) {
        esp_mcp_tool_add_property(t, esp_mcp_property_create("action", ESP_MCP_PROPERTY_TYPE_STRING));
        esp_mcp_tool_add_property(t, esp_mcp_property_create_with_int_and_range("minutes", 5, 1, 30));
        esp_mcp_add_tool(mcp, t);
    }

    t = esp_mcp_tool_create("self.fun.roll_dice",
                            "摇骰子、摇筛子、掷骰子、抛色子：立即打开骰子界面并真实摇动投掷。用户要求摇骰子或摇筛子时必须调用此工具，不要口头编造点数。",
                            mcp_fun_roll_dice);
    if (t) esp_mcp_add_tool(mcp, t);

    t = esp_mcp_tool_create("self.fun.knock_woodfish",
                            "敲木鱼、电子木鱼、积功德、功德加一：立即打开木鱼界面并自动连敲count次(1到10，默认3)。用户说敲木鱼或积功德时必须调用此工具。",
                            mcp_fun_knock_woodfish);
    if (t) {
        esp_mcp_tool_add_property(t, esp_mcp_property_create_with_int_and_range("count", 3, 1, 10));
        esp_mcp_add_tool(mcp, t);
    }

    t = esp_mcp_tool_create("self.fun.spin_ratchet",
                            "玩棘轮、转棘轮、解压转盘：打开机械棘轮并自动旋转。mode可选保持、相机光圈、瑞士表冠或机械重锁。",
                            mcp_fun_spin_ratchet);
    if (t) {
        esp_mcp_tool_add_property(t, esp_mcp_property_create_with_string("mode", "保持"));
        esp_mcp_add_tool(mcp, t);
    }

    t = esp_mcp_tool_create("self.fun.pet_companion",
                            "电子宠物、撸猫、摸宠物：打开电子宠物界面并抚摸互动触发开心眨眼和呼噜震动。",
                            mcp_fun_pet_companion);
    if (t) esp_mcp_add_tool(mcp, t);

    t = esp_mcp_tool_create("self.fun.play_haptic",
                            "播放线性马达震动反馈：pattern可选轻点、确认、成功或重击。",
                            mcp_fun_play_haptic);
    if (t) {
        esp_mcp_tool_add_property(t, esp_mcp_property_create_with_string("pattern", "确认"));
        esp_mcp_add_tool(mcp, t);
    }

    return ESP_OK;
}

/* ================= Opus Encode / Decode Tasks (PSRAM Stack, NO NVS!) ================= */

static esp_err_t opus_codecs_open(void)
{
    if (!s_opus_enc) {
        esp_opus_enc_config_t enc = ESP_OPUS_ENC_CONFIG_DEFAULT();
        enc.sample_rate = AI_UPLINK_RATE_HZ;
        enc.channel = ESP_AUDIO_MONO;
        enc.bits_per_sample = ESP_AUDIO_BIT16;
        enc.bitrate = ESP_OPUS_BITRATE_AUTO;
        enc.frame_duration = ESP_OPUS_ENC_FRAME_DURATION_60_MS;
        enc.application_mode = ESP_OPUS_ENC_APPLICATION_VOIP;
        enc.complexity = 0;
        enc.enable_fec = false;
        enc.enable_dtx = true;
        enc.enable_vbr = true;

        int in_sz = 0, out_sz = 0;
        if (esp_opus_enc_open(&enc, sizeof(enc), &s_opus_enc) != ESP_AUDIO_ERR_OK || !s_opus_enc) {
            ESP_LOGE(TAG, "esp_opus_enc_open failed");
            return ESP_FAIL;
        }
        esp_opus_enc_get_frame_size(s_opus_enc, &in_sz, &out_sz);
        s_opus_enc_out_sz = (out_sz > 0 && out_sz <= AI_OPUS_MAX_BYTES) ? out_sz : AI_OPUS_MAX_BYTES;
        ESP_LOGI(TAG, "Opus enc opened: 16kHz mono 60ms (in=%d out_max=%d)", in_sz, s_opus_enc_out_sz);
    }

    if (!s_opus_dec) {
        /* Opus internally operates at 48 kHz: decoding straight to 48 kHz matches ES8311 natively
         * regardless of whether server streams 16 kHz or 24 kHz Opus packets! */
        esp_opus_dec_cfg_t dec = ESP_OPUS_DEC_CONFIG_DEFAULT();
        dec.sample_rate = AI_DOWNLINK_RATE_HZ;
        dec.channel = ESP_AUDIO_MONO;
        dec.frame_duration = ESP_OPUS_DEC_FRAME_DURATION_60_MS;
        dec.self_delimited = false;
        if (esp_opus_dec_open(&dec, sizeof(dec), &s_opus_dec) != ESP_AUDIO_ERR_OK || !s_opus_dec) {
            ESP_LOGE(TAG, "esp_opus_dec_open failed");
            return ESP_FAIL;
        }
        ESP_LOGI(TAG, "Opus dec opened: native 48kHz mono output");
    }
    return ESP_OK;
}

static void opus_codecs_close(void)
{
    if (s_opus_enc) {
        esp_opus_enc_close(s_opus_enc);
        s_opus_enc = NULL;
    }
    if (s_opus_dec) {
        esp_opus_dec_close(s_opus_dec);
        s_opus_dec = NULL;
    }
}

/* Measure raw microphone frames, never the smoothed speaker/UI envelope. */
static void track_voice_activity(const int16_t *pcm)
{
    uint32_t sum = 0;
    for (size_t i = 0; i < AI_UPLINK_SAMPLES; ++i) {
        int32_t v = pcm[i];
        sum += (uint32_t)(v < 0 ? -v : v);
    }
    uint32_t level = sum / AI_UPLINK_SAMPLES;
    portENTER_CRITICAL(&s_st_lock);
    if (s_st.state == BSP_AI_STATE_LISTENING && s_uplink_en) {
        /* Require two consecutive 60 ms frames to reject isolated clicks. */
        uint32_t threshold = s_noise_floor * 2 + 32;
        if (level >= threshold) {
            if (s_voice_frames < 2) ++s_voice_frames;
            if (s_voice_frames == 2) s_last_voice_us = esp_timer_get_time();
        } else {
            s_voice_frames = 0;
        }
        uint32_t divisor = level > s_noise_floor ? 64 : 8;
        s_noise_floor = (s_noise_floor * (divisor - 1) + level + divisor / 2) / divisor;
        if (s_noise_floor > 128) s_noise_floor = 128;
    }
    portEXIT_CRITICAL(&s_st_lock);
}

static void ai_uplink_task(void *arg)
{
    (void)arg;
    while (s_audio_tasks_run) {
        if (!s_uplink_en || !s_channel_open || !s_opus_enc || s_chat == 0) {
            if (!s_dl_playing) set_audio_level(0);
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        uint8_t lvl = 0;
        if (bsp_audio_ai_read_pcm16k(s_ul_pcm, AI_UPLINK_SAMPLES, &lvl) != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(15));
            continue;
        }
        if (!s_uplink_en || !s_channel_open) continue;
        track_voice_activity(s_ul_pcm);
        set_audio_level(lvl);

        esp_audio_enc_in_frame_t in = {
            .buffer = (uint8_t *)s_ul_pcm,
            .len = sizeof(s_ul_pcm),
        };
        esp_audio_enc_out_frame_t out = {
            .buffer = s_ul_opus,
            .len = (uint32_t)s_opus_enc_out_sz,
        };
        if (esp_opus_enc_process(s_opus_enc, &in, &out) == ESP_AUDIO_ERR_OK && out.encoded_bytes > 0) {
            if (s_tx_mux && xSemaphoreTake(s_tx_mux, pdMS_TO_TICKS(80)) == pdTRUE) {
                if (s_uplink_en && s_channel_open && s_chat != 0) {
                    (void)esp_xiaozhi_chat_send_audio_data(s_chat, (const char *)s_ul_opus, out.encoded_bytes);
                }
                xSemaphoreGive(s_tx_mux);
            }
        }
    }
    s_uplink_task = NULL;
    vTaskDeleteWithCaps(NULL);
}

static void ai_downlink_task(void *arg)
{
    (void)arg;
    ai_opus_pkt_t pkt;

    while (s_audio_tasks_run) {
        if (xQueueReceive(s_dl_q, &pkt, pdMS_TO_TICKS(40)) == pdTRUE) {
            if (pkt.gen != s_play_gen) {
                continue;
            }
            /* Explicit END_OF_TTS sentinel (len == 0): guarantees exact drain with zero race */
            if (pkt.len == 0) {
                s_dl_playing = false;
                set_audio_level(0);
                bsp_audio_ai_flush_silence();
                post_cmd(AI_CMD_TTS_DRAINED);
                continue;
            }
            if (!s_opus_dec) {
                continue;
            }
            s_dl_playing = true;

            esp_audio_dec_in_raw_t in = {
                .buffer = pkt.data,
                .len = pkt.len,
                .frame_recover = ESP_AUDIO_DEC_RECOVERY_NONE,
            };
            esp_audio_dec_out_frame_t out = {
                .buffer = (uint8_t *)s_dl_pcm,
                .len = sizeof(s_dl_pcm),
            };
            esp_audio_dec_info_t info = {0};
            if (esp_opus_dec_decode(s_opus_dec, &in, &out, &info) == ESP_AUDIO_ERR_OK &&
                out.decoded_size > 0 && out.decoded_size <= sizeof(s_dl_pcm)) {
                size_t samples_48k = out.decoded_size / sizeof(int16_t);
                uint8_t lvl = 0;
                if (pkt.gen == s_play_gen) {
                    (void)bsp_audio_ai_write_pcm48k_mono(s_dl_pcm, samples_48k, &lvl);
                    set_audio_level(lvl);
                }
            }
        } else {
            if (s_dl_playing) {
                s_dl_playing = false;
                set_audio_level(0);
            }
        }
    }
    s_dl_playing = false;
    s_downlink_task = NULL;
    vTaskDeleteWithCaps(NULL);
}

static void stop_audio_pipeline(void);

static esp_err_t start_audio_pipeline(void)
{
    if (s_audio_tasks_run || s_uplink_task != NULL || s_downlink_task != NULL) {
        ESP_LOGW(TAG, "Audio pipeline already running or draining (run=%d ul=%p dl=%p)",
                 (int)s_audio_tasks_run, (void *)s_uplink_task, (void *)s_downlink_task);
        return s_audio_tasks_run ? ESP_OK : ESP_ERR_INVALID_STATE;
    }
    if (bsp_audio_ai_session_begin() != ESP_OK) {
        ESP_LOGW(TAG, "bsp_audio_ai_session_begin failed");
    }
    if (opus_codecs_open() != ESP_OK) {
        bsp_audio_ai_session_end();
        set_state_text(BSP_AI_STATE_ERROR, "音频编解码器初始化失败", "opus_init");
        return ESP_FAIL;
    }
    xQueueReset(s_dl_q);
    s_audio_tasks_run = true;
    /* Libopus SILK/CELT encoder requires ~30-36KB stack; decoder ~20KB.
     * Both tasks touch zero NVS/Flash so PSRAM stacks keep internal SRAM untouched. */
    BaseType_t ok_ul = xTaskCreatePinnedToCoreWithCaps(ai_uplink_task, "ai_ul", 40960, NULL, 5,
                                                       &s_uplink_task, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    BaseType_t ok_dl = xTaskCreatePinnedToCoreWithCaps(ai_downlink_task, "ai_dl", 24576, NULL, 5,
                                                       &s_downlink_task, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ok_ul != pdPASS || ok_dl != pdPASS) {
        ESP_LOGE(TAG, "Failed to spawn Opus audio tasks (ul=%d dl=%d)", (int)ok_ul, (int)ok_dl);
        stop_audio_pipeline();
        set_state_text(BSP_AI_STATE_ERROR, "音频任务创建失败", "task_oom");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static void stop_audio_pipeline(void)
{
    s_uplink_en = false;
    s_tts_streaming = false;
    s_play_gen++;
    if (s_audio_tasks_run || s_uplink_task != NULL || s_downlink_task != NULL) {
        s_audio_tasks_run = false;
        /* Bounded WS binary send timeout is 500ms + 60ms I2S read -> 2250ms wait guarantees clean exit */
        for (int i = 0; i < 150 && (s_uplink_task != NULL || s_downlink_task != NULL); i++) {
            vTaskDelay(pdMS_TO_TICKS(15));
        }
        if (s_uplink_task != NULL || s_downlink_task != NULL) {
            ESP_LOGW(TAG, "Audio tasks did not exit cleanly (ul=%p dl=%p); skipping codec close",
                     (void *)s_uplink_task, (void *)s_downlink_task);
            if (s_dl_q) xQueueReset(s_dl_q);
            set_audio_level(0);
            return;
        }
    }
    if (s_dl_q) xQueueReset(s_dl_q);
    opus_codecs_close();
    bsp_audio_ai_session_end();
    set_audio_level(0);
}

/* ================= esp_xiaozhi Callbacks ================= */

static EXT_RAM_BSS_ATTR ai_opus_pkt_t s_rx_pkt;
static EXT_RAM_BSS_ATTR ai_opus_pkt_t s_rx_drop;

static void on_xiaozhi_audio(const uint8_t *data, int len, void *ctx)
{
    (void)ctx;
    if (!data || len <= 0 || len > AI_OPUS_MAX_BYTES || !s_dl_q ||
        !s_audio_tasks_run || !s_tts_streaming) {
        return;
    }
    s_rx_pkt.len = (uint16_t)len;
    s_rx_pkt.gen = s_play_gen;
    memcpy(s_rx_pkt.data, data, (size_t)len);
    if (xQueueSend(s_dl_q, &s_rx_pkt, pdMS_TO_TICKS(20)) != pdTRUE) {
        /* Drop oldest packet to keep voice latency crisp */
        xQueueReceive(s_dl_q, &s_rx_drop, 0);
        xQueueSend(s_dl_q, &s_rx_pkt, 0);
    }
}

static void on_xiaozhi_chat_event(esp_xiaozhi_chat_event_t event, void *event_data, void *ctx)
{
    (void)ctx;
    switch (event) {
    case ESP_XIAOZHI_CHAT_EVENT_CHAT_TEXT: {
        const esp_xiaozhi_chat_text_data_t *td = (const esp_xiaozhi_chat_text_data_t *)event_data;
        if (td && td->text && td->text[0]) {
            ESP_LOGI(TAG, "AI [%s]: %s",
                     td->role == ESP_XIAOZHI_CHAT_TEXT_ROLE_USER ? "USER" : "BOT", td->text);
            if (td->role == ESP_XIAOZHI_CHAT_TEXT_ROLE_USER) {
                /* Server finalized ASR: pause uplink mic immediately so room noise isn't
                 * streamed during LLM inference, and NEVER overwrite SPEAKING if a late STT
                 * packet arrives after tts:start (prevents TTS_DRAINED getting stuck!). */
                s_uplink_en = false;
                if (!s_tts_streaming && get_state_locked() != BSP_AI_STATE_SPEAKING) {
                    set_state_text(BSP_AI_STATE_THINKING, td->text, NULL);
                }
            } else {
                set_subtitle_only(td->text);
            }
        }
        break;
    }
    case ESP_XIAOZHI_CHAT_EVENT_CHAT_EMOJI: {
        const char *emo_str = (const char *)event_data;
        bsp_ai_emotion_t emo = parse_emotion(emo_str);
        portENTER_CRITICAL(&s_st_lock);
        bool changed = (s_st.emotion != emo);
        s_st.emotion = emo;
        portEXIT_CRITICAL(&s_st_lock);
        if (changed) {
            if (emo == BSP_AI_EMO_HAPPY || emo == BSP_AI_EMO_LOVING) {
                bsp_haptic_play_async(HAP_SELECTION);
            } else if (emo == BSP_AI_EMO_SURPRISED) {
                bsp_haptic_play_async(HAP_CONFIRM);
            }
        }
        break;
    }
    case ESP_XIAOZHI_CHAT_EVENT_CHAT_TTS_STATE: {
        const esp_xiaozhi_chat_tts_state_t *tts = (const esp_xiaozhi_chat_tts_state_t *)event_data;
        if (!tts) break;
        if (tts->state == ESP_XIAOZHI_CHAT_TTS_STATE_START) {
            s_uplink_en = false;
            s_tts_streaming = true;
            set_state_text(BSP_AI_STATE_SPEAKING, NULL, NULL);
        } else if (tts->state == ESP_XIAOZHI_CHAT_TTS_STATE_SENTENCE_START) {
            s_uplink_en = false;
            s_tts_streaming = true;
            set_state_text(BSP_AI_STATE_SPEAKING, (tts->text && tts->text[0]) ? tts->text : NULL, NULL);
        } else if (tts->state == ESP_XIAOZHI_CHAT_TTS_STATE_STOP) {
            s_tts_streaming = false;
            if (s_dl_q && s_audio_tasks_run) {
                ai_opus_pkt_t eof_pkt = { .len = 0, .gen = s_play_gen };
                if (xQueueSend(s_dl_q, &eof_pkt, pdMS_TO_TICKS(40)) != pdTRUE) {
                    xQueueReceive(s_dl_q, &s_rx_drop, 0);
                    if (xQueueSend(s_dl_q, &eof_pkt, 0) != pdTRUE) {
                        post_cmd(AI_CMD_TTS_DRAINED);
                    }
                }
            } else {
                post_cmd(AI_CMD_TTS_DRAINED);
            }
        }
        break;
    }
    case ESP_XIAOZHI_CHAT_EVENT_CHAT_ERROR: {
        const esp_xiaozhi_chat_error_info_t *er = (const esp_xiaozhi_chat_error_info_t *)event_data;
        ESP_LOGW(TAG, "Xiaozhi chat error: %s (%s)",
                 er ? esp_err_to_name(er->code) : "err",
                 (er && er->source) ? er->source : "unknown");
        if (s_want_session) {
            set_state_text(BSP_AI_STATE_ERROR, "连接异常 · 轻点重试",
                           (er && er->source) ? er->source : "error");
        }
        break;
    }
    default:
        break;
    }
}

static void on_xiaozhi_esp_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)data;
    switch (id) {
    case ESP_XIAOZHI_CHAT_EVENT_CONNECTED:
        s_connected = true;
        post_cmd(AI_CMD_WS_CONNECTED);
        break;
    case ESP_XIAOZHI_CHAT_EVENT_DISCONNECTED:
        s_connected = false;
        s_channel_open = false;
        s_uplink_en = false;
        post_cmd(AI_CMD_WS_DISCONNECTED);
        break;
    case ESP_XIAOZHI_CHAT_EVENT_AUDIO_CHANNEL_OPENED:
        s_channel_open = true;
        post_cmd(AI_CMD_CHANNEL_OPENED);
        break;
    case ESP_XIAOZHI_CHAT_EVENT_AUDIO_CHANNEL_CLOSED:
        s_channel_open = false;
        s_uplink_en = false;
        post_cmd(AI_CMD_CHANNEL_CLOSED);
        break;
    case ESP_XIAOZHI_CHAT_EVENT_SERVER_GOODBYE:
        s_channel_open = false;
        s_uplink_en = false;
        post_cmd(AI_CMD_SERVER_GOODBYE);
        break;
    default:
        break;
    }
}

/* ================= Control Task (Internal RAM Stack -> NVS Safe!) ================= */

static void session_teardown(void)
{
    /* Stop WS transport first so any blocked uplink send unblocks promptly before joining tasks */
    s_uplink_en = false;
    s_tts_streaming = false;
    s_connected = false;
    s_channel_open = false;
    if (s_chat != 0) {
        (void)esp_xiaozhi_chat_stop(s_chat);
    }
    stop_audio_pipeline();
    if (s_chat != 0) {
        if (s_uplink_task != NULL || s_downlink_task != NULL) {
            ESP_LOGE(TAG, "session_teardown: audio tasks still alive, deferring chat deinit to prevent UAF");
        } else if (s_tx_mux && xSemaphoreTake(s_tx_mux, pdMS_TO_TICKS(2000)) == pdTRUE) {
            (void)esp_xiaozhi_chat_close_audio_channel(s_chat);
            (void)esp_xiaozhi_chat_deinit(s_chat);
            s_chat = 0;
            xSemaphoreGive(s_tx_mux);
        } else {
            ESP_LOGW(TAG, "session_teardown: s_tx_mux busy after tasks exited, forcing chat deinit");
            (void)esp_xiaozhi_chat_deinit(s_chat);
            s_chat = 0;
        }
    }
    if (s_mcp) {
        esp_mcp_clear_session_state(s_mcp, "__default");
    }
}

static void session_start_listening_auto(void)
{
    if (!s_want_session || !s_channel_open || s_chat == 0) return;
    /* Drain stale TTS echo sitting in the 60ms I2S RX DMA ring before opening uplink */
    bsp_audio_ai_flush_mic();
    esp_err_t err = ESP_ERR_TIMEOUT;
    if (s_tx_mux && xSemaphoreTake(s_tx_mux, pdMS_TO_TICKS(400)) == pdTRUE) {
        err = esp_xiaozhi_chat_send_start_listening(s_chat, ESP_XIAOZHI_CHAT_LISTENING_MODE_AUTO);
        xSemaphoreGive(s_tx_mux);
    }
    if (err == ESP_OK) {
        s_uplink_en = true;
        set_state_text(BSP_AI_STATE_LISTENING, "我在听，请说话…", NULL);
        bsp_haptic_play_async(HAP_SELECTION);
    } else if (s_want_session) {
        ESP_LOGW(TAG, "send_start_listening failed: %s", esp_err_to_name(err));
        set_state_text(BSP_AI_STATE_ERROR, "开麦失败 · 轻点重试", "listen_start");
    }
}

static void session_connect(void)
{
    const uint32_t my_gen = s_session_gen;
    session_teardown();
    if (!s_want_session || s_session_gen != my_gen) return;

    /* 1. Wi-Fi check */
    bsp_wifi_time_status_t wt = {0};
    bsp_wifi_time_get_status(&wt);
    if (wt.state != BSP_WIFI_STATE_CONNECTED) {
        set_state_text(BSP_AI_STATE_ERROR, "请先连接 Wi-Fi", "no_wifi");
        return;
    }

    /* 2. Low-battery guard when discharging */
    bsp_battery_info_t bat = {0};
    bsp_ioexp_status_t io = {0};
    bsp_ioexp_read_status(&io);
    bool got_bat = (bsp_power_read_battery(&bat) == ESP_OK);
    bool charging = (got_bat && bat.charging) || (io.ready && io.mag_charging);
    if (!charging && got_bat &&
        bat.voltage_mv >= 1500 && bat.voltage_mv < AI_LOW_BAT_BLOCK_MV) {
        set_state_text(BSP_AI_STATE_ERROR, "电量偏低，请充电后使用", "low_bat");
        return;
    }

    set_state_text(BSP_AI_STATE_CONNECTING, "正在连接 TactOrb…", NULL);

    /* 3. Resolve WebSocket config via OTA HTTP POST (or direct ws:// bypass) */
    char url[256] = {0};
    bsp_ai_get_server_url(url, sizeof(url));

    if (strncmp(url, "ws://", 5) == 0 || strncmp(url, "wss://", 6) == 0) {
        if (save_direct_ws_to_keystore(url) != ESP_OK) {
            set_state_text(BSP_AI_STATE_ERROR, "配置保存失败", "nvs_ws");
            return;
        }
    } else {
        esp_xiaozhi_chat_set_ota_url(url);
        esp_xiaozhi_chat_info_t info = {0};
        esp_err_t err = esp_xiaozhi_chat_get_info(&info);
        if (!s_want_session || s_session_gen != my_gen) {
            esp_xiaozhi_chat_free_info(&info);
            return;
        }
        if (err != ESP_OK) {
            esp_xiaozhi_chat_free_info(&info);
            ESP_LOGW(TAG, "OTA fetch failed (%s): %s", url, esp_err_to_name(err));
            set_state_text(BSP_AI_STATE_ERROR, "无法连接 TactOrb 服务器", "ota_fail");
            return;
        }
        if (info.has_activation_code && info.activation_code && info.activation_code[0]) {
            portENTER_CRITICAL(&s_st_lock);
            snprintf(s_st.activation_code, sizeof(s_st.activation_code), "%s", info.activation_code);
            portEXIT_CRITICAL(&s_st_lock);
            set_state_text(BSP_AI_STATE_ACTIVATING, "请在控制台输入验证码", NULL);
            esp_xiaozhi_chat_free_info(&info);
            return;
        }
        bool has_ws = info.has_websocket_config;
        esp_xiaozhi_chat_free_info(&info);
        if (!has_ws) {
            set_state_text(BSP_AI_STATE_ERROR, "服务器未返回 WS 地址", "no_ws");
            return;
        }
    }

    if (!s_want_session || s_session_gen != my_gen) return;

    /* 4. Init & start esp_xiaozhi WebSocket + MCP engine */
    esp_xiaozhi_chat_config_t cfg = ESP_XIAOZHI_CHAT_DEFAULT_CONFIG();
    cfg.audio_type = ESP_XIAOZHI_CHAT_AUDIO_TYPE_OPUS;
    cfg.audio_callback = on_xiaozhi_audio;
    cfg.event_callback = on_xiaozhi_chat_event;
    cfg.mcp_engine = s_mcp;
    cfg.owns_mcp_engine = false;
    cfg.has_mqtt_config = false;
    cfg.has_websocket_config = true;

    esp_err_t err = esp_xiaozhi_chat_init(&cfg, &s_chat);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_xiaozhi_chat_init failed: %s", esp_err_to_name(err));
        set_state_text(BSP_AI_STATE_ERROR, "会话初始化失败", "chat_init");
        return;
    }

    if (start_audio_pipeline() != ESP_OK) {
        session_teardown();
        return;
    }

    err = esp_xiaozhi_chat_start(s_chat);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_xiaozhi_chat_start failed: %s", esp_err_to_name(err));
        session_teardown();
        set_state_text(BSP_AI_STATE_ERROR, "连接语音通道失败", "ws_start");
        return;
    }
    ESP_LOGI(TAG, "AI session connecting (internal free=%u KB, largest=%u KB)",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024),
             (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024));
}

static void ai_ctrl_task(void *arg)
{
    (void)arg;
    ai_cmd_type_t cmd;

    while (1) {
        if (xQueueReceive(s_cmd_q, &cmd, portMAX_DELAY) != pdTRUE) continue;

        switch (cmd) {
        case AI_CMD_ENTER:
            if (!s_want_session) break;
            session_connect();
            break;

        case AI_CMD_LEAVE:
            session_teardown();
            if (s_want_session) {
                /* A newer bsp_ai_enter() arrived while teardown ran; preserve its CONNECTING state */
                break;
            }
            portENTER_CRITICAL(&s_st_lock);
            s_st.emotion = BSP_AI_EMO_NEUTRAL;
            portEXIT_CRITICAL(&s_st_lock);
            set_state_text(BSP_AI_STATE_IDLE, "轻点开始对话", NULL);
            break;

        case AI_CMD_WS_CONNECTED: {
            if (!s_want_session || s_chat == 0) break;
            /* Flush any stale audio packets left over before an automatic WebSocket reconnect */
            s_play_gen++;
            if (s_dl_q) xQueueReset(s_dl_q);
            esp_xiaozhi_chat_audio_t hello_au = {
                .format = "opus",
                .sample_rate = AI_UPLINK_RATE_HZ,
                .channels = 1,
                .frame_duration = AI_FRAME_MS,
            };
            esp_err_t err = ESP_ERR_TIMEOUT;
            if (s_tx_mux && xSemaphoreTake(s_tx_mux, pdMS_TO_TICKS(500)) == pdTRUE) {
                err = esp_xiaozhi_chat_open_audio_channel(s_chat, &hello_au, NULL, 0);
                xSemaphoreGive(s_tx_mux);
            }
            if (err != ESP_OK && s_want_session) {
                ESP_LOGW(TAG, "open_audio_channel failed: %s", esp_err_to_name(err));
                set_state_text(BSP_AI_STATE_ERROR, "握手超时 · 轻点重试", "hello");
            }
            break;
        }

        case AI_CMD_CHANNEL_OPENED:
            if (!s_want_session) break;
            ESP_LOGI(TAG, "Audio channel opened (internal free=%u KB)",
                     (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024));
            session_start_listening_auto();
            break;

        case AI_CMD_TTS_DRAINED:
            if (!s_want_session || !s_channel_open) break;
            if (!s_tts_streaming && get_state_locked() == BSP_AI_STATE_SPEAKING) {
                /* Wait 120ms tail settle then smoothly re-open mic for multi-turn conversation */
                vTaskDelay(pdMS_TO_TICKS(120));
                if (s_want_session && s_channel_open && !s_tts_streaming) {
                    session_start_listening_auto();
                }
            }
            break;

        case AI_CMD_SERVER_GOODBYE:
            s_uplink_en = false;
            s_tts_streaming = false;
            s_play_gen++;
            if (s_dl_q) xQueueReset(s_dl_q);
            if (s_want_session) {
                set_state_text(BSP_AI_STATE_READY, "对话结束 · 轻点继续", NULL);
            }
            break;

        case AI_CMD_CHANNEL_CLOSED:
            s_uplink_en = false;
            if (s_want_session && get_state_locked() != BSP_AI_STATE_ERROR) {
                set_state_text(BSP_AI_STATE_READY, "通道已关闭 · 轻点继续", NULL);
            }
            break;

        case AI_CMD_WS_DISCONNECTED:
            s_uplink_en = false;
            s_tts_streaming = false;
            if (s_want_session && get_state_locked() != BSP_AI_STATE_ACTIVATING) {
                set_state_text(BSP_AI_STATE_ERROR, "服务已断开 · 轻点重连", "disconnected");
            }
            break;

        case AI_CMD_TOGGLE: {
            if (!s_want_session) break;
            bsp_ai_state_t cur = get_state_locked();
            if (cur == BSP_AI_STATE_CONNECTING) {
                break;
            }
            if (cur == BSP_AI_STATE_ERROR || cur == BSP_AI_STATE_ACTIVATING ||
                cur == BSP_AI_STATE_IDLE || s_chat == 0) {
                s_session_gen++;
                set_state_text(BSP_AI_STATE_CONNECTING, "正在连接 TactOrb…", NULL);
                session_connect();
                break;
            }
            if (cur == BSP_AI_STATE_READY) {
                if (!s_channel_open && s_connected) {
                    post_cmd(AI_CMD_WS_CONNECTED);
                } else if (s_channel_open) {
                    session_start_listening_auto();
                } else {
                    session_connect();
                }
                break;
            }
            if (cur == BSP_AI_STATE_LISTENING) {
                /* Manual fast-stop speaking: cut VAD wait immediately! */
                s_uplink_en = false;
                if (s_tx_mux && xSemaphoreTake(s_tx_mux, pdMS_TO_TICKS(200)) == pdTRUE) {
                    (void)esp_xiaozhi_chat_send_stop_listening(s_chat);
                    xSemaphoreGive(s_tx_mux);
                }
                set_state_text(BSP_AI_STATE_THINKING, "正在思考…", NULL);
                bsp_haptic_play_async(HAP_SELECTION);
                break;
            }
            if (cur == BSP_AI_STATE_SPEAKING || cur == BSP_AI_STATE_THINKING) {
                /* Instant barge-in interrupt */
                s_tts_streaming = false;
                s_play_gen++;
                if (s_dl_q) xQueueReset(s_dl_q);
                bsp_audio_ai_flush_silence();
                if (s_tx_mux && xSemaphoreTake(s_tx_mux, pdMS_TO_TICKS(200)) == pdTRUE) {
                    (void)esp_xiaozhi_chat_send_abort_speaking(
                        s_chat, ESP_XIAOZHI_CHAT_ABORT_SPEAKING_REASON_STOP_LISTENING);
                    xSemaphoreGive(s_tx_mux);
                }
                vTaskDelay(pdMS_TO_TICKS(60));
                session_start_listening_auto();
                break;
            }
            break;
        }
        }
    }
}

/* ================= Public API ================= */

esp_err_t bsp_ai_init(void)
{
    if (s_inited) return ESP_OK;

    nvs_load_server_url();

    s_cmd_q = xQueueCreate(16, sizeof(ai_cmd_type_t));
    s_dl_q = xQueueCreateWithCaps(AI_DL_QUEUE_LEN, sizeof(ai_opus_pkt_t),
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_tx_mux = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_cmd_q && s_dl_q && s_tx_mux, ESP_ERR_NO_MEM, TAG, "AI queue/mux failed");

    /* Ensure default event loop exists (usually created by Wi-Fi, safe if already exists) */
    esp_err_t ev_err = esp_event_loop_create_default();
    if (ev_err != ESP_OK && ev_err != ESP_ERR_INVALID_STATE) {
        return ev_err;
    }

    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(
                            ESP_XIAOZHI_CHAT_EVENTS, ESP_EVENT_ANY_ID,
                            on_xiaozhi_esp_event, NULL, &s_evt_inst),
                        TAG, "Register xiaozhi event handler");

    ESP_RETURN_ON_ERROR(esp_mcp_create(&s_mcp), TAG, "Create MCP engine");
    esp_mcp_set_server_info(s_mcp, "TactOrb", "掌心圆形触觉桌面伴侣", NULL, NULL);
    esp_mcp_set_instructions(
        s_mcp,
        "你是运行在 TactOrb 设备上的桌面伴侣。调用工具后会立即在屏幕上跳转界面并实时执行动作。"
        "性格幽默风趣、带点小傲娇，回复保持简短自然的纯中文口语（1 到 2 句话），适合直接朗读；"
        "不要长篇解释、不要卖弄功能、严禁念出工具名、代码字段或符号名称。"
        "如果用户叫你写代码或做复杂长篇任务，干脆利落地拒绝，严禁输出或朗读任何代码，可以幽默吐槽两句让他自己开电脑写。");
    register_tactorb_mcp_tools(s_mcp);

    set_state_text(BSP_AI_STATE_IDLE, "轻点开始对话", NULL);

    /* Internal RAM stack so NVS calls inside esp_xiaozhi_chat_get_info/start are 100% safe */
    BaseType_t ok = xTaskCreatePinnedToCore(ai_ctrl_task, "ai_ctrl", 10240, NULL, 4, &s_ctrl_task, 0);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "Create ai_ctrl task failed");

    s_inited = true;
    ESP_LOGI(TAG, "bsp_ai initialized (url=%s, 17 live-UI MCP tools ready)", s_server_url);
    return ESP_OK;
}

void bsp_ai_register_app_hooks(const bsp_ai_app_hooks_t *hooks)
{
    if (hooks) s_hooks = *hooks;
    else memset(&s_hooks, 0, sizeof(s_hooks));
}

esp_err_t bsp_ai_enter(void)
{
    if (!s_inited) return ESP_ERR_INVALID_STATE;
    s_session_gen++;
    s_want_session = true;
    /* Immediately publish CONNECTING so Core 1 UI never flashes stale IDLE/ERROR from prior session */
    set_state_text(BSP_AI_STATE_CONNECTING, "正在连接 TactOrb…", NULL);
    post_cmd(AI_CMD_ENTER);
    return ESP_OK;
}

esp_err_t bsp_ai_leave(void)
{
    if (!s_inited) return ESP_OK;
    s_session_gen++;
    s_want_session = false;
    s_uplink_en = false;
    s_tts_streaming = false;
    s_play_gen++;
    post_cmd(AI_CMD_LEAVE);
    return ESP_OK;
}

esp_err_t bsp_ai_toggle_listen(void)
{
    if (!s_inited) return ESP_ERR_INVALID_STATE;
    if (!s_want_session) {
        return bsp_ai_enter();
    }
    post_cmd(AI_CMD_TOGGLE);
    return ESP_OK;
}

void bsp_ai_get_status(bsp_ai_status_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_st_lock);
    *out = s_st;
    out->listening_timed_out = s_want_session && s_uplink_en &&
        s_st.state == BSP_AI_STATE_LISTENING &&
        esp_timer_get_time() - s_last_voice_us >= AI_SILENCE_US;
    portEXIT_CRITICAL(&s_st_lock);
}

bool bsp_ai_is_active(void)
{
    bsp_ai_state_t st;
    portENTER_CRITICAL(&s_st_lock);
    st = s_st.state;
    portEXIT_CRITICAL(&s_st_lock);
    return s_want_session && (st == BSP_AI_STATE_CONNECTING ||
                              st == BSP_AI_STATE_LISTENING ||
                              st == BSP_AI_STATE_THINKING ||
                              st == BSP_AI_STATE_SPEAKING);
}
