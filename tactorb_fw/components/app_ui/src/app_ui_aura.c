/*
 * TactOrb System Liquid Aura — High-Speed 60FPS 2D Distance-Field Engine
 *
 * Performance & Visual Architecture (ESP32-S3 @ 240MHz, 466x466 CO5300 AMOLED):
 * 1. Compact 60x60 grid (8px cells = 3,600 nodes) -> Nyquist-exact for 15..65px
 *    Gaussian bloom & 2D water ripples; 3.9x fewer nodes than 118x118!
 * 2. Zero-PSRAM hot path: `s_grid_rgba` (14.4KB) + `s_theta_lut` (3.6KB) live in
 *    Internal SRAM (18KB total) so the `IRAM_ATTR` flush compositor touches ZERO
 *    PSRAM bytes and suffers ZERO 32KB L1 cache thrashing.
 * 3. Zero-multiply horizontal DDA stepping across each 8-pixel span + zero-divide
 *    exact 1-pixel rim core (`edge = ((233^2 - r^2) * 141) >> 16`) + Screen blend.
 * 4. TactOrb Ceramic Macaron Liquid Palette (#F5BC7A Apricot -> #E89CA8 Blush ->
 *    #B096F0 Mist Lavender -> #88C4F5 Ceramic Sky -> #8EDCC8 Celadon ->
 *    #C0DC92 Pistachio Sage) harmonized directly with the watch-face theme,
 *    driven by a single delicate 2D circular mist-wave suffusion across the dial.
 */

#include "app_ui.h"
#include "app_ui_aura.h"
#include "app_ui_theme.h"
#include "bsp_ai.h"
#include "bsp_display.h"
#include "bsp_haptic.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "lvgl.h"
#include "extra/others/snapshot/lv_snapshot.h"

static const char *TAG = "app_ui_aura";

#define AURA_SCREEN_SZ          466
#define AURA_CX_F               232.5f
#define AURA_CY_F               232.5f
#define AURA_R_F                233.0f
#define AURA_R_INT              233
#define AURA_R2_MAX             (AURA_R_INT * AURA_R_INT) /* 54289 */

#define AURA_GRID_SHIFT         3    /* 8px grid step */
#define AURA_GRID_STEP          (1 << AURA_GRID_SHIFT)
#define AURA_GRID_N             60   /* 59 * 8 = 472 >= 466 */
#define AURA_GRID_CELLS         (AURA_GRID_N * AURA_GRID_N)

#define AURA_TIMER_MS           16   /* 62.5Hz target synced with 16ms LVGL refr */
#define AURA_PHASE3_SETTLE_MS   300U /* Single soft mist wash dissolves cleanly into pure OLED black */
#define AURA_DISMISS_MS         320U /* Smooth contraction + fade (280..400ms spec) */
/* Inscribed glow-free center square for max bloom depth 78px (+4px bilinear pad):
 * R_in = 233 - 82 = 151 -> half-side = 151 / sqrt(2) = 106.7 -> margin >= 128px!
 * Guarantees ALL 4 diagonal corners (1:30/4:30/7:30/10:30) are inside refreshed strips
 * while skipping the entire 210x210 center watch digits -> ZERO square seam! */
#define AURA_EDGE_STRIP_PX      128
#define AURA_BLOOM_TAPER_START  62U
#define AURA_BLOOM_TAPER_END    78U

/* ---- Hot Internal-SRAM LUTs (~2.6 KB, L1 cache resident) ---- */
static uint8_t  s_exp_lut[512];   /* exp(-(i/128)^2) * 255 for u in [0, 4.0) */
static int16_t  s_sin_lut[256];   /* sin(2*pi*i/256) * 256 */
static uint8_t  s_pal_r[256];     /* Rich 7-node Apple Intelligence cyclic spectrum */
static uint8_t  s_pal_g[256];
static uint8_t  s_pal_b[256];
static uint8_t  s_core_lut[16];   /* Native 1-pixel rim core exp(-(edge/2.6)^2) * 255 */

/* Per-frame 256-angle precomputed arrays (zero division in 2D pixel loop!) */
static uint16_t s_ang_inv_body[256];
static uint16_t s_ang_inv_amb[256];
static uint8_t  s_ang_r[256];
static uint8_t  s_ang_g[256];
static uint8_t  s_ang_b[256];
static uint8_t  s_ang_gain[256];

/* ---- Precomputed 2D Field LUTs & Premultiplied Light Grid (3,600 cells) ----
 * s_grid_rgba (14.4KB) + s_theta_lut (3.6KB) reside in Internal SRAM -> ZERO PSRAM
 * reads in the per-pixel flush compositor! s_edge_lut + s_d_lut (7.2KB total) fit
 * effortlessly inside L1 Data Cache during the 0.25ms solver pass. */
static uint8_t  *s_edge_lut  = NULL; /* 255 outside circle, else 0..233 px from rim */
static uint8_t  *s_theta_lut = NULL; /* 0..255 clockwise angle from 12 o'clock (SRAM) */
static uint8_t  *s_d_lut     = NULL; /* 2D distance / 2 (0..255 -> 0..510 px) */
static int8_t   *s_ux_lut    = NULL; /* Unit radial vector X from wake origin (-127..127) */
static int8_t   *s_uy_lut    = NULL; /* Unit radial vector Y from wake origin (-127..127) */
static int8_t   *s_rx_q4     = NULL; /* Live wave-lens refraction dx in Q4 pixels (SRAM) */
static int8_t   *s_ry_q4     = NULL; /* Live wave-lens refraction dy in Q4 pixels (SRAM) */
static bool      s_refract_active = false;
static uint32_t *s_grid_rgba = NULL; /* (core_a<<24)|(r<<16)|(g<<8)|b (Internal SRAM) */

/* Cached live-screen RGB565 snapshot in PSRAM (434KB, allocated once at init).
 * Streaming directly from s_bg_snap via bsp_display_stream_frame() completely
 * bypasses LVGL 60-tick/font re-rasterization for locked 60FPS 2D ripple sweep! */
static uint8_t  *s_bg_snap    = NULL;
static uint32_t  s_bg_snap_sz = 0;
static lv_img_dsc_t s_bg_dsc  = {0};
static bool      s_bg_valid   = false;
static bool      s_bg_dirty   = false;

/* ---- Runtime Configuration & State Machine ---- */
static bool s_inited = false;
static float s_cfg_origin_deg = AURA_ORIGIN_DEG;
static uint16_t s_cfg_wake_ms = AURA_WAKE_MS;
static float s_cfg_strength   = AURA_STRENGTH;

static app_ui_aura_state_t s_state = AURA_IDLE;
static app_ui_aura_state_t s_target_after_wake = AURA_LISTENING;
static bool s_demo_mode = false;
static uint32_t s_demo_t0_ms = 0;

static int16_t s_origin_x = 312;
static int16_t s_origin_y = 14;
static int16_t s_d_lut_ox = -9999;
static int16_t s_d_lut_oy = -9999;
static bool s_origin_is_center = false;

static uint32_t s_phase_t0_ms = 0;
static uint32_t s_last_tick_ms = 0;
static uint32_t s_ripple_t0_ms = 0;
static uint32_t s_last_edge_inv_ms = 0;
static bool s_extra_ripple = false;
static bool s_need_full_clear_once = false;
static bool s_flush_attached = false;
static bool s_live_passthrough = false;

/* Performance counters (logged every 2s while active) */
static uint32_t s_perf_frames = 0;
static uint32_t s_perf_step_us = 0;
static uint32_t s_perf_blend_us = 0;
static uint32_t s_perf_win_ms = 0;

/* Smoothly interpolated animation envelopes (zero hard state transitions!) */
static float s_life_env           = 0.0f;
static float s_dismiss_start_life = 1.0f;
static bool  s_dismiss_from_wake  = false;
static int   s_dismiss_front1     = 999;
static uint32_t s_dismiss_interior_env = 0;
static int   s_last_front1        = 999;
static uint32_t s_last_interior_env = 0;
static float s_shrink_factor      = 1.0f;
static float s_audio_raw          = 0.0f;
static float s_audio_smooth       = 0.0f;
static float s_voice_gain_cur     = 1.0f;
static float s_base_w_cur         = 28.0f;
static float s_var_w_cur          = 16.0f;
static float s_state_bright       = 1.0f;
static float s_color_phase_f      = 0.0f;
static float s_wave_phase1_f      = 0.0f;
static float s_wave_phase2_f      = 0.0f;
static float s_wave_phase3_f      = 0.0f;

static lv_timer_t *s_aura_timer = NULL;

/* Optional compact floating status pill on lv_layer_top() (never hides watch face) */
static lv_obj_t *s_pill_box = NULL;
static lv_obj_t *s_pill_title = NULL;
static lv_obj_t *s_pill_sub = NULL;
static char s_pill_last_title[64] = {0};
static char s_pill_last_sub[160] = {0};
static void (*s_pill_tap_cb)(void) = NULL;

/* ---- LUT Initialization ---- */

