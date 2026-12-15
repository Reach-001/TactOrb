#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BSP_AI_STATE_IDLE = 0,
    BSP_AI_STATE_CONNECTING,
    BSP_AI_STATE_ACTIVATING,
    BSP_AI_STATE_READY,
    BSP_AI_STATE_LISTENING,
    BSP_AI_STATE_THINKING,
    BSP_AI_STATE_SPEAKING,
    BSP_AI_STATE_ERROR,
} bsp_ai_state_t;

typedef enum {
    BSP_AI_EMO_NEUTRAL = 0,
    BSP_AI_EMO_HAPPY,
    BSP_AI_EMO_THINKING,
    BSP_AI_EMO_SURPRISED,
    BSP_AI_EMO_SAD,
    BSP_AI_EMO_ANGRY,
    BSP_AI_EMO_LOVING,
} bsp_ai_emotion_t;

typedef struct {
    bsp_ai_state_t state;
    bsp_ai_emotion_t emotion;
    uint8_t audio_level;       /* 0..100 live mic or TTS envelope */
    bool connected;
    bool session_active;
    bool listening_timed_out;
    uint32_t text_seq;
    char subtitle[160];        /* Latest UTF-8 ASR/TTS line or status hint */
    char activation_code[16];  /* 6-digit bind code if server requires activation */
    char error_msg[64];
} bsp_ai_status_t;

/**
 * Application-layer hooks registered by app_ui so bsp_ai MCP tools can query
 * or mutate UI state without introducing a circular component dependency.
 * All `on_*` callbacks are invoked from Core 0 (WebSocket/MCP task) and MUST
 * be thread-safe (e.g. post to Core 1 LVGL action queue).
 */
typedef struct {
    /* Read-only state queries (Core 0 safe) */
    bool (*get_dark_theme)(void);
    bool (*get_focus_state)(int *out_remain_sec, bool *out_resting, bool *out_paused);
    const char *(*get_current_page)(void);
    const char *(*get_watchface_name)(void);
    unsigned (*get_woodfish_count)(void);

    /* Automated UI navigation & live app operation hooks (Core 0 -> Core 1 queue) */
    void (*on_navigate)(const char *page_key);
    void (*on_go_back)(bool to_home);
    void (*on_set_brightness)(uint8_t pct);
    void (*on_set_volume)(uint8_t pct);
    void (*on_set_theme)(bool dark);
    void (*on_set_watchface)(int face_idx);
    void (*on_set_haptic_preset)(int preset_idx);
    void (*on_nfc_select_card)(int card_idx); /* 0=Card1, 1=Card2, 2=CE Share */
    void (*on_focus_start)(int minutes);
    void (*on_focus_rest)(int minutes);
    void (*on_focus_pause)(bool pause);       /* true=pause, false=resume */
    void (*on_focus_stop)(void);
    void (*on_roll_dice)(void);
    void (*on_knock_woodfish)(int count);
    void (*on_spin_ratchet)(int mode);        /* -1=keep, 0=aperture, 1=crown, 2=lock */
    void (*on_pet_companion)(void);
} bsp_ai_app_hooks_t;

/** Initialize bsp_ai (loads NVS server URL, prepares MCP tool engine; zero RF/network). */
esp_err_t bsp_ai_init(void);

/** Register UI/App callbacks for MCP hardware tools. */
void bsp_ai_register_app_hooks(const bsp_ai_app_hooks_t *hooks);

/** Enter AI voice mode (connects to XiaoZhi server and opens 48kHz-native audio session). */
esp_err_t bsp_ai_enter(void);

/** Leave AI voice mode (disconnects cleanly and restores 48kHz UI SFX). */
esp_err_t bsp_ai_leave(void);

/** Tap action on center AI orb: start listening, stop listening, interrupt TTS, or retry. */
esp_err_t bsp_ai_toggle_listen(void);

/** Snapshot current AI state, subtitle, emotion, and audio level (safe from Core 1 LVGL). */
void bsp_ai_get_status(bsp_ai_status_t *out);

/** True while AI page is actively connected/listening/thinking/speaking (keeps screen awake). */
bool bsp_ai_is_active(void);

/** Get/set runtime XiaoZhi OTA or direct WebSocket URL (persisted in NVS `ai_cfg/ota_url`).
 * Must be called from an internal-RAM stack task (e.g. HTTPD / main / LVGL). */
void bsp_ai_get_server_url(char *out, size_t out_sz);
esp_err_t bsp_ai_set_server_url(const char *url);

#ifdef __cplusplus
}
#endif
