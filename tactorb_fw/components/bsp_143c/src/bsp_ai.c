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

static void set_state_text(bsp_ai_state_t st, const char *subtitle, const char *err)
{
    portENTER_CRITICAL(&s_st_lock);
    s_st.state = st;
    s_st.connected = s_connected;
    s_st.session_active = s_want_session;
    if (subtitle) {
        snprintf(s_st.subtitle, sizeof(s_st.subtitle), "%s", subtitle);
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
    portENTER_CRITICAL(&s_st_lock);
    snprintf(s_st.subtitle, sizeof(s_st.subtitle), "%s", text);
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
    portENTER_CRITICAL(&s_st_lock);
    snprintf(s_server_url, sizeof(s_server_url), "%s", val);
    portEXIT_CRITICAL(&s_st_lock);
    esp_xiaozhi_chat_set_ota_url(val);

    nvs_handle_t h;
    esp_err_t err = nvs_open(AI_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_str(h, AI_NVS_KEY_URL, val);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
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

/* ================= 10 TactOrb Hardware MCP Tools ================= */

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

    const char *nfc_str = (nfc.mode == BSP_NFC_MODE_CARD2) ? "card2" :
                          (nfc.mode == BSP_NFC_MODE_CARD1) ? "card1" :
                          (nfc.mode == BSP_NFC_MODE_CE)    ? "share_ce" : "idle";
    bool dark = s_hooks.get_dark_theme ? s_hooks.get_dark_theme() : true;
    int focus_sec = 0;
    bool focus_rest = false, focus_paused = false;
    bool focus_active = s_hooks.get_focus_state ?
                        s_hooks.get_focus_state(&focus_sec, &focus_rest, &focus_paused) : false;

    char buf[320];
    snprintf(buf, sizeof(buf),
             "{\"battery_pct\":%u,\"battery_mv\":%u,\"charging\":%s,\"usb\":%s,"
             "\"brightness\":%u,\"volume\":%u,\"theme\":\"%s\","
             "\"nfc_mode\":\"%s\",\"focus_active\":%s,\"focus_remain_sec\":%d}",
             (unsigned)bat.percent, (unsigned)bat.voltage_mv,
             (bat.charging || (io.ready && io.mag_charging)) ? "true" : "false",
             bat.charging ? "true" : "false",
             (unsigned)bsp_display_get_brightness(), (unsigned)au.volume,
             dark ? "dark" : "light",
             nfc_str,
             focus_active ? "true" : "false", focus_sec);
    ESP_LOGI(TAG, "MCP get_status -> %s", buf);
    return esp_mcp_value_create_string(buf);
}

static esp_mcp_value_t mcp_device_set_brightness(const esp_mcp_property_list_t *props)
{
    int lvl = esp_mcp_property_list_get_property_int(props, "level");
    if (lvl < 10) lvl = 10;
    if (lvl > 100) lvl = 100;
    bsp_display_set_brightness((uint8_t)lvl);
    if (s_hooks.on_set_brightness) s_hooks.on_set_brightness((uint8_t)lvl);
    bsp_haptic_play_async(HAP_SELECTION);
    char buf[64];
    snprintf(buf, sizeof(buf), "{\"ok\":true,\"brightness\":%d}", lvl);
    ESP_LOGI(TAG, "MCP set_brightness -> %d%%", lvl);
    return esp_mcp_value_create_string(buf);
}

static esp_mcp_value_t mcp_device_set_volume(const esp_mcp_property_list_t *props)
{
    int lvl = esp_mcp_property_list_get_property_int(props, "level");
    if (lvl < 0) lvl = 0;
    if (lvl > 100) lvl = 100;
    bsp_audio_set_volume((uint8_t)lvl);
    bsp_haptic_play_async(HAP_SELECTION);
    char buf[64];
    snprintf(buf, sizeof(buf), "{\"ok\":true,\"volume\":%d}", lvl);
    ESP_LOGI(TAG, "MCP set_volume -> %d%%", lvl);
    return esp_mcp_value_create_string(buf);
}

static esp_mcp_value_t mcp_device_set_theme(const esp_mcp_property_list_t *props)
{
    const char *mode = esp_mcp_property_list_get_property_string(props, "mode");
    bool dark = !(mode && (strcmp(mode, "light") == 0 || strcmp(mode, "day") == 0));
    if (s_hooks.on_set_theme) s_hooks.on_set_theme(dark);
    bsp_haptic_play_async(HAP_CONFIRM);
    ESP_LOGI(TAG, "MCP set_theme -> %s", dark ? "dark" : "light");
    return esp_mcp_value_create_string(dark ? "{\"ok\":true,\"theme\":\"dark\"}"
                                            : "{\"ok\":true,\"theme\":\"light\"}");
}

static esp_mcp_value_t mcp_nfc_switch_card(const esp_mcp_property_list_t *props)
{
    int card = esp_mcp_property_list_get_property_int(props, "card");
    if (card != 1 && card != 2) {
        return esp_mcp_value_create_string("{\"ok\":false,\"error\":\"card must be 1 or 2\"}");
    }
    bsp_nfc_mode_t m = (card == 2) ? BSP_NFC_MODE_CARD2 : BSP_NFC_MODE_CARD1;
    esp_err_t err = bsp_nfc_set_mode(m);
    bsp_haptic_play_async(err == ESP_OK ? HAP_CONFIRM : HAP_ERROR);
    char buf[64];
    snprintf(buf, sizeof(buf), "{\"ok\":%s,\"card\":%d}", err == ESP_OK ? "true" : "false", card);
    ESP_LOGI(TAG, "MCP nfc.switch_card -> card %d (%s)", card, esp_err_to_name(err));
    return esp_mcp_value_create_string(buf);
}

static esp_mcp_value_t mcp_nfc_start_share(const esp_mcp_property_list_t *props)
{
    (void)props;
    if (s_hooks.on_nfc_start_share) s_hooks.on_nfc_start_share();
    bsp_haptic_play_async(HAP_CONFIRM);
    ESP_LOGI(TAG, "MCP nfc.start_share");
    return esp_mcp_value_create_string("{\"ok\":true,\"mode\":\"share_ce\"}");
}

static esp_mcp_value_t mcp_focus_start(const esp_mcp_property_list_t *props)
{
    int mins = esp_mcp_property_list_get_property_int(props, "minutes");
    if (mins < 1) mins = 25;
    if (mins > 120) mins = 120;
    if (s_hooks.on_focus_start) s_hooks.on_focus_start(mins);
    bsp_haptic_play_async(HAP_SUCCESS);
    char buf[64];
    snprintf(buf, sizeof(buf), "{\"ok\":true,\"minutes\":%d}", mins);
    ESP_LOGI(TAG, "MCP focus.start -> %d min", mins);
    return esp_mcp_value_create_string(buf);
}

static esp_mcp_value_t mcp_focus_stop(const esp_mcp_property_list_t *props)
{
    (void)props;
    if (s_hooks.on_focus_stop) s_hooks.on_focus_stop();
    bsp_haptic_play_async(HAP_CONFIRM);
    ESP_LOGI(TAG, "MCP focus.stop");
    return esp_mcp_value_create_string("{\"ok\":true,\"stopped\":true}");
}

static esp_mcp_value_t mcp_fun_play_haptic(const esp_mcp_property_list_t *props)
{
    const char *pat = esp_mcp_property_list_get_property_string(props, "pattern");
    bsp_haptic_effect_t fx = HAP_CONFIRM;
    if (pat) {
        if (strcmp(pat, "tick") == 0) fx = HAP_SELECTION;
        else if (strcmp(pat, "success") == 0) fx = HAP_SUCCESS;
        else if (strcmp(pat, "thump") == 0) fx = BSP_HAPTIC_THUMP;
    }
    bsp_haptic_play_async(fx);
    ESP_LOGI(TAG, "MCP fun.play_haptic -> %s", pat ? pat : "confirm");
    return esp_mcp_value_create_string("{\"ok\":true}");
}

static esp_mcp_value_t mcp_fun_roll_dice(const esp_mcp_property_list_t *props)
{
    (void)props;
    if (s_hooks.on_roll_dice) s_hooks.on_roll_dice();
    bsp_haptic_play_async(HAP_IMPACT);
    ESP_LOGI(TAG, "MCP fun.roll_dice");
    return esp_mcp_value_create_string("{\"ok\":true,\"action\":\"rolling_3d_dice\"}");
}

static esp_err_t register_tactorb_mcp_tools(esp_mcp_t *mcp)
{
    esp_mcp_tool_t *t = NULL;

    t = esp_mcp_tool_create("self.device.get_status",
                            "Get TactOrb battery percent/voltage, charging state, brightness, volume, theme, active NFC card, and focus timer status.",
                            mcp_device_get_status);
    if (t) esp_mcp_add_tool(mcp, t);

    t = esp_mcp_tool_create("self.device.set_brightness",
                            "Set TactOrb AMOLED screen brightness percentage (10 to 100).",
                            mcp_device_set_brightness);
    if (t) {
        esp_mcp_tool_add_property(t, esp_mcp_property_create_with_range("level", 10, 100));
        esp_mcp_add_tool(mcp, t);
    }

    t = esp_mcp_tool_create("self.device.set_volume",
                            "Set TactOrb speaker volume percentage (0 to 100).",
                            mcp_device_set_volume);
    if (t) {
        esp_mcp_tool_add_property(t, esp_mcp_property_create_with_range("level", 0, 100));
        esp_mcp_add_tool(mcp, t);
    }

    t = esp_mcp_tool_create("self.device.set_theme",
                            "Switch TactOrb display theme between 'dark' and 'light'.",
                            mcp_device_set_theme);
    if (t) {
        esp_mcp_tool_add_property(t, esp_mcp_property_create_with_string("mode", "dark"));
        esp_mcp_add_tool(mcp, t);
    }

    t = esp_mcp_tool_create("self.nfc.switch_card",
                            "Switch TactOrb passive NFC access card to card 1 or card 2.",
                            mcp_nfc_switch_card);
    if (t) {
        esp_mcp_tool_add_property(t, esp_mcp_property_create_with_range("card", 1, 2));
        esp_mcp_add_tool(mcp, t);
    }

    t = esp_mcp_tool_create("self.nfc.start_share",
                            "Activate TactOrb tap-to-share NFC card emulation (碰一碰分享).",
                            mcp_nfc_start_share);
    if (t) esp_mcp_add_tool(mcp, t);

    t = esp_mcp_tool_create("self.focus.start",
                            "Start TactOrb Pomodoro focus countdown timer for a given number of minutes (1 to 120).",
                            mcp_focus_start);
    if (t) {
        esp_mcp_tool_add_property(t, esp_mcp_property_create_with_int_and_range("minutes", 25, 1, 120));
        esp_mcp_add_tool(mcp, t);
    }

    t = esp_mcp_tool_create("self.focus.stop",
                            "Stop the currently running TactOrb Pomodoro focus timer.",
                            mcp_focus_stop);
    if (t) esp_mcp_add_tool(mcp, t);

    t = esp_mcp_tool_create("self.fun.play_haptic",
                            "Play a crisp LRA haptic pattern on TactOrb ('tick', 'confirm', 'success', or 'thump').",
                            mcp_fun_play_haptic);
    if (t) {
        esp_mcp_tool_add_property(t, esp_mcp_property_create_with_string("pattern", "confirm"));
        esp_mcp_add_tool(mcp, t);
    }

    t = esp_mcp_tool_create("self.fun.roll_dice",
                            "Open TactOrb 3D ivory dice and roll it with physics and haptics.",
                            mcp_fun_roll_dice);
    if (t) esp_mcp_add_tool(mcp, t);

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
    bool notify_drain_armed = false;

    while (s_audio_tasks_run) {
        if (xQueueReceive(s_dl_q, &pkt, pdMS_TO_TICKS(40)) == pdTRUE) {
            if (pkt.gen != s_play_gen || !s_opus_dec) {
                continue;
            }
            s_dl_playing = true;
            notify_drain_armed = true;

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
            if (notify_drain_armed && !s_tts_streaming && uxQueueMessagesWaiting(s_dl_q) == 0) {
                notify_drain_armed = false;
                bsp_audio_ai_flush_silence();
                post_cmd(AI_CMD_TTS_DRAINED);
            }
        }
    }
    s_dl_playing = false;
    s_downlink_task = NULL;
    vTaskDeleteWithCaps(NULL);
}

static void stop_audio_pipeline(void);

static void start_audio_pipeline(void)
{
    if (s_audio_tasks_run) return;
    if (bsp_audio_ai_session_begin() != ESP_OK) {
        ESP_LOGW(TAG, "bsp_audio_ai_session_begin failed");
    }
    if (opus_codecs_open() != ESP_OK) {
        set_state_text(BSP_AI_STATE_ERROR, "音频编解码器初始化失败", "opus_init");
        return;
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
    }
}

static void stop_audio_pipeline(void)
{
    s_uplink_en = false;
    s_tts_streaming = false;
    s_play_gen++;
    if (s_audio_tasks_run) {
        s_audio_tasks_run = false;
        for (int i = 0; i < 60 && (s_uplink_task != NULL || s_downlink_task != NULL); i++) {
            vTaskDelay(pdMS_TO_TICKS(15));
        }
    }
    if (s_dl_q) xQueueReset(s_dl_q);
    opus_codecs_close();
    bsp_audio_ai_session_end();
    set_audio_level(0);
}

/* ================= esp_xiaozhi Callbacks ================= */

static void on_xiaozhi_audio(const uint8_t *data, int len, void *ctx)
{
    (void)ctx;
    if (!data || len <= 0 || len > AI_OPUS_MAX_BYTES || !s_dl_q || !s_audio_tasks_run) {
        return;
    }
    ai_opus_pkt_t pkt;
    pkt.len = (uint16_t)len;
    pkt.gen = s_play_gen;
    memcpy(pkt.data, data, (size_t)len);
    if (xQueueSend(s_dl_q, &pkt, pdMS_TO_TICKS(20)) != pdTRUE) {
        /* Drop oldest packet to keep voice latency crisp */
        ai_opus_pkt_t drop;
        xQueueReceive(s_dl_q, &drop, 0);
        xQueueSend(s_dl_q, &pkt, 0);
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
                set_state_text(BSP_AI_STATE_THINKING, td->text, NULL);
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
            if (!s_dl_playing && uxQueueMessagesWaiting(s_dl_q) == 0) {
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
    stop_audio_pipeline();
    s_connected = false;
    s_channel_open = false;
    if (s_chat != 0) {
        if (s_tx_mux && xSemaphoreTake(s_tx_mux, pdMS_TO_TICKS(300)) == pdTRUE) {
            (void)esp_xiaozhi_chat_close_audio_channel(s_chat);
            (void)esp_xiaozhi_chat_stop(s_chat);
            (void)esp_xiaozhi_chat_deinit(s_chat);
            s_chat = 0;
            xSemaphoreGive(s_tx_mux);
        } else {
            (void)esp_xiaozhi_chat_deinit(s_chat);
            s_chat = 0;
        }
    }
}

static void session_start_listening_auto(void)
{
    if (!s_want_session || !s_channel_open || s_chat == 0) return;
    if (s_tx_mux && xSemaphoreTake(s_tx_mux, pdMS_TO_TICKS(200)) == pdTRUE) {
        esp_err_t err = esp_xiaozhi_chat_send_start_listening(s_chat, ESP_XIAOZHI_CHAT_LISTENING_MODE_AUTO);
        xSemaphoreGive(s_tx_mux);
        if (err == ESP_OK) {
            s_uplink_en = true;
            set_state_text(BSP_AI_STATE_LISTENING, "我在听，请说话…", NULL);
            bsp_haptic_play_async(HAP_SELECTION);
        }
    }
}

static void session_connect(void)
{
    session_teardown();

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

    set_state_text(BSP_AI_STATE_CONNECTING, "正在连接小智…", NULL);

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
        if (!s_want_session) {
            esp_xiaozhi_chat_free_info(&info);
            return;
        }
        if (err != ESP_OK) {
            esp_xiaozhi_chat_free_info(&info);
            ESP_LOGW(TAG, "OTA fetch failed (%s): %s", url, esp_err_to_name(err));
            set_state_text(BSP_AI_STATE_ERROR, "无法连接小智服务器", "ota_fail");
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

    start_audio_pipeline();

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
            portENTER_CRITICAL(&s_st_lock);
            s_st.emotion = BSP_AI_EMO_NEUTRAL;
            portEXIT_CRITICAL(&s_st_lock);
            set_state_text(BSP_AI_STATE_IDLE, "轻点开始对话", NULL);
            break;

        case AI_CMD_WS_CONNECTED: {
            if (!s_want_session || s_chat == 0) break;
            esp_xiaozhi_chat_audio_t hello_au = {
                .format = "opus",
                .sample_rate = AI_UPLINK_RATE_HZ,
                .channels = 1,
                .frame_duration = AI_FRAME_MS,
            };
            if (s_tx_mux && xSemaphoreTake(s_tx_mux, pdMS_TO_TICKS(500)) == pdTRUE) {
                esp_err_t err = esp_xiaozhi_chat_open_audio_channel(s_chat, &hello_au, NULL, 0);
                xSemaphoreGive(s_tx_mux);
                if (err != ESP_OK) {
                    ESP_LOGW(TAG, "open_audio_channel failed: %s", esp_err_to_name(err));
                    set_state_text(BSP_AI_STATE_ERROR, "握手超时 · 轻点重试", "hello");
                }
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
            if (!s_tts_streaming && s_st.state == BSP_AI_STATE_SPEAKING) {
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
            if (s_want_session && s_st.state != BSP_AI_STATE_ERROR) {
                set_state_text(BSP_AI_STATE_READY, "通道已关闭 · 轻点继续", NULL);
            }
            break;

        case AI_CMD_WS_DISCONNECTED:
            s_uplink_en = false;
            s_tts_streaming = false;
            if (s_want_session && s_st.state != BSP_AI_STATE_ACTIVATING) {
                set_state_text(BSP_AI_STATE_ERROR, "服务已断开 · 轻点重连", "disconnected");
            }
            break;

        case AI_CMD_TOGGLE: {
            if (!s_want_session) break;
            bsp_ai_state_t cur = s_st.state;
            if (cur == BSP_AI_STATE_ERROR || cur == BSP_AI_STATE_ACTIVATING ||
                cur == BSP_AI_STATE_IDLE || s_chat == 0) {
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
    esp_mcp_set_server_info(s_mcp, "TactOrb", "TactOrb Smart Tactile Desktop Companion", NULL, NULL);
    register_tactorb_mcp_tools(s_mcp);

    set_state_text(BSP_AI_STATE_IDLE, "轻点开始对话", NULL);

    /* Internal RAM stack so NVS calls inside esp_xiaozhi_chat_get_info/start are 100% safe */
    BaseType_t ok = xTaskCreatePinnedToCore(ai_ctrl_task, "ai_ctrl", 10240, NULL, 4, &s_ctrl_task, 0);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "Create ai_ctrl task failed");

    s_inited = true;
    ESP_LOGI(TAG, "bsp_ai initialized (url=%s, 10 MCP tools ready)", s_server_url);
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
    s_want_session = true;
    post_cmd(AI_CMD_ENTER);
    return ESP_OK;
}

esp_err_t bsp_ai_leave(void)
{
    if (!s_inited) return ESP_OK;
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
        s_want_session = true;
        post_cmd(AI_CMD_ENTER);
        return ESP_OK;
    }
    post_cmd(AI_CMD_TOGGLE);
    return ESP_OK;
}

void bsp_ai_get_status(bsp_ai_status_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_st_lock);
    *out = s_st;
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