static void build_static_luts(void)
{
    for (int i = 0; i < 512; i++) {
        float u = (float)i / 128.0f;
        float v = expf(-(u * u));
        int iv = (int)lroundf(v * 255.0f);
        if (iv < 0) iv = 0;
        if (iv > 255) iv = 255;
        s_exp_lut[i] = (uint8_t)iv;
    }

    for (int i = 0; i < 256; i++) {
        float a = (float)i * (6.28318530718f / 256.0f);
        s_sin_lut[i] = (int16_t)lroundf(sinf(a) * 256.0f);
    }

    /* Native 1-pixel frosted pearlescent glass rim core (2..3px luminous lens edge) */
    for (int e = 0; e < 16; e++) {
        float u = (float)e / 2.25f;
        float v = expf(-(u * u));
        int iv = (int)lroundf(v * 255.0f);
        if (iv > 255) iv = 255;
        s_core_lut[e] = (uint8_t)iv;
    }

    /* TactOrb Ceramic OLED Macaron Palette (harmonized with app_ui_theme_dark watch faces):
     * Warm Apricot (#F7C488) -> Soft Rose-Blush -> Mist Lavender (#CFC2F5) ->
     * Ceramic Sky (#B8DCF7) -> Celadon Dew -> Pistachio Sage (#CFE4B4) -> closed loop.
     * Slightly deepened luminance for crisp, smoky luminous glow on pure #000000 AMOLED. */
    static const uint8_t stops[7][3] = {
        { 0xF5, 0xBC, 0x7A }, /* Warm Apricot Macaron (watch-face accent) */
        { 0xE8, 0x9C, 0xA8 }, /* Soft Rose-Blush      (warm bridge)       */
        { 0xB0, 0x96, 0xF0 }, /* Mist Lavender        (theme pink/lilac)  */
        { 0x88, 0xC4, 0xF5 }, /* Ceramic Sky          (theme blue)        */
        { 0x8E, 0xDC, 0xC8 }, /* Celadon Dew          (mint bridge)       */
        { 0xC0, 0xDC, 0x92 }, /* Pistachio Sage       (watch-face green)  */
        { 0xF5, 0xBC, 0x7A }, /* Closed Loop                              */
    };
    for (int i = 0; i < 256; i++) {
        float pos = ((float)i / 256.0f) * 6.0f;
        int seg = (int)pos;
        if (seg >= 6) seg = 5;
        float t = pos - (float)seg;
        float s = t * t * (3.0f - 2.0f * t);
        s_pal_r[i] = (uint8_t)lroundf(stops[seg][0] + (stops[seg + 1][0] - stops[seg][0]) * s);
        s_pal_g[i] = (uint8_t)lroundf(stops[seg][1] + (stops[seg + 1][1] - stops[seg][1]) * s);
        s_pal_b[i] = (uint8_t)lroundf(stops[seg][2] + (stops[seg + 1][2] - stops[seg][2]) * s);
    }
}

static void build_polar_luts(void)
{
    for (int gy = 0; gy < AURA_GRID_N; gy++) {
        float y = (float)(gy * AURA_GRID_STEP);
        float dy = y - AURA_CY_F;
        for (int gx = 0; gx < AURA_GRID_N; gx++) {
            float x = (float)(gx * AURA_GRID_STEP);
            float dx = x - AURA_CX_F;
            float r = sqrtf(dx * dx + dy * dy);
            int idx = gy * AURA_GRID_N + gx;
            /* Pad +9px beyond circle so all 8x8 boundary cells have valid edge=0 corners */
            if (r > AURA_R_F + 9.0f) {
                s_edge_lut[idx] = 255;
            } else {
                int edge = (int)lroundf(AURA_R_F - r);
                if (edge < 0) edge = 0;
                if (edge > 233) edge = 233;
                s_edge_lut[idx] = (uint8_t)edge;
            }
            float ang = atan2f(dx, -dy); /* CW from 12 o'clock */
            if (ang < 0.0f) ang += 6.28318530718f;
            int th = (int)lroundf(ang * (256.0f / 6.28318530718f)) & 255;
            s_theta_lut[idx] = (uint8_t)th;
        }
    }
}

static void ensure_d_lut(int16_t ox, int16_t oy)
{
    if (!s_d_lut || (s_d_lut_ox == ox && s_d_lut_oy == oy)) return;
    s_d_lut_ox = ox;
    s_d_lut_oy = oy;
    float fx0 = (float)ox;
    float fy0 = (float)oy;
    for (int gy = 0; gy < AURA_GRID_N; gy++) {
        float dy = (float)(gy * AURA_GRID_STEP) - fy0;
        float dy2 = dy * dy;
        int row = gy * AURA_GRID_N;
        for (int gx = 0; gx < AURA_GRID_N; gx++) {
            float dx = (float)(gx * AURA_GRID_STEP) - fx0;
            float dist = sqrtf(dx * dx + dy2);
            int d_half = (int)lroundf(dist * 0.5f);
            if (d_half > 255) d_half = 255;
            s_d_lut[row + gx] = (uint8_t)d_half;
            if (s_ux_lut && s_uy_lut) {
                if (dist > 1.0f) {
                    float inv_d = 127.0f / dist;
                    s_ux_lut[row + gx] = (int8_t)lroundf(dx * inv_d);
                    s_uy_lut[row + gx] = (int8_t)lroundf(dy * inv_d);
                } else {
                    s_ux_lut[row + gx] = 0;
                    s_uy_lut[row + gx] = 0;
                }
            }
        }
    }
}

static void deg_to_rim_xy(float deg, int16_t *out_x, int16_t *out_y)
{
    float rad = deg * (3.14159265359f / 180.0f);
    *out_x = (int16_t)lroundf(AURA_CX_F + AURA_R_F * sinf(rad));
    *out_y = (int16_t)lroundf(AURA_CY_F - AURA_R_F * cosf(rad));
}

/* ---- Optional Minimal Floating Status Pill (lv_layer_top) ---- */

static void capture_bg_snapshot(void)
{
    lv_obj_t *scr = lv_scr_act();
    if (!scr || !s_bg_snap || s_bg_snap_sz == 0) return;
    lv_obj_update_layout(scr);
    if (lv_snapshot_take_to_buf(scr, LV_IMG_CF_TRUE_COLOR,
                                &s_bg_dsc, s_bg_snap, s_bg_snap_sz) == LV_RES_OK) {
        s_bg_valid = true;
        s_bg_dirty = false;
    }
}

static void on_pill_clicked(lv_event_t *e)
{
    (void)e;
    if (s_pill_tap_cb) s_pill_tap_cb();
}

static void pill_destroy(void)
{
    if (s_pill_box) {
        lv_obj_del(s_pill_box);
        s_pill_box = NULL;
        s_pill_title = NULL;
        s_pill_sub = NULL;
        s_bg_dirty = true;
    }
    s_pill_last_title[0] = '\0';
    s_pill_last_sub[0] = '\0';
    s_pill_tap_cb = NULL;
}

