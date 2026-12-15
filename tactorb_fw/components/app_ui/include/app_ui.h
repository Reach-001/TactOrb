#pragma once

/**
 * TactOrb main-line app UI (product UI) — P0 shell.
 *
 * This is the user-facing product interface: watch face (F01), control
 * center, launcher, wallet, AI standby, settings, diagnostics entry.
 * It is SEPARATE from `hw_diag_ui` (the 8-page hardware diagnostic UI).
 *
 * Design is specified in `docs/ui/UI_SPEC_V1.md` (TactOrb OS · Soft Orb
 * UI Implementation Spec V1.0) and `docs/ui/SOFT_ORB_UI.md`.
 * - 466x466 round AMOLED, LVGL 8.4.1, RGB565, partial draw buffers
 * - Two themes: light (day) / dark (night); dark is the default
 * - Navigation: HOME four-direction swipe (down QUICK, up LAUNCHER,
 *   left AI, right WALLET); in-app back button or BOOT returns HOME
 * - BOOT short-press = HOME, long-press 2.5s = reboot (main.c)
 *
 * Threading: all LVGL objects live on the LVGL task (Core 1).
 * app_ui_request_home() is safe to call from any task (it only sets a
 * flag; the UI tick picks it up). All other functions must be called
 * from the LVGL task (or while holding the display lock).
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Pages of the P0 shell. */
typedef enum {
    APP_UI_PAGE_HOME = 0,    /* watch face (V3: Soft Type / Analog / Arc) */
    APP_UI_PAGE_EDIT,        /* face edit / preview (long-press HOME) */
    APP_UI_PAGE_QUICK,       /* control center (swipe down from HOME) */
    APP_UI_PAGE_LAUNCHER,    /* app center (swipe up from HOME) */
    APP_UI_PAGE_WALLET,      /* NFC card wallet (swipe right from HOME) */
    APP_UI_PAGE_AI,          /* AI standby shell (swipe left from HOME) */
    APP_UI_PAGE_TOOLS,       /* tools menu */
    APP_UI_PAGE_TOYS,        /* toys menu */
    APP_UI_PAGE_GLANCE,      /* V6 overview */
    APP_UI_PAGE_FOCUS,       /* focus timer */
    APP_UI_PAGE_WIFI,        /* Wi-Fi phone provisioning */
    APP_UI_PAGE_DOCK,        /* magnetic charging desktop dock mode (P7 CHRG#) */
    APP_UI_PAGE_SETTINGS,    /* settings (from LAUNCHER) */
    APP_UI_PAGE_STUB,        /* "developing / to be connected" placeholder */
    APP_UI_PAGE_DIAG,        /* hw_diag_ui (from SETTINGS) */
} app_ui_page_t;

/** Create the app UI (HOME + router + gesture recognizer).
 * Call once after bsp_display_init(). */
void app_ui_create(void);

/** Switch theme: false = light (day), true = dark (night). */
void app_ui_set_dark(bool dark);

/** Current theme: true = dark (night). */
bool app_ui_is_dark(void);

/** Current page (for diagnostics / logging). */
app_ui_page_t app_ui_get_page(void);

/** True when display is currently in low-power AOD (ambient) mode. Thread-safe read. */
bool app_ui_is_ambient(void);

/** Request navigation to a page (from a page button). `param` is an
 * optional string (e.g. stub title); it is copied. Safe to call from
 * LVGL event handlers. */
void app_ui_nav_go(app_ui_page_t page, const char *param);

/** Go back one level in the navigation stack (from a back button). */
void app_ui_nav_back(void);

/** Return from EDIT to HOME with a smooth 50% -> 100% full-face expand animation. */
void app_ui_nav_back_expand(void);

/** Rebuild the persistent HOME watch face (e.g. after applying a new face). */
void app_ui_rebuild_home(void);

/** Notify app_ui when the user changes brightness (keeps AOD restore in sync). */
void app_ui_notify_brightness(uint8_t pct);

/** Notify app_ui of user activity on custom full-screen pages (resets idle timer). */
void app_ui_notify_activity(void);

/** Called by AI page once its wake-iris backdrop finishes covering the screen,
 * allowing the router to make the AI canvas opaque and hide HOME for 60FPS. */
void app_ui_ai_backdrop_settled(void);

/** Interactive horizontal page drag & release helpers for pages owning their hit layer. */
void app_ui_drag_page_x(int16_t dx);
void app_ui_finish_drag_page_x(int8_t dir, bool commit);

/** Request HOME (from the BOOT short-press handler in main.c).
 * Safe to call from ANY task: it only sets a flag, the UI tick
 * performs the navigation on the LVGL task. */
void app_ui_request_home(void);

/** Request WALLET overlay refresh/open (from BOOT double-click in main.c).
 * Safe to call from ANY task. */
void app_ui_request_wallet(void);

/** Trigger System Liquid Aura + XiaoZhi AI voice overlay on top of the live UI
 * without leaving the current page (from_boot=true uses 200 deg BOOT rim origin;
 * false uses screen center shockwave). */
void app_ui_start_ai_overlay(bool from_boot);

/** Return to HOME watch face and run standalone offline System Liquid Aura demo
 * (WAKE -> LISTENING -> THINKING -> SPEAKING -> DISMISS, zero Wi-Fi/AI needed). */
void app_ui_start_aura_demo(void);

#ifdef __cplusplus
}
#endif
