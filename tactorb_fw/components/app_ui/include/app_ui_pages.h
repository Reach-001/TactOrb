#pragma once

/**
 * TactOrb app-UI pages — P0 shell page builders.
 *
 * One builder per page (HOME F01, QUICK, LAUNCHER, WALLET, AI standby,
 * SETTINGS, stub). All pages are built into a caller-owned container
 * (the router owns the container and deletes it on navigation).
 *
 * Design: docs/ui/UI_SPEC_V1.md §3 (faces) and §5 (page table).
 * Only real backend data is shown; placeholders are explicitly marked
 * "开发中 / 待接入" (but Montserrat has no Chinese glyphs, so the stub
 * shows English "IN DEVELOPMENT" + a note).
 *
 * The WALLET card-switch state machine runs in app_ui_pages_tick():
 * request -> Switching -> (backend confirms st.mode) -> success/fail.
 * It never touches the RF switches directly; it only calls
 * bsp_nfc_set_mode() and polls bsp_nfc_get_status().
 */

#include "app_ui.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Build `page` into `parent` (a fresh full-screen container).
 * `param` is the optional string passed to app_ui_nav_go()
 * (e.g. the stub app name). */
void app_ui_pages_build(app_ui_page_t page, lv_obj_t *parent, const char *param);

/** 100ms tick: refresh the active page's dynamic labels and advance
 * the wallet card-switch state machine. Called from app_ui's tick. */
void app_ui_pages_tick(app_ui_page_t page);

/** Release all stored label/timer references. Call before deleting the
 * page container (the router does this). Safe to call any time. */
void app_ui_pages_cleanup(void);

/** Release only foreground (non-HOME) page references while HOME stays alive. */
void app_ui_pages_cleanup_subpage(void);

/** Toggle AMOLED Always-On Display (AOD) ambient dimming on the HOME face. */
void app_ui_pages_set_ambient(bool ambient);

/** Change the edit-page preview face: next=true moves to the next face,
 * false to the previous one. Only meaningful while EDIT is shown. */
void app_ui_pages_edit_swipe(bool next);

/** Apply the currently previewed watch face and return to HOME. */
void app_ui_pages_edit_apply(void);

/** True while the user is actively dragging the upper brightness arc on QUICK. */
bool app_ui_pages_quick_arc_active(void);

/** Toggle the pending card in the WALLET overlay (from swipe arbiter). */
void app_ui_pages_wallet_toggle(void);

/** Switch & activate next CUID card immediately (shake or P5 blind-op). */
void app_ui_pages_wallet_quick_switch(void);

/** Pre-select a card index (0=Card1, 1=Card2, 2=CE Share) for the next Wallet build. */
void app_ui_wallet_set_initial_card(int card_idx);

#define APP_UI_DICE_BACK_WIDTH 48

/** Trigger an immediate physical 3D dice roll when on the 3D dice page. */
void app_ui_pages_dice_roll_now(void);

typedef enum {
    APP_UI_AI_WAKE_DEFAULT = 0,  /* Launcher / Dock button: bottom-center rim bloom */
    APP_UI_AI_WAKE_BOOT,         /* Physical BOOT key (~6:45 / 112 deg): Siri edge eruption */
    APP_UI_AI_WAKE_BACK_TAP,     /* Back-of-orb double-tap: center-out shockwave -> rim halo */
} app_ui_ai_wake_src_t;

/** Set the wake origin choreography to play on the next AI page build. */
void app_ui_pages_ai_set_wake_src(app_ui_ai_wake_src_t src);

/** Trigger a tactile concentric ripple when back-tapped while AI is already open. */
void app_ui_pages_ai_pulse_back_tap(void);

/** Toggle Pomodoro timer from IMU face-down flip gesture. */
void app_ui_focus_toggle_from_flip(void);

/** Programmatically start/stop Pomodoro focus timer (used by AI MCP). */
void app_ui_focus_start_minutes(int minutes);
void app_ui_focus_stop(void);

/** True if the Pomodoro focus timer is actively counting down. */
bool app_ui_focus_is_running(void);
bool app_ui_focus_get_live(int *out_remain_sec, bool *out_resting, bool *out_paused);

#ifdef __cplusplus
}
#endif