static void pill_apply_layout(void)
{
    if (!s_pill_box) return;
    bool dark = app_ui_is_dark();
    const app_ui_theme_t *th = app_ui_theme_get(dark);
    if (s_live_passthrough) {
        /* Compact floating pill tucked near bottom bezel so operated app UI stays unobstructed */
        lv_obj_set_size(s_pill_box, 236, 50);
        lv_obj_align(s_pill_box, LV_ALIGN_TOP_MID, 0, 372);
        lv_obj_set_style_bg_color(s_pill_box, dark ? lv_color_hex(0x16161C) : lv_color_hex(0xF6F3EE), 0);
        lv_obj_set_style_bg_opa(s_pill_box, LV_OPA_90, 0);
        lv_obj_set_style_radius(s_pill_box, 25, 0);
        lv_obj_set_style_border_width(s_pill_box, 1, 0);
        lv_obj_set_style_border_color(s_pill_box, th->accent, 0);
        lv_obj_set_style_border_opa(s_pill_box, LV_OPA_50, 0);
        lv_obj_set_style_pad_ver(s_pill_box, 3, 0);
        if (s_pill_title) {
            lv_obj_set_width(s_pill_title, 212);
            lv_obj_set_style_text_font(s_pill_title, UI_FONT_CN_CAPTION, 0);
            lv_obj_set_style_text_color(s_pill_title, dark ? lv_color_hex(0xEFECE6) : th->label, 0);
            lv_obj_align(s_pill_title, LV_ALIGN_TOP_MID, 0, 0);
        }
        if (s_pill_sub) {
            lv_obj_set_size(s_pill_sub, 216, 22);
            lv_obj_set_style_text_font(s_pill_sub, UI_FONT_CN_CAPTION, 0);
            lv_obj_set_style_text_color(s_pill_sub, th->muted, 0);
            lv_obj_align(s_pill_sub, LV_ALIGN_BOTTOM_MID, 0, 0);
        }
    } else {
        lv_obj_set_size(s_pill_box, 260, 58);
        lv_obj_align(s_pill_box, LV_ALIGN_TOP_MID, 0, 312);
        lv_obj_set_style_bg_color(s_pill_box, th->bg, 0);
        lv_obj_set_style_bg_opa(s_pill_box, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(s_pill_box, 14, 0);
        lv_obj_set_style_border_width(s_pill_box, 0, 0);
        lv_obj_set_style_pad_ver(s_pill_box, 2, 0);
        if (s_pill_title) {
            lv_obj_set_width(s_pill_title, 250);
            lv_obj_set_style_text_font(s_pill_title, UI_FONT_CN_BODY, 0);
            lv_obj_set_style_text_color(s_pill_title, dark ? lv_color_hex(0xD8D3CA) : th->label, 0);
            lv_obj_align(s_pill_title, LV_ALIGN_TOP_MID, 0, 0);
        }
        if (s_pill_sub) {
            lv_obj_set_size(s_pill_sub, 256, 24);
            lv_obj_set_style_text_font(s_pill_sub, UI_FONT_CN_CAPTION, 0);
            lv_obj_set_style_text_color(s_pill_sub, th->muted, 0);
            lv_obj_align(s_pill_sub, LV_ALIGN_BOTTOM_MID, 0, 0);
        }
    }
    lv_obj_move_foreground(s_pill_box);
    lv_obj_update_layout(s_pill_box);
}

void app_ui_aura_set_pill(const char *status_txt, const char *subtitle_txt,
                          void (*on_tap)(void))
{
    const char *t_str = status_txt ? status_txt : "";
    const char *s_str = subtitle_txt ? subtitle_txt : "";
    bool empty = (t_str[0] == '\0' && s_str[0] == '\0');
    if (empty || s_state == AURA_IDLE || s_state == AURA_DISMISS) {
        pill_destroy();
        return;
    }

    s_pill_tap_cb = on_tap;
    bool newly_created = false;
    if (!s_pill_box) {
        newly_created = true;
        /* Minimalist floating caption on lv_scr_act() so snapshot captures it on HOME,
         * and kept foregrounded over sub-pages during live AI app automation. */
        s_pill_box = lv_obj_create(lv_scr_act());
        lv_obj_remove_style_all(s_pill_box);
        lv_obj_clear_flag(s_pill_box, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(s_pill_box, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(s_pill_box, on_pill_clicked, LV_EVENT_CLICKED, NULL);

        s_pill_title = lv_label_create(s_pill_box);
        lv_label_set_long_mode(s_pill_title, LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_align(s_pill_title, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_clear_flag(s_pill_title, LV_OBJ_FLAG_CLICKABLE);

        s_pill_sub = lv_label_create(s_pill_box);
        lv_label_set_long_mode(s_pill_sub, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(s_pill_sub, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_clear_flag(s_pill_sub, LV_OBJ_FLAG_CLICKABLE);

        pill_apply_layout();
    }

    if (s_pill_title && (newly_created || strcmp(s_pill_last_title, t_str) != 0)) {
        snprintf(s_pill_last_title, sizeof(s_pill_last_title), "%s", t_str);
        lv_label_set_text(s_pill_title, s_pill_last_title);
    }
    if (s_pill_sub && (newly_created || strcmp(s_pill_last_sub, s_str) != 0)) {
        snprintf(s_pill_last_sub, sizeof(s_pill_last_sub), "%s", s_str);
        lv_label_set_text(s_pill_sub, s_pill_last_sub);
    }
}

void app_ui_aura_invalidate_bg(void)
{
    pill_apply_layout();
    if (s_live_passthrough) {
        s_bg_valid = false;
        s_need_full_clear_once = true;
        if (s_state != AURA_IDLE) {
            lv_obj_invalidate(lv_scr_act());
        }
    } else {
        s_bg_dirty = true;
    }
}

static void aura_flush_blend_cb(const lv_area_t *area, lv_color_t *color_map);

/* Only LVGL supplies clean pixels. The DMA stream must bypass this cache write
 * so refraction and glow never accumulate in the next frame's background. */
static void aura_lvgl_flush_cb(const lv_area_t *area, lv_color_t *color_map)
{
    if (s_bg_valid && !s_live_passthrough && s_bg_snap && s_state != AURA_IDLE) {
        const size_t width = area->x2 - area->x1 + 1;
        lv_color_t *dst = (lv_color_t *)s_bg_snap;
        for (int y = area->y1; y <= area->y2; ++y) {
            memcpy(dst + y * AURA_SCREEN_SZ + area->x1,
                   color_map + (y - area->y1) * width, width * sizeof(*dst));
        }
    }
    aura_flush_blend_cb(area, color_map);
}
static void invalidate_edge_strips(void);

void app_ui_aura_set_live_passthrough(bool enable)
{
    s_live_passthrough = enable;
    if (s_state == AURA_IDLE) return;

    if (enable) {
        /* Switch from frozen snapshot stream to real-time LVGL flush compositing so
         * AI-operated pages & animations run live beneath the glowing Aura bezel. */
        s_bg_valid = false;
        s_bg_dirty = false;
        s_extra_ripple = false;
        s_refract_active = false;
        if (s_state == AURA_WAKE) {
            s_state = s_target_after_wake;
            s_phase_t0_ms = lv_tick_get();
        }
        if (!s_flush_attached) {
            bsp_display_set_post_blend_cb(aura_lvgl_flush_cb);
            s_flush_attached = true;
        }
        pill_apply_layout();
        s_need_full_clear_once = true;
        lv_obj_invalidate(lv_scr_act());
    } else {
        pill_apply_layout();
        s_bg_dirty = true;
        if (s_state != AURA_WAKE && s_state != AURA_DISMISS) {
            capture_bg_snapshot();
            s_need_full_clear_once = true;
        }
    }
}

void app_ui_aura_on_ai_action(void)
{
    if (s_state == AURA_IDLE || s_state == AURA_DISMISS) return;
    /* Crisp energetic flare along the bezel confirming AI just performed an app action */
    if (s_audio_smooth < 70.0f) s_audio_smooth = 78.0f;
    s_state_bright = 1.24f;
    if (!s_live_passthrough) {
        app_ui_aura_pulse_ripple();
    } else {
        s_last_edge_inv_ms = 0;
        invalidate_edge_strips();
    }
}

bool app_ui_aura_point_in_pill(int16_t x, int16_t y)
{
    if (!s_pill_box || lv_obj_has_flag(s_pill_box, LV_OBJ_FLAG_HIDDEN)) return false;
    lv_area_t a;
    lv_obj_get_coords(s_pill_box, &a);
    return (x >= a.x1 - 14 && x <= a.x2 + 14 && y >= a.y1 - 14 && y <= a.y2 + 14);
}

/* ---- IRAM_ATTR Zero-PSRAM Zero-Divide DDA Post-Render Flush Compositor ---- */

static void IRAM_ATTR aura_flush_blend_cb(const lv_area_t *area, lv_color_t *color_map)
{
    if (s_state == AURA_IDLE || !s_grid_rgba) return;

    const int64_t t0 = esp_timer_get_time();
    const int x1 = area->x1;
    const int y1 = area->y1;
    const int x2 = area->x2;
    const int y2 = area->y2;
    const int stride = x2 - x1 + 1;

    const uint32_t * restrict grid = s_grid_rgba;
    const uint8_t  * restrict th_lut = s_theta_lut;

    for (int y = y1; y <= y2; y++) {
        const int gy = y >> AURA_GRID_SHIFT;
        const int wy1 = y & (AURA_GRID_STEP - 1);
        const int wy0 = AURA_GRID_STEP - wy1;
        const int row0 = gy * AURA_GRID_N;
        const int row1 = (gy + 1 < AURA_GRID_N ? gy + 1 : gy) * AURA_GRID_N;
        const int dy = y - AURA_R_INT;
        const int dy2 = dy * dy;

        lv_color_t *row_px = color_map + (y - y1) * stride;

        int x = x1;
        while (x <= x2) {
            const int gx = x >> AURA_GRID_SHIFT;
            const int gx1 = (gx + 1 < AURA_GRID_N) ? (gx + 1) : gx;
            const uint32_t c00 = grid[row0 + gx];
            const uint32_t c10 = grid[row0 + gx1];
            const uint32_t c01 = grid[row1 + gx];
            const uint32_t c11 = grid[row1 + gx1];

            int cell_end = ((gx + 1) << AURA_GRID_SHIFT) - 1;
            if (cell_end > x2) cell_end = x2;

            /* 1-cycle zero-skip for untouched interior watch face pixels */
            if ((c00 | c10 | c01 | c11) == 0U) {
                x = cell_end + 1;
                continue;
            }

            /* Two independent 16-bit lanes per word. Each weighted sum fits
             * in 11 bits, so the red/blue and alpha/green pairs stay exact. */
            const uint32_t mask = 0x00ff00ffU;
            const uint32_t rb_l = (((c00 & mask) * wy0 + (c01 & mask) * wy1) >> AURA_GRID_SHIFT) & mask;
            const uint32_t rb_r = (((c10 & mask) * wy0 + (c11 & mask) * wy1) >> AURA_GRID_SHIFT) & mask;
            const uint32_t ag_l = ((((c00 >> 8) & mask) * wy0 + ((c01 >> 8) & mask) * wy1) >> AURA_GRID_SHIFT) & mask;
            const uint32_t ag_r = ((((c10 >> 8) & mask) * wy0 + ((c11 >> 8) & mask) * wy1) >> AURA_GRID_SHIFT) & mask;
            const uint32_t drb = rb_r - rb_l;
            const uint32_t dag = ag_r - ag_l;
            const int x_off = x & (AURA_GRID_STEP - 1);
            uint32_t rbq = (rb_l << AURA_GRID_SHIFT) + drb * x_off;
            uint32_t agq = (ag_l << AURA_GRID_SHIFT) + dag * x_off;
            const bool has_core = ((ag_l | ag_r) >> 16) > 2;
            lv_color_t *px = &row_px[x - x1];
            if (!has_core) {
                /* Ultra-fast inner smoky bloom span: ZERO core/radius checks, ZERO unpack on pure black! */
                for (; x <= cell_end; x++, px++) {
                    uint32_t lr = rbq >> (16 + AURA_GRID_SHIFT);
                    uint32_t lg = (agq >> AURA_GRID_SHIFT) & 0xffU;
                    uint32_t lb = (rbq >> AURA_GRID_SHIFT) & 0xffU;
                    rbq += drb;
                    agq += dag;

                    if ((lr | lg | lb) == 0U) continue;
                    uint16_t cur = px->full;
                    if (cur == 0U) {
                        uint16_t out = (uint16_t)(((lr & 0xF8U) << 8) | ((lg & 0xFCU) << 3) | (lb >> 3));
                        px->full = __builtin_bswap16(out);
                    } else {
                        uint16_t raw = __builtin_bswap16(cur);
                        uint32_t sr = (raw >> 8) & 0xF8U;
                        uint32_t sg = (raw >> 3) & 0xFCU;
                        uint32_t sb = (raw << 3) & 0xF8U;
                        uint32_t dr_o = sr + (((255U - sr) * lr) >> 8);
                        uint32_t dg_o = sg + (((255U - sg) * lg) >> 8);
                        uint32_t db_o = sb + (((255U - sb) * lb) >> 8);
                        uint16_t out = (uint16_t)(((dr_o & 0xF8U) << 8) | ((dg_o & 0xFCU) << 3) | (db_o >> 3));
                        px->full = __builtin_bswap16(out);
                    }
                }
            } else {
                const uint8_t th_cell = th_lut[row0 + gx];
                const uint32_t core_cr = s_ang_r[th_cell];
                const uint32_t core_cg = s_ang_g[th_cell];
                const uint32_t core_cb = s_ang_b[th_cell];

                for (; x <= cell_end; x++, px++) {
                    uint32_t lr = rbq >> (16 + AURA_GRID_SHIFT);
                    uint32_t lg = (agq >> AURA_GRID_SHIFT) & 0xffU;
                    uint32_t lb = (rbq >> AURA_GRID_SHIFT) & 0xffU;
                    const uint32_t ca = agq >> (16 + AURA_GRID_SHIFT);
                    rbq += drb;
                    agq += dag;

                    /* Native 1-pixel frosted-white curved-glass rim core (2..3px) */
                    if (ca > 2U) {
                        const int dx = x - AURA_R_INT;
                        const int r2 = dx * dx + dy2;
                        if (r2 >= 49284 && r2 <= 54756) { /* r in [222, 234] */
                            int diff = AURA_R2_MAX - r2;
                            int edge_px = (diff <= 0) ? 0 : ((diff * 141) >> 16);
                            if (edge_px < 10) {
                                uint32_t ce = ((uint32_t)s_core_lut[edge_px] * ca) >> 8;
                                if (ce > 0U) {
                                    /* Delicate frosted-pearl highlight at outermost 0..2px curved glass rim */
                                    uint32_t wm = (edge_px <= 1) ? 116U : ((edge_px <= 3) ? 50U : 12U);
                                    uint32_t cr = core_cr + (((255U - core_cr) * wm) >> 8);
                                    uint32_t cg = core_cg + (((255U - core_cg) * wm) >> 8);
                                    uint32_t cb = core_cb + (((255U - core_cb) * wm) >> 8);
                                    uint32_t c_lr = (cr * ce) >> 8;
                                    uint32_t c_lg = (cg * ce) >> 8;
                                    uint32_t c_lb = (cb * ce) >> 8;
                                    lr = lr + (((255U - lr) * c_lr) >> 8);
                                    lg = lg + (((255U - lg) * c_lg) >> 8);
                                    lb = lb + (((255U - lb) * c_lb) >> 8);
                                }
                            }
                        }
                    }

                    if ((lr | lg | lb) == 0U) continue;
                    uint16_t cur = px->full;
                    if (cur == 0U) {
                        uint16_t out = (uint16_t)(((lr & 0xF8U) << 8) | ((lg & 0xFCU) << 3) | (lb >> 3));
                        px->full = __builtin_bswap16(out);
                    } else {
                        uint16_t raw = __builtin_bswap16(cur);
                        uint32_t sr = (raw >> 8) & 0xF8U;
                        uint32_t sg = (raw >> 3) & 0xFCU;
                        uint32_t sb = (raw << 3) & 0xF8U;
                        uint32_t dr_o = sr + (((255U - sr) * lr) >> 8);
                        uint32_t dg_o = sg + (((255U - sg) * lg) >> 8);
                        uint32_t db_o = sb + (((255U - sb) * lb) >> 8);
                        uint16_t out = (uint16_t)(((dr_o & 0xF8U) << 8) | ((dg_o & 0xFCU) << 3) | (db_o >> 3));
                        px->full = __builtin_bswap16(out);
                    }
                }
            }
        }
    }

    s_perf_blend_us += (uint32_t)(esp_timer_get_time() - t0);
}

static void IRAM_ATTR aura_fill_band_cb(int y1, int y2, int x1, int x2, lv_color_t *dst)
{
    const int w = x2 - x1 + 1;
    const uint16_t * restrict src_base = (const uint16_t *)s_bg_snap;
    if (src_base) {
        if (!s_refract_active || !s_rx_q4 || !s_ry_q4) {
            const size_t row_bytes = (size_t)w * sizeof(uint16_t);
            for (int y = y1; y <= y2; y++) {
                memcpy(dst + (y - y1) * w, src_base + y * AURA_SCREEN_SZ + x1, row_bytes);
            }
        } else {
            /* Liquid water-wave optical lens refraction over the live watch face!
             * Untouched 8px spans still use fast memcpy; wave-crest spans smoothly warp
             * digits/date along the radial wave slope (+/- 4.5px) via bilinear DDA. */
            const int8_t * restrict rx_lut = s_rx_q4;
            const int8_t * restrict ry_lut = s_ry_q4;
            for (int y = y1; y <= y2; y++) {
                const int gy = y >> AURA_GRID_SHIFT;
                const int wy1 = y & (AURA_GRID_STEP - 1);
                const int wy0 = AURA_GRID_STEP - wy1;
                const int row0 = gy * AURA_GRID_N;
                const int row1 = (gy + 1 < AURA_GRID_N ? gy + 1 : gy) * AURA_GRID_N;
                uint16_t *dst_row = (uint16_t *)(dst + (y - y1) * w);
                const uint16_t *src_row = src_base + y * AURA_SCREEN_SZ;

                int x = x1;
                while (x <= x2) {
                    const int gx = x >> AURA_GRID_SHIFT;
                    const int gx1 = (gx + 1 < AURA_GRID_N) ? (gx + 1) : gx;
                    int cell_end = ((gx + 1) << AURA_GRID_SHIFT) - 1;
                    if (cell_end > x2) cell_end = x2;

                    const int x00 = rx_lut[row0 + gx], x10 = rx_lut[row0 + gx1];
                    const int x01 = rx_lut[row1 + gx], x11 = rx_lut[row1 + gx1];
                    const int y00 = ry_lut[row0 + gx], y10 = ry_lut[row0 + gx1];
                    const int y01 = ry_lut[row1 + gx], y11 = ry_lut[row1 + gx1];

                    if ((x00 | x10 | x01 | x11 | y00 | y10 | y01 | y11) == 0) {
                        int span = cell_end - x + 1;
                        memcpy(dst_row + (x - x1), src_row + x, (size_t)span * sizeof(uint16_t));
                        x = cell_end + 1;
                        continue;
                    }

                    const int rxl = (x00 * wy0 + x01 * wy1) >> AURA_GRID_SHIFT;
                    const int rxr = (x10 * wy0 + x11 * wy1) >> AURA_GRID_SHIFT;
                    const int ryl = (y00 * wy0 + y01 * wy1) >> AURA_GRID_SHIFT;
                    const int ryr = (y10 * wy0 + y11 * wy1) >> AURA_GRID_SHIFT;
                    const int drx = rxr - rxl;
                    const int dry = ryr - ryl;
                    const int x_off = x & (AURA_GRID_STEP - 1);
                    int rx_acc = (rxl << AURA_GRID_SHIFT) + drx * x_off;
                    int ry_acc = (ryl << AURA_GRID_SHIFT) + dry * x_off;

                    for (; x <= cell_end; x++) {
                        /* Q4 * Q3 -> >>7 converts smoothly to integer pixel offset */
                        int sx = x + (rx_acc >> 7);
                        int sy = y + (ry_acc >> 7);
                        rx_acc += drx;
                        ry_acc += dry;
                        if (sx < 0) sx = 0; else if (sx >= AURA_SCREEN_SZ) sx = AURA_SCREEN_SZ - 1;
                        if (sy < 0) sy = 0; else if (sy >= AURA_SCREEN_SZ) sy = AURA_SCREEN_SZ - 1;
                        dst_row[x - x1] = src_base[sy * AURA_SCREEN_SZ + sx];
                    }
                }
            }
        }
    } else {
        memset(dst, 0, (size_t)w * (size_t)(y2 - y1 + 1) * sizeof(uint16_t));
    }
    lv_area_t area = { (lv_coord_t)x1, (lv_coord_t)y1, (lv_coord_t)x2, (lv_coord_t)y2 };
    aura_flush_blend_cb(&area, dst);
}

/* ---- Per-Frame 2D Distance-Field & Liquid Bloom Solver (~0.25ms!) ---- */

static inline uint32_t smoothstep_u8(int val, int edge0, int edge1)
{
    if (val <= edge0) return 0U;
    if (val >= edge1) return 255U;
    uint32_t u = (uint32_t)((val - edge0) * 255) / (uint32_t)(edge1 - edge0);
    return (u * u * (765U - 2U * u)) >> 16;
}

static void invalidate_rect_clamped(int x1, int y1, int x2, int y2)
{
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 >= AURA_SCREEN_SZ) x2 = AURA_SCREEN_SZ - 1;
    if (y2 >= AURA_SCREEN_SZ) y2 = AURA_SCREEN_SZ - 1;
    if (x1 > x2 || y1 > y2) return;
    lv_area_t a = { (lv_coord_t)x1, (lv_coord_t)y1, (lv_coord_t)x2, (lv_coord_t)y2 };
    lv_obj_invalidate_area(lv_scr_act(), &a);
}

static void invalidate_edge_strips(void)
{
    const int m = AURA_EDGE_STRIP_PX;
    invalidate_rect_clamped(0, 0, AURA_SCREEN_SZ - 1, m - 1);
    invalidate_rect_clamped(0, AURA_SCREEN_SZ - m, AURA_SCREEN_SZ - 1, AURA_SCREEN_SZ - 1);
    invalidate_rect_clamped(0, m, m - 1, AURA_SCREEN_SZ - m - 1);
    invalidate_rect_clamped(AURA_SCREEN_SZ - m, m, AURA_SCREEN_SZ - 1, AURA_SCREEN_SZ - m - 1);
}

static void aura_step_frame(uint32_t now)
{
    if (s_state == AURA_IDLE || !s_grid_rgba || !s_edge_lut || !s_theta_lut || !s_d_lut) return;

    const int64_t step_t0 = esp_timer_get_time();

    float dt_s = (s_last_tick_ms == 0) ? 0.016f : ((float)(now - s_last_tick_ms) * 0.001f);
    if (dt_s < 0.004f) dt_s = 0.004f;
    if (dt_s > 0.08f)  dt_s = 0.08f;
    s_last_tick_ms = now;

    /* 1. Optional standalone offline Demo timeline (zero Wi-Fi/AI dependency!) */
    if (s_demo_mode && s_state != AURA_DISMISS) {
        uint32_t del = now - s_demo_t0_ms;
        uint32_t wake_end = (uint32_t)s_cfg_wake_ms + AURA_PHASE3_SETTLE_MS;
        if (del < wake_end) {
            /* Keep Phase 1-3 2D water-wave sweep 100% unobstructed over the watch face */
        } else if (del < wake_end + 2600U) {
            if (s_state != AURA_LISTENING) s_state = AURA_LISTENING;
            float t = (float)(del - wake_end) * 0.006f;
            float sim = 38.0f + 36.0f * sinf(t) * sinf(t * 2.3f + 0.7f) + 18.0f * sinf(t * 4.1f);
            s_audio_raw = (sim < 8.0f) ? 8.0f : (sim > 94.0f ? 94.0f : sim);
            app_ui_aura_set_pill("预览 · 聆听中", "模拟麦克风音量联动", app_ui_aura_dismiss);
        } else if (del < wake_end + 4400U) {
            if (s_state != AURA_THINKING) s_state = AURA_THINKING;
            s_audio_raw = 0.0f;
            app_ui_aura_set_pill("预览 · 思考中", "柔和色彩流动 · 轻点退出", app_ui_aura_dismiss);
        } else if (del < wake_end + 6600U) {
            if (s_state != AURA_SPEAKING) s_state = AURA_SPEAKING;
            float t = (float)(del - (wake_end + 4400U)) * 0.009f;
            float sim = 44.0f + 42.0f * fabsf(sinf(t)) * (0.5f + 0.5f * sinf(t * 2.7f));
            s_audio_raw = (sim > 96.0f) ? 96.0f : sim;
            app_ui_aura_set_pill("预览 · 回答中", "模拟语音输出局部律动", app_ui_aura_dismiss);
        } else {
            s_demo_mode = false;
            app_ui_aura_dismiss();
        }
    } else if (!s_demo_mode && s_state != AURA_DISMISS) {
        /* 60Hz real-time microphone RMS & TTS output envelope coupling from bsp_ai */
        bsp_ai_status_t st = {0};
        bsp_ai_get_status(&st);
        if (st.state == BSP_AI_STATE_LISTENING || st.state == BSP_AI_STATE_SPEAKING) {
            s_audio_raw = (float)st.audio_level;
        } else {
            s_audio_raw = 0.0f;
        }

        app_ui_aura_state_t mapped = AURA_LISTENING;
        if (st.state == BSP_AI_STATE_THINKING || st.state == BSP_AI_STATE_CONNECTING) {
            mapped = AURA_THINKING;
        } else if (st.state == BSP_AI_STATE_SPEAKING) {
            mapped = AURA_SPEAKING;
        } else {
            mapped = AURA_LISTENING;
        }
        if (s_state == AURA_WAKE) {
            s_target_after_wake = mapped;
        } else {
            s_state = mapped;
        }
    }

    /* 2. Smooth audio envelope (fast attack, smooth liquid release — never flickers!) */
    float a_alpha = (s_audio_raw > s_audio_smooth) ? 0.34f : 0.12f;
    s_audio_smooth += (s_audio_raw - s_audio_smooth) * a_alpha;
    if (s_audio_smooth < 0.4f) s_audio_smooth = 0.0f;

    /* 3. Per-state continuous targets (smoothly interpolated, zero hard jumps!) */
    float tgt_color_spd  = 22.0f;
    float tgt_voice_gain = 1.0f;
    float tgt_base_w     = 28.0f;
    float tgt_var_w      = 16.0f;
    float tgt_bright     = 1.0f;

    switch (s_state) {
    case AURA_WAKE:
        tgt_color_spd  = 34.0f;
        tgt_voice_gain = 0.35f;
        tgt_base_w     = 30.0f;
        tgt_var_w      = 17.0f;
        tgt_bright     = 1.08f;
        break;
    case AURA_LISTENING:
        tgt_color_spd  = 22.0f;
        tgt_voice_gain = 1.00f;
        tgt_base_w     = 27.0f;
        tgt_var_w      = 15.0f;
        tgt_bright     = 0.98f;
        break;
    case AURA_THINKING:
        tgt_color_spd  = 46.0f;
        tgt_voice_gain = 0.12f;
        tgt_base_w     = 25.0f;
        tgt_var_w      = 17.0f;
        tgt_bright     = 0.96f;
        break;
    case AURA_SPEAKING:
        tgt_color_spd  = 28.0f;
        tgt_voice_gain = 1.22f;
        tgt_base_w     = 29.0f;
        tgt_var_w      = 19.0f;
        tgt_bright     = 1.12f;
        break;
    case AURA_DISMISS:
        tgt_color_spd  = 16.0f;
        tgt_voice_gain = 0.0f;
        tgt_base_w     = 14.0f;
        tgt_var_w      = 6.0f;
        tgt_bright     = 0.85f;
        break;
    default:
        break;
    }

    s_voice_gain_cur += (tgt_voice_gain - s_voice_gain_cur) * 0.14f;
    s_base_w_cur     += (tgt_base_w     - s_base_w_cur)     * 0.14f;
    s_var_w_cur      += (tgt_var_w      - s_var_w_cur)      * 0.14f;
    s_state_bright   += (tgt_bright     - s_state_bright)   * 0.14f;

    s_color_phase_f = fmodf(s_color_phase_f + tgt_color_spd * dt_s, 256.0f);
    s_wave_phase1_f = fmodf(s_wave_phase1_f + 26.0f * dt_s, 256.0f);
    s_wave_phase2_f = fmodf(s_wave_phase2_f + 39.0f * dt_s, 256.0f);
    s_wave_phase3_f = fmodf(s_wave_phase3_f + 54.0f * dt_s, 256.0f);

    /* 4. Phase envelope progression (WAKE 1->2->3, DISMISS 5) */
    uint32_t el_ms = now - s_phase_t0_ms;
    bool wake_sweeping = false;
    int front1 = 999;
    int reach_hw = 68; /* silky wide watercolor smoothstep transition */
    uint32_t spark_env = 0;
    uint32_t interior_env = 0;
    bool full_screen_dirty = false;

    if (s_state == AURA_WAKE) {
        wake_sweeping = true;
        s_shrink_factor += (1.0f - s_shrink_factor) * 0.28f;
        s_life_env += (1.0f - s_life_env) * 0.40f;
        if (s_life_env > 0.99f) s_life_env = 1.0f;

        uint32_t sweep_ms = (s_cfg_wake_ms < 200U) ? 200U : s_cfg_wake_ms;
        if (el_ms < 50U) {
            spark_env = 70U + (el_ms * 150U) / 50U;
        } else if (el_ms < 220U) {
            spark_env = ((220U - el_ms) * 220U) / 170U;
        } else {
            spark_env = 0U;
        }

        /* Single silky-soft 2D circular mist wave blooming gently across the whole dial */
        const float max_dist = s_origin_is_center ? 256.0f : 496.0f;
        if (el_ms <= 16U) {
            front1 = 4;
        } else {
            float u = (float)(el_ms - 16U) / (float)(sweep_ms - 16U);
            float travel = (u < 1.0f) ? (1.0f - powf(1.0f - u, 1.65f)) : (1.0f + (u - 1.0f) * 0.55f);
            front1 = (int)(travel * max_dist);
        }

        const uint32_t fade_start = (sweep_ms > 80U) ? (sweep_ms - 60U) : sweep_ms;
        const uint32_t fade_end   = sweep_ms + AURA_PHASE3_SETTLE_MS;
        const uint32_t fade_dur   = fade_end - fade_start;
        if (el_ms < 55U) {
            interior_env = (el_ms * 255U) / 55U;
        } else if (el_ms < fade_start) {
            interior_env = 255U;
        } else if (el_ms < fade_end) {
            uint32_t rem = fade_end - el_ms;
            interior_env = (rem * rem * 255U) / (fade_dur * fade_dur);
        } else {
            s_state = s_target_after_wake;
            s_phase_t0_ms = now;
            s_need_full_clear_once = true;
            wake_sweeping = false;
            interior_env = 0U;
            /* If woken directly on top of a dynamic sub-page, switch to live LVGL compositing
             * right after the 500ms wake wave finishes so timers/toys stay live underneath. */
            if (!s_demo_mode && app_ui_get_page() != APP_UI_PAGE_HOME) {
                s_live_passthrough = true;
                s_bg_valid = false;
                pill_apply_layout();
            }
        }
    } else if (s_state == AURA_DISMISS) {
        if (el_ms >= AURA_DISMISS_MS) {
            s_state = AURA_IDLE;
            s_life_env = 0.0f;
            s_demo_mode = false;
            s_live_passthrough = false;
            s_dismiss_from_wake = false;
            if (s_flush_attached) {
                bsp_display_set_post_blend_cb(NULL);
                s_flush_attached = false;
            }
            pill_destroy();
            if (s_aura_timer) lv_timer_pause(s_aura_timer);
            lv_obj_invalidate(lv_scr_act());
            return;
        }
        float u = (float)el_ms / (float)AURA_DISMISS_MS;
        float inv = 1.0f - u;
        s_shrink_factor = 0.20f + 0.80f * inv * inv;
        s_life_env = s_dismiss_start_life * inv * inv;
        if (s_dismiss_from_wake) {
            /* Keep partial wake reach mask and fade mist smoothly instead of flashing unreached rim */
            wake_sweeping = true;
            front1 = s_dismiss_front1;
            interior_env = (uint32_t)((float)s_dismiss_interior_env * inv * inv);
            full_screen_dirty = true;
        }
    } else {
        s_life_env += (1.0f - s_life_env) * 0.22f;
        s_shrink_factor += (1.0f - s_shrink_factor) * 0.22f;
        if (s_extra_ripple) {
            uint32_t rel = now - s_ripple_t0_ms;
            if (rel < 420U) {
                front1 = (int)((float)rel * 0.78f);
                uint32_t rem = 420U - rel;
                interior_env = (rem * rem * 185U) / (420U * 420U);
                full_screen_dirty = true;
            } else {
                s_extra_ripple = false;
                s_need_full_clear_once = true;
            }
        }
    }

    /* Remember latest wake wavefront for seamless mid-wake dismiss */
    if (s_state == AURA_WAKE) {
        s_last_front1 = front1;
        s_last_interior_env = interior_env;
    }

    /* 5. Fast 256-angle pre-pass: rich Apple chromatic flow + organic lobe widths */
    const int c_scroll = (int)s_color_phase_f & 255;
    const int p1 = (int)s_wave_phase1_f & 255;
    const int p2 = (int)s_wave_phase2_f & 255;
    const int p3 = (int)s_wave_phase3_f & 255;
    const float voice_drive = s_audio_smooth * s_voice_gain_cur;
    const float dyn_base = (s_base_w_cur + voice_drive * 0.22f) * s_shrink_factor;
    const float dyn_var  = (s_var_w_cur  + voice_drive * 0.19f) * s_shrink_factor;

    for (int k = 0; k < 256; k++) {
        int h1 = s_sin_lut[(k * 2 + p1) & 255];
        int h2 = s_sin_lut[(k * 3 - p2) & 255];
        int h3 = s_sin_lut[(k * 5 + p3) & 255];
        int wave_q8 = (h1 * 132 + h2 * 84 + h3 * 40) >> 8; /* approx [-256, +256] */

        int warp = (h1 * 12 + h2 * 7) >> 8;
        int cidx = (k + c_scroll + warp) & 255;
        s_ang_r[k] = s_pal_r[cidx];
        s_ang_g[k] = s_pal_g[cidx];
        s_ang_b[k] = s_pal_b[cidx];

        float w_f = dyn_base + dyn_var * ((float)wave_q8 / 256.0f);
        float min_w = (s_state == AURA_DISMISS) ? 5.0f : 15.0f;
        if (w_f < min_w) w_f = min_w;
        if (w_f > 65.0f) w_f = 65.0f;

        int w_i = (int)w_f;
        int amb_i = (w_i * 9) / 5; /* 1.8 * dynamic_width */
        if (amb_i < 10) amb_i = 10;
        s_ang_inv_body[k] = (uint16_t)((128U * 256U) / (uint32_t)w_i);
        s_ang_inv_amb[k]  = (uint16_t)((128U * 256U) / (uint32_t)amb_i);

        /* Lush localized brightness sheen (220..255 so Apple colors stay deep & rich!) */
        int gain = 224 + ((wave_q8 * 30) >> 8) + (int)(voice_drive * 0.25f);
        if (gain < 175) gain = 175;
        if (gain > 255) gain = 255;
        s_ang_gain[k] = (uint8_t)gain;
    }

    /* 6. Ultra-fast 60x60 Fixed-Point 2D Water-Ripple & Liquid Bloom Solver */
    float density = s_cfg_strength * 1.12f * s_life_env * s_state_bright;
    if (density > 1.05f) density = 1.05f;
    const uint32_t global_mul = (uint32_t)lroundf(density * 256.0f);
    const bool interior_active = (wake_sweeping || s_extra_ripple) && (interior_env > 2U || spark_env > 2U);
    s_refract_active = interior_active && (interior_env > 12U) &&
                       (s_rx_q4 != NULL) && (s_ry_q4 != NULL) &&
                       (s_ux_lut != NULL) && (s_uy_lut != NULL);

    for (int idx = 0; idx < AURA_GRID_CELLS; idx++) {
        const uint8_t edge = s_edge_lut[idx];
        if (edge == 255U) {
            s_grid_rgba[idx] = 0U;
            if (s_refract_active) { s_rx_q4[idx] = 0; s_ry_q4[idx] = 0; }
            continue;
        }

        if (!interior_active && edge >= AURA_BLOOM_TAPER_END) {
            s_grid_rgba[idx] = 0U;
            continue;
        }

        const int d = (int)s_d_lut[idx] << 1; /* 2px-resolution exact 2D distance */
        uint32_t reach = 255U;
        uint32_t pulse1_wash = 0U; /* broad, feathery single watercolor wavefront (sigma ~64px) */
        uint32_t pulse1_soft = 0U; /* gentle soft leading belly (sigma ~32px, zero hard ring) */
        int slope_q4 = 0; /* Delicate +-1.4px optical breath along the single wave slope */

        if (wake_sweeping) {
            reach = smoothstep_u8(front1 - d, -reach_hw, reach_hw);

            int sdd1 = d - front1;
            int dd1 = (sdd1 < 0) ? -sdd1 : sdd1;
            if (dd1 * 2 < 512) pulse1_wash = s_exp_lut[dd1 * 2];
            if (dd1 * 4 < 512) pulse1_soft = s_exp_lut[dd1 * 4];

            if (s_refract_active && pulse1_wash > 20U && dd1 < 72) {
                slope_q4 = (-sdd1 * (int)pulse1_wash) / 280; /* subtle +-1.4px liquid breath */
            }

            if (reach == 0U && pulse1_wash == 0U && spark_env == 0U) {
                s_grid_rgba[idx] = 0U;
                if (s_refract_active) { s_rx_q4[idx] = 0; s_ry_q4[idx] = 0; }
                continue;
            }
        } else if (s_extra_ripple) {
            int sdd1 = d - front1;
            int dd1 = (sdd1 < 0) ? -sdd1 : sdd1;
            if (dd1 * 2 < 512) pulse1_wash = s_exp_lut[dd1 * 2];
            if (dd1 * 4 < 512) pulse1_soft = s_exp_lut[dd1 * 4];
            if (s_refract_active && pulse1_wash > 20U && dd1 < 72) {
                slope_q4 = (-sdd1 * (int)pulse1_wash) / 320;
            }
        }

        if (s_refract_active) {
            if (slope_q4 != 0) {
                slope_q4 = (slope_q4 * (int)interior_env) >> 8;
                if (slope_q4 > 24) slope_q4 = 24;
                else if (slope_q4 < -24) slope_q4 = -24;
                s_rx_q4[idx] = (int8_t)((slope_q4 * (int)s_ux_lut[idx]) >> 7);
                s_ry_q4[idx] = (int8_t)((slope_q4 * (int)s_uy_lut[idx]) >> 7);
            } else {
                s_rx_q4[idx] = 0;
                s_ry_q4[idx] = 0;
            }
        }

        const uint8_t th = s_theta_lut[idx];
        uint32_t cr = s_ang_r[th];
        uint32_t cg = s_ang_g[th];
        uint32_t cb = s_ang_b[th];

        /* Subtle chromatic drift as the single mist wavefront glides past */
        if (pulse1_wash > 24U) {
            uint8_t cshift = (uint8_t)((th + c_scroll + (pulse1_wash >> 3)) & 255U);
            cr = (cr * 3U + s_pal_r[cshift]) >> 2;
            cg = (cg * 3U + s_pal_g[cshift]) >> 2;
            cb = (cb * 3U + s_pal_b[cshift]) >> 2;
        }

        /* Bezel 3-layer smoky ceramic bloom (activated by 2D reach mask) */
        uint32_t bloom_soft = 0U;
        if (edge < AURA_BLOOM_TAPER_END && reach > 0U) {
            uint32_t inv_b = s_ang_inv_body[th];
            uint32_t inv_a = s_ang_inv_amb[th];
            if (pulse1_wash > 0U) {
                uint32_t swell = 256U - ((pulse1_wash * 72U) >> 8);
                inv_b = (inv_b * swell) >> 8;
                inv_a = (inv_a * swell) >> 8;
            }
            uint32_t ub = ((uint32_t)edge * inv_b) >> 8;
            uint32_t ua = ((uint32_t)edge * inv_a) >> 8;
            uint32_t body = (ub < 512U) ? s_exp_lut[ub] : 0U;
            uint32_t amb  = (ua < 512U) ? s_exp_lut[ua] : 0U;

            /* Reference-matched smoky bloom: 0.46*body (118) + 0.24*ambient (62) */
            uint32_t b_mix = (118U * body + 62U * amb) >> 8;
            if (pulse1_soft > 0U) {
                b_mix += (b_mix * pulse1_soft) >> 9;
            }
            if (b_mix > 255U) b_mix = 255U;
            if (edge > AURA_BLOOM_TAPER_START) {
                uint32_t tap = ((AURA_BLOOM_TAPER_END - edge) * 255U) /
                               (AURA_BLOOM_TAPER_END - AURA_BLOOM_TAPER_START);
                b_mix = (b_mix * tap) >> 8;
            }
            bloom_soft = (((b_mix * reach) >> 8) * s_ang_gain[th]) >> 8;
        }

        /* Single delicate 2D mist-wave suffusing gently across the entire dial:
         * - Broad, feathery single pastel wash (~19% peak) with ZERO secondary rings
         * - Whisper-faint (~7%) translucent afterglow veil behind the wave that
         *   evaporates completely into pure OLED black as the sweep finishes. */
        uint32_t ripple_color_e = 0U;
        uint32_t ripple_crest_w = 0U;
        if (interior_env > 0U && (pulse1_wash > 0U || (wake_sweeping && reach > 0U))) {
            uint32_t band = (36U * pulse1_wash + 14U * pulse1_soft) >> 8;
            uint32_t veil = wake_sweeping ? ((18U * reach) >> 8) : 0U;
            uint32_t rc = band + veil;
            if (rc > 255U) rc = 255U;
            ripple_color_e = (rc * interior_env) >> 8;
            uint32_t rw = (14U * pulse1_soft) >> 8;
            ripple_crest_w = (rw * interior_env) >> 8;
        }

        /* Phase 1 gentle origin drop (warm ceramic apricot-pearl tint, no harsh flash) */
        uint32_t spark_l = 0U;
        uint32_t spark_w = 0U;
        if (spark_env > 0U && d < 88) {
            uint32_t us_outer = (uint32_t)d * 4U;
            uint32_t us_core  = (uint32_t)d * 9U;
            if (us_outer < 512U) spark_l = ((uint32_t)s_exp_lut[us_outer] * spark_env) >> 8;
            if (us_core  < 512U) spark_w = ((uint32_t)s_exp_lut[us_core]  * spark_env) >> 8;
        }

        uint32_t soft_e = (bloom_soft * global_mul) >> 8;
        soft_e += ripple_color_e;
        if (soft_e > 255U) soft_e = 255U;

        uint32_t lr = (cr * soft_e) >> 8;
        uint32_t lg = (cg * soft_e) >> 8;
        uint32_t lb = (cb * soft_e) >> 8;

        /* Whisper-soft warm pearl sheen right along the single wave belly */
        if (ripple_crest_w > 0U) {
            lr += (ripple_crest_w * 250U) >> 8;
            lg += (ripple_crest_w * 236U) >> 8;
            lb += (ripple_crest_w * 218U) >> 8;
            if (lr > 255U) lr = 255U;
            if (lg > 255U) lg = 255U;
            if (lb > 255U) lb = 255U;
        }

        if (spark_l > 0U) {
            uint32_t sp_r = (((cr * spark_l) >> 8) * 150U >> 8) + ((spark_w * 136U) >> 8);
            uint32_t sp_g = (((cg * spark_l) >> 8) * 150U >> 8) + ((spark_w * 124U) >> 8);
            uint32_t sp_b = (((cb * spark_l) >> 8) * 150U >> 8) + ((spark_w * 108U) >> 8);
            lr += sp_r; if (lr > 255U) lr = 255U;
            lg += sp_g; if (lg > 255U) lg = 255U;
            lb += sp_b; if (lb > 255U) lb = 255U;
        }

        /* Native 1-pixel frosted-glass rim core intensity */
        uint32_t core_a = 0U;
        if (edge <= 18U) {
            uint32_t c_base = (reach * s_ang_gain[th]) >> 8;
            if (pulse1_soft > 0U) {
                c_base += (pulse1_soft * 48U) >> 8;
                if (c_base > 255U) c_base = 255U;
            }
            core_a = (((c_base * 290U) >> 8) * global_mul) >> 8;
            if (spark_l > 0U) core_a += (spark_l >> 2);
            if (core_a > 255U) core_a = 255U;
        }

        s_grid_rgba[idx] = (core_a << 24) | (lr << 16) | (lg << 8) | lb;
    }

    s_perf_step_us += (uint32_t)(esp_timer_get_time() - step_t0);
    s_perf_frames++;
    if (s_perf_win_ms == 0) {
        s_perf_win_ms = now;
    } else if ((uint32_t)(now - s_perf_win_ms) >= 1000U) {
        uint32_t dt_ms = now - s_perf_win_ms;
        uint32_t fps = (s_perf_frames * 1000U) / (dt_ms ? dt_ms : 1U);
        uint32_t avg_step = s_perf_step_us / (s_perf_frames ? s_perf_frames : 1U);
        uint32_t avg_blend = s_perf_blend_us / (s_perf_frames ? s_perf_frames : 1U);
        bsp_display_stats_t ds = {0};
        bsp_display_get_stats(&ds);
        ESP_LOGI(TAG, "Aura perf: %lu FPS | disp=%lu FPS (frame=%lu us) | solver=%lu us | blend=%lu us | st=%d",
                 (unsigned long)fps, (unsigned long)ds.fps, (unsigned long)ds.last_frame_us,
                 (unsigned long)avg_step, (unsigned long)avg_blend, (int)s_state);
        s_perf_frames = 0;
        s_perf_step_us = 0;
        s_perf_blend_us = 0;
        s_perf_win_ms = now;
    }

    /* 7. Direct Ping-Pong QSPI DMA Stream on static HOME; Live LVGL flush compositing on sub-pages */
    bool refresh_now = false;
    if (!s_live_passthrough && s_bg_snap && !s_bg_valid && !wake_sweeping && s_state != AURA_DISMISS) {
        /* Recover 60FPS snapshot stream if live_passthrough was turned off during WAKE/DISMISS */
        capture_bg_snapshot();
        refresh_now = true;
    }
    if (s_bg_valid && !s_live_passthrough) {
        if (s_bg_dirty && !wake_sweeping && s_state != AURA_DISMISS) {
            capture_bg_snapshot();
            refresh_now = true;
        }
        bool full_circle = wake_sweeping || s_need_full_clear_once || full_screen_dirty || refresh_now;
        s_need_full_clear_once = false;
        bsp_display_stream_frame(aura_fill_band_cb, full_circle, AURA_EDGE_STRIP_PX);
    } else {
        if (s_need_full_clear_once || full_screen_dirty) {
            s_need_full_clear_once = false;
            s_last_edge_inv_ms = now;
            lv_obj_invalidate(lv_scr_act());
        } else if (wake_sweeping) {
            int rad = front1 + reach_hw + 24;
            if (rad >= 380) {
                lv_obj_invalidate(lv_scr_act());
            } else {
                invalidate_rect_clamped(s_origin_x - rad, s_origin_y - rad,
                                        s_origin_x + rad, s_origin_y + rad);
            }
        } else if (!s_live_passthrough || (uint32_t)(now - s_last_edge_inv_ms) >= 32U) {
            s_last_edge_inv_ms = now;
            invalidate_edge_strips();
        }
    }
}

static void aura_timer_cb(lv_timer_t *t)
{
    (void)t;
    aura_step_frame(lv_tick_get());
}

/* ---- Public API ---- */

void app_ui_aura_init(void)
{
    if (s_inited) return;

    build_static_luts();

    /* Place hot compositor buffers (18KB total) in Internal SRAM -> ZERO PSRAM reads per pixel! */
    s_grid_rgba = heap_caps_calloc(AURA_GRID_CELLS, sizeof(uint32_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_grid_rgba) {
        s_grid_rgba = heap_caps_calloc(AURA_GRID_CELLS, sizeof(uint32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    s_theta_lut = heap_caps_malloc(AURA_GRID_CELLS * sizeof(uint8_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_theta_lut) {
        s_theta_lut = heap_caps_malloc(AURA_GRID_CELLS * sizeof(uint8_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    /* Read-only 14.4KB solver LUTs in PSRAM (L1-cache resident during 0.25ms solve) */
    s_edge_lut  = heap_caps_malloc(AURA_GRID_CELLS * sizeof(uint8_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_d_lut     = heap_caps_malloc(AURA_GRID_CELLS * sizeof(uint8_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_ux_lut    = heap_caps_malloc(AURA_GRID_CELLS * sizeof(int8_t),  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_uy_lut    = heap_caps_malloc(AURA_GRID_CELLS * sizeof(int8_t),  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    /* Live 7.2KB wave-refraction displacement grid in Internal SRAM (fallback PSRAM) */
    s_rx_q4     = heap_caps_calloc(AURA_GRID_CELLS, sizeof(int8_t),   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_rx_q4) s_rx_q4 = heap_caps_calloc(AURA_GRID_CELLS, sizeof(int8_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_ry_q4     = heap_caps_calloc(AURA_GRID_CELLS, sizeof(int8_t),   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_ry_q4) s_ry_q4 = heap_caps_calloc(AURA_GRID_CELLS, sizeof(int8_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    if (!s_edge_lut || !s_theta_lut || !s_d_lut || !s_grid_rgba) {
        ESP_LOGE(TAG, "Alloc failed for Liquid Aura LUTs");
        free(s_grid_rgba); s_grid_rgba = NULL;
        free(s_theta_lut); s_theta_lut = NULL;
        free(s_edge_lut);  s_edge_lut = NULL;
        free(s_d_lut);     s_d_lut = NULL;
        free(s_ux_lut);    s_ux_lut = NULL;
        free(s_uy_lut);    s_uy_lut = NULL;
        free(s_rx_q4);     s_rx_q4 = NULL;
        free(s_ry_q4);     s_ry_q4 = NULL;
        return;
    }

    /* Preallocate persistent 466x466 RGB565 background snapshot buffer in PSRAM (~424KB, alloc once) */
    s_bg_snap_sz = AURA_SCREEN_SZ * AURA_SCREEN_SZ * sizeof(lv_color_t);
    s_bg_snap = heap_caps_malloc(s_bg_snap_sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_bg_snap) {
        s_bg_snap_sz = 0;
        ESP_LOGW(TAG, "PSRAM snapshot buffer alloc failed; falling back to LVGL redraw");
    }

    build_polar_luts();
    deg_to_rim_xy(s_cfg_origin_deg, &s_origin_x, &s_origin_y);
    ensure_d_lut(s_origin_x, s_origin_y);

    s_aura_timer = lv_timer_create(aura_timer_cb, AURA_TIMER_MS, NULL);
    if (s_aura_timer) lv_timer_pause(s_aura_timer);

    s_inited = true;
    ESP_LOGI(TAG, "System Liquid Aura 60FPS direct-stream ready (origin=%.1f deg -> (%d,%d), wake=%ums, strength=%.2f, snap=%s)",
             s_cfg_origin_deg, (int)s_origin_x, (int)s_origin_y,
             (unsigned)s_cfg_wake_ms, s_cfg_strength, s_bg_snap ? "PSRAM" : "OFF");
}

void app_ui_aura_set_config(float origin_deg, uint16_t wake_ms, float strength)
{
    s_cfg_origin_deg = origin_deg;
    if (wake_ms < 200U) wake_ms = 200U;
    if (wake_ms > 1500U) wake_ms = 1500U;
    s_cfg_wake_ms = wake_ms;
    if (strength < 0.10f) strength = 0.10f;
    if (strength > 1.00f) strength = 1.00f;
    s_cfg_strength = strength;
}

static void start_wake_at(int16_t ox, int16_t oy, bool is_center, bool demo_only)
{
    if (!s_inited) app_ui_aura_init();
    if (!s_inited) return;

    s_origin_x = ox;
    s_origin_y = oy;
    s_origin_is_center = is_center;
    ensure_d_lut(ox, oy);

    /* Capture clean live screen snapshot ONCE before starting t=0ms clock */
    s_live_passthrough = false;
    s_last_edge_inv_ms = 0;
    pill_destroy();
    capture_bg_snapshot();

    uint32_t now = lv_tick_get();
    s_state = AURA_WAKE;
    s_target_after_wake = AURA_LISTENING;
    s_demo_mode = demo_only;
    s_demo_t0_ms = now;
    s_phase_t0_ms = now;
    s_last_tick_ms = now;
    s_extra_ripple = false;
    s_dismiss_from_wake = false;
    s_need_full_clear_once = false;
    s_shrink_factor = 1.0f;
    if (s_life_env < 0.85f) s_life_env = 0.90f;
    s_base_w_cur = 28.0f;
    s_var_w_cur  = 16.0f;
    s_audio_raw = 0.0f;
    s_perf_frames = 0;
    s_perf_step_us = 0;
    s_perf_blend_us = 0;
    s_perf_win_ms = now;

    /* Align initial palette phase so BOOT origin (70 deg) blooms in Warm Apricot (#F5BC7A),
     * echoing the watch face's signature Apricot accent -> Rose-Blush -> Mist Lavender -> Sky -> Sage */
    s_color_phase_f = 206.0f;

    /* Synchronized crisp tactile impulse at exact light ignition (t = 0ms) */
    bsp_haptic_play_async(HAP_SELECTION);

    if (!s_flush_attached) {
        bsp_display_set_post_blend_cb(aura_lvgl_flush_cb);
        s_flush_attached = true;
    }
    if (s_aura_timer) lv_timer_resume(s_aura_timer);

    aura_step_frame(now);
}

void app_ui_aura_trigger_boot(bool demo_only)
{
    int16_t ox = 312, oy = 14;
    deg_to_rim_xy(s_cfg_origin_deg, &ox, &oy);
    start_wake_at(ox, oy, false, demo_only);
}

void app_ui_aura_trigger_center(bool demo_only)
{
    start_wake_at(AURA_R_INT, AURA_R_INT, true, demo_only);
}

void app_ui_aura_trigger_demo(void)
{
    app_ui_aura_trigger_boot(true);
}

void app_ui_aura_pulse_ripple(void)
{
    if (s_state == AURA_IDLE || s_state == AURA_DISMISS) return;
    s_ripple_t0_ms = lv_tick_get();
    s_extra_ripple = true;
}

void app_ui_aura_set_state(app_ui_aura_state_t state)
{
    if (s_state == AURA_IDLE || s_state == AURA_DISMISS || s_demo_mode) return;
    if (state == AURA_IDLE || state == AURA_DISMISS) {
        app_ui_aura_dismiss();
        return;
    }
    if (s_state == AURA_WAKE) {
        if (state == AURA_LISTENING || state == AURA_THINKING || state == AURA_SPEAKING) {
            s_target_after_wake = state;
        }
        return;
    }
    s_state = state;
}

void app_ui_aura_set_audio_level(uint8_t level_pct)
{
    if (s_demo_mode) return;
    if (level_pct > 100U) level_pct = 100U;
    s_audio_raw = (float)level_pct;
}

void app_ui_aura_dismiss(void)
{
    if (s_state == AURA_IDLE || s_state == AURA_DISMISS) return;
    bool was_wake = (s_state == AURA_WAKE);
    s_demo_mode = false;
    s_extra_ripple = false;
    pill_destroy();
    if (s_bg_valid && s_bg_dirty) {
        capture_bg_snapshot();
    }
    s_dismiss_from_wake = was_wake;
    if (was_wake) {
        s_dismiss_front1 = s_last_front1;
        s_dismiss_interior_env = s_last_interior_env;
    }
    s_state = AURA_DISMISS;
    s_phase_t0_ms = lv_tick_get();
    s_dismiss_start_life = (s_life_env > 0.05f) ? s_life_env : 0.5f;
    s_need_full_clear_once = true;
}

void app_ui_aura_stop_now(void)
{
    if (s_state == AURA_IDLE && !s_flush_attached && !s_pill_box) return;
    s_state = AURA_IDLE;
    s_life_env = 0.0f;
    s_demo_mode = false;
    s_live_passthrough = false;
    s_extra_ripple = false;
    s_refract_active = false;
    if (s_flush_attached) {
        bsp_display_set_post_blend_cb(NULL);
        s_flush_attached = false;
    }
    pill_destroy();
    if (s_aura_timer) lv_timer_pause(s_aura_timer);
    lv_obj_invalidate(lv_scr_act());
}

app_ui_aura_state_t app_ui_aura_get_state(void)
{
    return s_state;
}

bool app_ui_aura_is_active(void)
{
    return s_state != AURA_IDLE;
}

bool app_ui_aura_is_demo(void)
{
    return s_demo_mode && s_state != AURA_IDLE;
}
