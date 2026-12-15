#pragma once

/**
 * TactOrb System Liquid Aura — Apple Intelligence-class 2D Distance-Field
 * Chromatic Refraction Overlay for 466x466 Circular AMOLED (ESP32-S3 / LVGL 8.4).
 *
 * Key architectural properties:
 * - System-level overlay composited directly into the Internal-SRAM 32-line DMA
 *   flush bands via Screen blending: preserves the live underlying page with ZERO
 *   page switches, ZERO full-screen alpha buffers, and ZERO per-frame malloc/free.
 * - True 2D circular wavefront propagation from the physical wake origin (x0, y0)
 *   using precomputed polar & 2D distance fields, smoothstep reach mask, primary +
 *   secondary ripples, 3-layer soft Gaussian bloom (core + body + ambient), and
 *   continuous 6-node chromatic refraction palette.
 * - Clock-face angle convention (matches app_ui_pages.c watch ticks):
 *     0 deg = 12:00 (top), 90 deg = 3:00 (right), 180 deg = 6:00 (bottom),
 *     200 deg = 6:40 (physical BOOT button), 270 deg = 9:00 (left).
 *   NOTE: bsp_display.c already configures CO5300 MADCTL=0xC0 (180-deg flip),
 *   so AURA_COORD_COMP_DEG defaults to 0.0f to avoid double +180-deg compensation.
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Tunable compile-time defaults (also adjustable at runtime via app_ui_aura_set_config).
 * Confirmed on TactOrb 1.43C hardware: 380 deg + 50 deg CW = 430 deg (equiv 70 deg -> (451, 153)). */
#ifndef AURA_BOOT_PHYS_DEG
#define AURA_BOOT_PHYS_DEG      250.0f  /* Physical BOOT key calibrated (+50 deg CW) */
#endif
#ifndef AURA_COORD_COMP_DEG
#define AURA_COORD_COMP_DEG     180.0f  /* Verified +180 deg hardware orientation compensation */
#endif
#ifndef AURA_ORIGIN_DEG
#define AURA_ORIGIN_DEG         (AURA_BOOT_PHYS_DEG + AURA_COORD_COMP_DEG) /* 430.0 deg (= 70 deg) */
#endif
#ifndef AURA_WAKE_MS
#define AURA_WAKE_MS            500U    /* Primary 2D wavefront sweep duration (ms) */
#endif
#ifndef AURA_STRENGTH
#define AURA_STRENGTH           0.65f   /* Global bloom intensity (0.10 .. 1.00) */
#endif

typedef enum {
    AURA_IDLE = 0,
    AURA_WAKE,
    AURA_LISTENING,
    AURA_THINKING,
    AURA_SPEAKING,
    AURA_DISMISS,
} app_ui_aura_state_t;

/** Precompute LUTs & 2D distance fields (call once from app_ui_create on Core 1). */
void app_ui_aura_init(void);

/** Runtime parameter tuning (origin_deg in clock convention, wake_ms, strength 0..1). */
void app_ui_aura_set_config(float origin_deg, uint16_t wake_ms, float strength);

/** Trigger Phase 1->2->3 2D liquid wavefront from physical BOOT button edge (AURA_ORIGIN_DEG).
 * Fires synchronized haptic impulse at t=0ms. */
void app_ui_aura_trigger_boot(bool demo_only);

/** Trigger Phase 1->2->3 2D liquid wavefront from screen center (Back Double-Tap). */
void app_ui_aura_trigger_center(bool demo_only);

/** Trigger standalone offline preview (WAKE -> LISTENING -> THINKING -> SPEAKING -> DISMISS)
 * with zero Wi-Fi or AI server dependency. */
void app_ui_aura_trigger_demo(void);

/** Trigger a subtle fresh 2D ripple while Aura is already active (e.g. barge-in tap). */
void app_ui_aura_pulse_ripple(void);

/** Smoothly transition Aura between LISTENING / THINKING / SPEAKING (no sudden jumps). */
void app_ui_aura_set_state(app_ui_aura_state_t state);

/** Feed real-time microphone RMS or TTS audio envelope (0..100). */
void app_ui_aura_set_audio_level(uint8_t level_pct);

/** Begin Phase 5 smooth edge contraction & fade-out (320ms), then release flush hook. */
void app_ui_aura_dismiss(void);

/** Immediately stop Aura & detach flush/stream hook without 320ms animation
 * (used when navigating away to another page so old snapshot never paints over new UI). */
void app_ui_aura_stop_now(void);

/** Current Aura state and active flag (true whenever not AURA_IDLE). */
app_ui_aura_state_t app_ui_aura_get_state(void);
bool app_ui_aura_is_active(void);
bool app_ui_aura_is_demo(void);

/** Optional compact non-obstructive floating status pill on lv_layer_top()
 * (auto-hidden when Aura dismisses; pass NULL/"" to hide immediately). */
void app_ui_aura_set_pill(const char *status_txt, const char *subtitle_txt,
                          void (*on_tap)(void));

/** Mark cached live-screen snapshot dirty and sync pill colors with current theme
 * (call after theme switch or live complication change while Aura is active). */
void app_ui_aura_invalidate_bg(void);

/** Switch Aura between 60FPS static-HOME snapshot stream (false) and real-time LVGL
 * live-compositing passthrough (true) so AI-operated sub-pages (Focus, Wallet, Dice,
 * Woodfish, Quick, Settings) animate smoothly with the glowing Aura bezel intact. */
void app_ui_aura_set_live_passthrough(bool enable);

/** Subtle chromatic rim energy pulse when AI executes an automated UI action. */
void app_ui_aura_on_ai_action(void);

/** True if screen coordinate (x, y) falls inside the floating AI status pill (with touch margin). */
bool app_ui_aura_point_in_pill(int16_t x, int16_t y);

#ifdef __cplusplus
}
#endif
