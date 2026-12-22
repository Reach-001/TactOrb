/*
 * TactOrb app_ui — Apple Watch / Pixel Watch Grade Router, Live-Underlay
 * Gesture Engine, Interactive Swipe-Back, and AOD Ambient System Loop.
 *
 * Key UX architecture:
 * - Persistent HOME watch face container (`s_home_cont`) stays alive behind
 *   sub-pages so returning to HOME reveals the real face in real time with
 *   scale/brightness parallax (240->256 zoom, 110->255 opa) and ZERO rebuild flash.
 * - HOME 4-way drag follows the finger live (axis-locked, resistance + subtle
 *   scale compression) and fires a crisp HAP_SELECTION detent the instant the
 *   commit threshold (>=68px) is crossed.
 * - Sub-pages support effortless full-screen right-swipe back (as well as
 *   right-edge inward swipe), excluding active slider drags, with 1:1 follow,
 *   live underlay reveal, threshold detent haptic, and 180ms ease-out settle.
 * - Modal overlays (AI / WALLET) slide up from bottom, dim/recede HOME, and
 *   dismiss via swipe-down, edge swipe, or tapping the visible dark scrim.
 * - Living device loop: 15s idle on HOME enters minimalist AMOLED AOD (38%
 *   smooth brightness fade + quiet time-only face); 60s idle on sub-pages
 *   auto-returns to HOME (paused during active Pomodoro or Captive Portal).
 */

#include "app_ui.h"
#include "app_ui_aura.h"
#include "app_ui_theme.h"
#include "app_ui_pages.h"

#include "bsp_ai.h"
#include "bsp_audio.h"
#include "bsp_display.h"
#include "bsp_haptic.h"
#include "bsp_i2c.h"
#include "bsp_imu.h"
#include "bsp_ioexp.h"
#include "bsp_nfc.h"
#include "bsp_power.h"
#include "bsp_touch.h"
#include "bsp_wifi_time.h"
#include "hw_diag_ui.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "lvgl.h"
#include "extra/others/snapshot/lv_snapshot.h"

static const char *TAG = "app_ui";

/* ---- gesture thresholds ---- */
#define TAP_MAX_DIST_PX     12
#define TAP_MAX_MS          250
#define LONG_PRESS_MS       520
#define HOME_SWIPE_COMMIT   68
#define BACK_LOCK_PX        18
#define BACK_COMMIT_PX      80
#define NAV_STACK_DEPTH     8
#define TICK_PERIOD_MS      100

/* ---- living system timeouts ---- */
#define AOD_IDLE_MS             15000
#define FOCUS_AUTO_AOD_IDLE_MS  20000
#define AUTO_HOME_IDLE_MS       60000
#define AOD_BRIGHTNESS_PCT  38

static bool s_dark = true;
static lv_obj_t *s_scr = NULL;
static lv_obj_t *s_home_cont = NULL; /* persistent live HOME container */
static lv_obj_t *s_page_cont = NULL; /* active foreground sub-page (NULL when HOME) */
static lv_obj_t *s_hold_ring = NULL;
static app_ui_page_t s_page = APP_UI_PAGE_HOME;
static lv_timer_t *s_tick_timer = NULL;
static bool s_animating = false;

/* Navigation stack: stack[0] is always HOME; top is current page. */
static app_ui_page_t s_nav_stack[NAV_STACK_DEPTH];
static char s_nav_params[NAV_STACK_DEPTH][32] = {{0}};
static int s_nav_depth = 0;
static char s_stub_param[32] = {0};

/* BOOT button requests (thread-safe flags from Core 0 main.c). */
static volatile bool s_home_requested = false;
static volatile bool s_wallet_requested = false;

/* Gesture recognizer state. */
static bool s_g_pressed = false;
static int16_t s_g_sx = 0, s_g_sy = 0;
static uint32_t s_g_st_ms = 0;
static bool s_g_long_fired = false;
static bool s_g_hold_pre_fired = false;
static bool s_g_detent_fired = false;
static bool s_g_dragged = false;
static bool s_g_on_blank = false;
static bool s_g_on_slider = false;
static int8_t s_g_home_axis = 0;     /* 0=none, 1=horizontal, 2=vertical */
static int8_t s_g_back_dir = 0;      /* +1 right-swipe back, -1 right-edge left-swipe back */
static bool s_g_back_locked = false;
static bool s_g_back_rejected = false;
static bool s_g_quick_arc_used = false;
static bool s_nav_animating = false;
static bool s_nav_commit_pending = false;

/* AOD & smooth brightness state. */
static uint32_t s_last_activity_ms = 0;
static bool s_ambient = false;
static bool s_aod_wake_swallow = false;
static uint8_t s_user_brightness = 80;
static int s_cur_brightness = 80;
static int s_target_brightness = 80;

/* Hardware sensor / dock event state (100ms tick). */
static uint8_t s_flip_down_ticks = 0;
static bool s_flip_latched = false;
static uint32_t s_flip_cooldown_ms = 0;
static bool s_mag_docked = false;
static uint8_t s_mag_on_ticks = 0;
static uint8_t s_mag_off_ticks = 0;
static bool s_double_tap_inited = false;
static uint32_t s_last_double_tap_seq = 0;
static uint32_t s_last_touch_samples = 0;
static uint32_t s_last_touch_ms = 0;
static bool s_touch_prev_pressed = false;
static bool s_ai_overlay_active = false;
static bool s_ai_enter_pending = false;
static uint32_t s_ai_overlay_t0_ms = 0;
static uint32_t s_ai_idle_since_ms = 0;
static const char * volatile s_cur_page_key = "home";

static void gesture_cb(lv_event_t *e);
static void build_home_container(void);
static void router_build_subpage(app_ui_page_t page, const char *param, lv_dir_t from);
static void router_go_ex(app_ui_page_t page, const char *param, lv_dir_t from, bool push, bool preserve_ai);
static void router_go(app_ui_page_t page, const char *param, lv_dir_t from, bool push);
static void router_pop_now_ex(bool skip_enter, bool preserve_ai);
static void close_overlay_anim(void);

static void update_cur_page_key(app_ui_page_t page, const char *param)
{
    switch (page) {
    case APP_UI_PAGE_HOME:     s_cur_page_key = "home"; break;
    case APP_UI_PAGE_EDIT:     s_cur_page_key = "edit"; break;
    case APP_UI_PAGE_QUICK:    s_cur_page_key = "quick"; break;
    case APP_UI_PAGE_LAUNCHER: s_cur_page_key = "launcher"; break;
    case APP_UI_PAGE_WALLET:   s_cur_page_key = "wallet"; break;
    case APP_UI_PAGE_AI:       s_cur_page_key = "ai"; break;
    case APP_UI_PAGE_TOOLS:    s_cur_page_key = "tools"; break;
    case APP_UI_PAGE_TOYS:     s_cur_page_key = "toys"; break;
    case APP_UI_PAGE_GLANCE:   s_cur_page_key = "glance"; break;
    case APP_UI_PAGE_FOCUS:    s_cur_page_key = "focus"; break;
    case APP_UI_PAGE_WIFI:     s_cur_page_key = "wifi"; break;
    case APP_UI_PAGE_DOCK:     s_cur_page_key = "dock"; break;
    case APP_UI_PAGE_SETTINGS: s_cur_page_key = "settings"; break;
    case APP_UI_PAGE_DIAG:     s_cur_page_key = "diag"; break;
    case APP_UI_PAGE_STUB:
        if (param && strcmp(param, "骰子") == 0)           s_cur_page_key = "dice";
        else if (param && strcmp(param, "木鱼") == 0)      s_cur_page_key = "woodfish";
        else if (param && strcmp(param, "棘轮") == 0)      s_cur_page_key = "ratchet";
        else if (param && strcmp(param, "电子宠物") == 0)  s_cur_page_key = "pet";
        else if (param && strcmp(param, "触觉反馈") == 0)  s_cur_page_key = "haptic";
        else if (param && strcmp(param, "关于设备") == 0)  s_cur_page_key = "about";
        else                                               s_cur_page_key = "stub";
        break;
    default:
        s_cur_page_key = "home";
        break;
    }
}

/* ---- animation wrappers (strict -Werror=cast-function-type safe) ---- */

static void anim_set_x_cb(void *var, int32_t v)
{
    lv_obj_set_x((lv_obj_t *)var, (lv_coord_t)v);
}

static void anim_set_y_cb(void *var, int32_t v)
{
    lv_obj_set_y((lv_obj_t *)var, (lv_coord_t)v);
}

static void anim_start_prop(lv_obj_t *obj, lv_anim_exec_xcb_t cb,
                            int32_t from, int32_t to, uint32_t ms,
                            lv_anim_path_cb_t path, lv_anim_ready_cb_t ready)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, obj);
    lv_anim_set_exec_cb(&a, cb);
    lv_anim_set_values(&a, from, to);
    lv_anim_set_time(&a, ms);
    lv_anim_set_path_cb(&a, path ? path : lv_anim_path_ease_out);
    if (ready) lv_anim_set_ready_cb(&a, ready);
    lv_anim_start(&a);
}

/* ---- AOD & activity helpers ---- */

static void wake_from_ambient(bool swallow_tap)
{
    s_last_activity_ms = lv_tick_get();
    if (!s_ambient) return;
    s_ambient = false;
    s_aod_wake_swallow = swallow_tap;
    s_target_brightness = (int)s_user_brightness;
    app_ui_pages_set_ambient(false);
    ESP_LOGI(TAG, "Wake from AOD -> brightness %u%%", (unsigned)s_user_brightness);
}

static void enter_ambient(void)
{
    if (s_ambient || s_page != APP_UI_PAGE_HOME) return;
    s_ambient = true;
    int aod_br = (s_user_brightness < AOD_BRIGHTNESS_PCT)
                     ? (int)s_user_brightness
                     : AOD_BRIGHTNESS_PCT;
    s_target_brightness = aod_br;
    app_ui_pages_set_ambient(true);
    ESP_LOGI(TAG, "Enter AMOLED AOD ambient mode -> brightness %d%%", aod_br);
}

void app_ui_notify_brightness(uint8_t pct)
{
    if (pct < 10) pct = 10;
    if (pct > 100) pct = 100;
    s_user_brightness = pct;
    s_cur_brightness = (int)pct;
    s_target_brightness = (int)pct;
    s_last_activity_ms = lv_tick_get();
}

/* ---- HOME live underlay helpers (ZERO software zoom/opa layer overhead!) ---- */

static void home_set_visible(bool visible)
{
    if (!s_home_cont) return;
    lv_anim_del(s_home_cont, anim_set_x_cb);
    lv_anim_del(s_home_cont, anim_set_y_cb);
    lv_obj_set_pos(s_home_cont, 0, 0);
    if (visible) lv_obj_clear_flag(s_home_cont, LV_OBJ_FLAG_HIDDEN);
    else         lv_obj_add_flag(s_home_cont, LV_OBJ_FLAG_HIDDEN);
}

static void build_home_container(void)
{
    if (s_home_cont) {
        lv_anim_del(s_home_cont, NULL);
        lv_obj_del(s_home_cont);
        s_home_cont = NULL;
    }
    lv_obj_t *cont = lv_obj_create(s_scr);
    lv_obj_set_size(cont, 466, 466);
    lv_obj_set_pos(cont, 0, 0);
    lv_obj_set_style_bg_color(cont, app_ui_theme_get(s_dark)->bg, 0);
    lv_obj_set_style_bg_opa(cont, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(cont, 0, 0);
    lv_obj_set_style_pad_all(cont, 0, 0);
    lv_obj_clear_flag(cont, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(cont, gesture_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(cont, gesture_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(cont, gesture_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(cont, gesture_cb, LV_EVENT_PRESS_LOST, NULL);
    lv_obj_move_background(cont);
    s_home_cont = cont;
    app_ui_pages_build(APP_UI_PAGE_HOME, cont, NULL);
}

void app_ui_rebuild_home(void)
{
    if (s_page == APP_UI_PAGE_DIAG) return;
    build_home_container();
    if (s_page != APP_UI_PAGE_HOME && s_page != APP_UI_PAGE_AI && s_page != APP_UI_PAGE_WALLET) {
        home_set_visible(false);
    }
}

/* ---- Apple Watch full-face snapshot shrink/expand on HOME <-> EDIT ---- */
static uint8_t *s_snap_buf = NULL;
static uint32_t s_snap_buf_sz = 0;
static lv_img_dsc_t s_snap_dsc = {0};
static lv_obj_t *s_hold_snap_img = NULL;
static lv_obj_t *s_expand_img = NULL;
static lv_obj_t *s_expand_ring = NULL;

static void expand_anim_clear(void)
{
    bool had_expand = (s_expand_img != NULL || s_expand_ring != NULL);
    if (s_expand_img) {
        lv_anim_del(s_expand_img, NULL);
        lv_obj_del(s_expand_img);
        s_expand_img = NULL;
    }
    if (s_expand_ring) {
        lv_obj_del(s_expand_ring);
        s_expand_ring = NULL;
    }
    if (had_expand && s_page == APP_UI_PAGE_HOME) {
        home_set_visible(true);
    }
}

static void expand_step_cb(void *var, int32_t p_q10)
{
    (void)var;
    /* p_q10: 0 (50% preview card) -> 1024 (100% full-screen HOME) */
    int32_t dy = -29 + ((29 * p_q10) >> 10);
    if (s_expand_img) {
        int32_t zoom = 128 + ((128 * p_q10) >> 10);
        lv_img_set_zoom(s_expand_img, (uint16_t)zoom);
        lv_obj_set_y(s_expand_img, (lv_coord_t)dy);
    }
    if (s_expand_ring) {
        int32_t sz = 249 + ((215 * p_q10) >> 10);
        int32_t cy = 233 + dy;
        lv_obj_set_size(s_expand_ring, (lv_coord_t)sz, (lv_coord_t)sz);
        lv_obj_set_pos(s_expand_ring, (lv_coord_t)(233 - sz / 2), (lv_coord_t)(cy - sz / 2));
        lv_obj_set_style_border_opa(s_expand_ring, (lv_opa_t)(220 - ((220 * p_q10) >> 10)), 0);
    }
}

static void expand_ready_cb(lv_anim_t *a)
{
    (void)a;
    expand_anim_clear();
    if (s_page == APP_UI_PAGE_HOME) {
        home_set_visible(true);
    }
}

static void hold_ring_clear(void)
{
    if (s_hold_ring) {
        lv_obj_del(s_hold_ring);
        s_hold_ring = NULL;
    }
    if (s_hold_snap_img) {
        lv_obj_del(s_hold_snap_img);
        s_hold_snap_img = NULL;
        if (s_page == APP_UI_PAGE_HOME) {
            home_set_visible(true);
        }
    }
}

static void hold_ring_update(uint32_t dt_ms)
{
    if (!s_scr || !s_home_cont) return;
    expand_anim_clear();
    if (!s_hold_snap_img) {
        uint32_t need = lv_snapshot_buf_size_needed(s_home_cont, LV_IMG_CF_TRUE_COLOR);
        if (need > 0 && (!s_snap_buf || s_snap_buf_sz < need)) {
            if (s_snap_buf) heap_caps_free(s_snap_buf);
            s_snap_buf = heap_caps_malloc(need, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            s_snap_buf_sz = s_snap_buf ? need : 0;
        }
        if (s_snap_buf && s_snap_buf_sz >= need) {
            memset(s_snap_buf, 0, need);
            if (lv_snapshot_take_to_buf(s_home_cont, LV_IMG_CF_TRUE_COLOR,
                                        &s_snap_dsc, s_snap_buf, s_snap_buf_sz) == LV_RES_OK) {
                home_set_visible(false);
                s_hold_snap_img = lv_img_create(s_scr);
                lv_img_set_src(s_hold_snap_img, &s_snap_dsc);
                lv_obj_set_pos(s_hold_snap_img, 0, 0);
                lv_img_set_pivot(s_hold_snap_img, 233, 233);
                lv_img_set_antialias(s_hold_snap_img, false);
                lv_obj_clear_flag(s_hold_snap_img, LV_OBJ_FLAG_CLICKABLE);
            }
        }
        if (!s_hold_ring) {
            const app_ui_theme_t *th = app_ui_theme_get(s_dark);
            s_hold_ring = lv_obj_create(s_scr);
            lv_obj_set_size(s_hold_ring, 464, 464);
            lv_obj_set_pos(s_hold_ring, 1, 1);
            lv_obj_set_style_radius(s_hold_ring, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_opa(s_hold_ring, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(s_hold_ring, 3, 0);
            lv_obj_set_style_border_color(s_hold_ring, th->accent, 0);
            lv_obj_set_style_border_opa(s_hold_ring, 0, 0);
            lv_obj_set_style_shadow_width(s_hold_ring, 0, 0);
            lv_obj_clear_flag(s_hold_ring, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        }
    }
    int32_t span = (int32_t)(LONG_PRESS_MS - 80);
    int32_t el = (int32_t)dt_ms - 80;
    if (el < 0) el = 0;
    if (el > span) el = span;
    /* Smooth cubic ease-out: entire 466x466 watch face shrinks 100% -> 50% (233x233)
     * and glides center 233 -> 204 to land pixel-exact inside the EDIT preview card! */
    int32_t rem = span - el;
    int64_t r3 = (int64_t)rem * rem * rem;
    int64_t s3 = (int64_t)span * span * span;
    int32_t p_q10 = 1024 - (int32_t)((r3 * 1024) / s3);

    int32_t dy = -((29 * p_q10) >> 10);
    if (s_hold_snap_img) {
        int32_t zoom = 256 - ((128 * p_q10) >> 10); /* 256 (100%) -> 128 (50% = 233px) */
        lv_img_set_zoom(s_hold_snap_img, (uint16_t)zoom);
        lv_obj_set_y(s_hold_snap_img, (lv_coord_t)dy);
    }
    if (s_hold_ring) {
        int32_t sz = 464 - ((215 * p_q10) >> 10);   /* 464 -> 249 (exact EDIT frame) */
        int32_t cy = 233 + dy;
        lv_obj_set_size(s_hold_ring, (lv_coord_t)sz, (lv_coord_t)sz);
        lv_obj_set_pos(s_hold_ring, (lv_coord_t)(233 - sz / 2), (lv_coord_t)(cy - sz / 2));
        lv_obj_set_style_border_opa(s_hold_ring, (lv_opa_t)(30 + ((200 * p_q10) >> 10)), 0);
    }
}

/* ---- theme & getters ---- */

void app_ui_set_dark(bool dark)
{
    if (s_dark == dark) return;
    wake_from_ambient(false);
    expand_anim_clear();
    hold_ring_clear();
    s_dark = dark;
    if (s_scr) {
        lv_obj_set_style_bg_color(s_scr, app_ui_theme_get(s_dark)->bg, 0);
    }
    if (s_page == APP_UI_PAGE_DIAG) return;
    app_ui_page_t cur = s_page;
    const char *param = (cur == APP_UI_PAGE_STUB) ? s_stub_param : NULL;
    if (s_page_cont) {
        app_ui_pages_cleanup_subpage();
        lv_anim_del(s_page_cont, NULL);
        lv_obj_del(s_page_cont);
        s_page_cont = NULL;
    }
    s_animating = false;
    s_nav_animating = false;
    s_nav_commit_pending = false;
    build_home_container();
    if (cur != APP_UI_PAGE_HOME) {
        home_set_visible(cur == APP_UI_PAGE_AI || cur == APP_UI_PAGE_WALLET);
        router_build_subpage(cur, param, LV_DIR_NONE);
    }
    if (app_ui_aura_is_active()) {
        app_ui_aura_set_live_passthrough(cur != APP_UI_PAGE_HOME);
    }
}

bool app_ui_is_dark(void) { return s_dark; }
app_ui_page_t app_ui_get_page(void) { return s_page; }
bool app_ui_is_ambient(void) { return s_ambient; }
void app_ui_request_home(void) { s_home_requested = true; }
void app_ui_request_wallet(void) { s_wallet_requested = true; }

/* ---- router ---- */

static void subpage_leave(void)
{
    hold_ring_clear();
    if (s_page == APP_UI_PAGE_DIAG) {
        hw_diag_ui_destroy();
        s_page = APP_UI_PAGE_HOME;
        build_home_container();
        bsp_imu_set_polling(true);
    }
    if (s_page_cont) {
        app_ui_pages_cleanup_subpage();
        lv_anim_del(s_page_cont, NULL);
        lv_obj_del(s_page_cont);
        s_page_cont = NULL;
    }
    s_animating = false;
    s_nav_animating = false;
    s_nav_commit_pending = false;
}

static void page_enter_ready_cb(lv_anim_t *a)
{
    (void)a;
    s_animating = false;
    /* Once an opaque sub-page covers the screen, hide HOME so LVGL never
     * wastes CPU redrawing pixels underneath! */
    if (s_page != APP_UI_PAGE_HOME && s_page != APP_UI_PAGE_AI) {
        home_set_visible(false);
    }
}

static void page_animate_in(lv_obj_t *cont, lv_dir_t from)
{
    /* Pure integer translation — ZERO software transform_zoom / opa layers! */
    if (s_page == APP_UI_PAGE_WALLET || s_page == APP_UI_PAGE_EDIT) {
        home_set_visible(false);
        s_animating = false;
        return;
    }
    if (s_page == APP_UI_PAGE_AI) {
        /* AI owns its own Siri-style origin halo + iris wipe choreography on top of live HOME */
        s_animating = false;
        return;
    }
    s_animating = true;
    int32_t sx = 0, sy = 0;
    if (from == LV_DIR_TOP) sy = -466;
    else if (from == LV_DIR_BOTTOM) sy = 466;
    else if (from == LV_DIR_LEFT) sx = -466;
    else if (from == LV_DIR_RIGHT) sx = 466;
    else sy = 64; /* LV_DIR_NONE: crisp short upward slide (native 60FPS) */

    lv_obj_set_pos(cont, sx, sy);
    if (sx != 0) {
        anim_start_prop(cont, anim_set_x_cb, sx, 0, 200,
                        lv_anim_path_ease_out, page_enter_ready_cb);
    } else {
        anim_start_prop(cont, anim_set_y_cb, sy, 0, from == LV_DIR_NONE ? 160 : 200,
                        lv_anim_path_ease_out, page_enter_ready_cb);
    }
}

static void ai_overlay_stop(void)
{
    s_ai_enter_pending = false;
    s_ai_idle_since_ms = 0;
    if (s_ai_overlay_active) {
        s_ai_overlay_active = false;
        bsp_ai_leave();
    }
    if (app_ui_aura_is_active()) {
        app_ui_aura_dismiss();
    }
}

static void ai_overlay_stop_now(void)
{
    s_ai_enter_pending = false;
    s_ai_idle_since_ms = 0;
    if (s_ai_overlay_active) {
        s_ai_overlay_active = false;
        bsp_ai_leave();
    }
    if (app_ui_aura_is_active()) {
        app_ui_aura_stop_now();
    }
}

static void ai_overlay_pill_tap(void)
{
    uint32_t now = lv_tick_get();
    s_last_activity_ms = now;
    s_ai_idle_since_ms = 0;
    if (!s_ai_overlay_active) {
        app_ui_aura_dismiss();
        return;
    }
    if (s_ai_enter_pending) {
        s_ai_enter_pending = false;
        bsp_haptic_play_async(HAP_SELECTION);
        app_ui_aura_pulse_ripple();
        bsp_ai_enter();
        return;
    }
    bsp_haptic_play_async(HAP_SELECTION);
    app_ui_aura_pulse_ripple();
    bsp_ai_toggle_listen();
}

void app_ui_start_ai_overlay(bool from_boot)
{
    wake_from_ambient(false);
    expand_anim_clear();
    if (s_page == APP_UI_PAGE_DIAG) return;

    s_ai_overlay_active = true;
    s_ai_enter_pending = true; /* Defer network/Opus/NVS startup until 500ms wake sweep completes */
    s_ai_overlay_t0_ms = lv_tick_get();
    s_ai_idle_since_ms = 0;
    if (from_boot) {
        app_ui_aura_trigger_boot(false);
    } else {
        app_ui_aura_trigger_center(false);
    }
}

void app_ui_start_aura_demo(void)
{
    s_ai_enter_pending = false;
    s_ai_idle_since_ms = 0;
    if (s_ai_overlay_active) {
        s_ai_overlay_active = false;
        bsp_ai_leave();
    }
    wake_from_ambient(false);
    expand_anim_clear();
    if (s_page != APP_UI_PAGE_HOME) {
        router_go(APP_UI_PAGE_HOME, NULL, LV_DIR_NONE, false);
    }
    app_ui_aura_trigger_demo();
}

static void ai_overlay_sync_pill(void)
{
    if (!s_ai_overlay_active || app_ui_aura_is_demo() ||
        app_ui_aura_get_state() == AURA_DISMISS) {
        return;
    }
    uint32_t now = lv_tick_get();
    /* Keep the 500ms Phase 1-3 2D wavefront sweep 100% unobstructed & zero-contention! */
    if ((uint32_t)(now - s_ai_overlay_t0_ms) < 540U) {
        return;
    }
    if (s_ai_enter_pending) {
        s_ai_enter_pending = false;
        bsp_ai_enter();
    }
    /* Wait until AURA_WAKE refraction finishes completely so the floating pill never jitters */
    if (app_ui_aura_get_state() == AURA_WAKE) {
        return;
    }

    bsp_ai_status_t st = {0};
    bsp_ai_get_status(&st);
    const char *title = "TactOrb 助手";
    const char *sub = st.subtitle[0] ? st.subtitle : "";
    switch (st.state) {
    case BSP_AI_STATE_CONNECTING: title = "正在连接"; break;
    case BSP_AI_STATE_ACTIVATING:
        title = "设备绑定码";
        if (st.activation_code[0]) sub = st.activation_code;
        break;
    case BSP_AI_STATE_LISTENING:  title = "正在聆听"; break;
    case BSP_AI_STATE_THINKING:   title = "思考中…"; break;
    case BSP_AI_STATE_SPEAKING:   title = "回答中"; break;
    case BSP_AI_STATE_READY:      title = "TactOrb 待命"; break;
    case BSP_AI_STATE_ERROR:
        title = "连接异常";
        if (!sub[0]) sub = "轻点重试 · 短按退出";
        break;
    default: break;
    }
    app_ui_aura_set_pill(title, sub, ai_overlay_pill_tap);
}

static void router_build_subpage(app_ui_page_t page, const char *param, lv_dir_t from)
{
    if (page == APP_UI_PAGE_DIAG) {
        ai_overlay_stop_now();
        if (s_home_cont) {
            app_ui_pages_cleanup();
            lv_anim_del(s_home_cont, NULL);
            lv_obj_del(s_home_cont);
            s_home_cont = NULL;
        }
        bsp_i2c_scan_result_t res = {0};
        bsp_i2c_scan(&res);
        hw_diag_ui_create(&res);
        if (param && strcmp(param, "lra") == 0) {
            lv_obj_update_layout(lv_scr_act());
            hw_diag_ui_goto_page(7);
        }
        s_page = APP_UI_PAGE_DIAG;
        s_page_cont = NULL;
        s_animating = false;
        ESP_LOGI(TAG, "Entered diagnostics (hw_diag_ui)");
        return;
    }

    /* AI starts transparent so its Siri-style rim halo blooms over the live watch face
     * for ~230ms before the circular black iris covers the screen and calls
     * app_ui_ai_backdrop_settled() to switch to opaque 60FPS pure-black canvas! */
    bool is_overlay = (page == APP_UI_PAGE_AI);
    lv_obj_t *cont = lv_obj_create(s_scr);
    lv_obj_set_size(cont, 466, 466);
    lv_obj_set_pos(cont, 0, 0);
    lv_obj_set_style_bg_color(cont, app_ui_theme_get(s_dark)->bg, 0);
    lv_obj_set_style_bg_opa(cont, is_overlay ? LV_OPA_TRANSP : LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(cont, 0, 0);
    lv_obj_set_style_pad_all(cont, 0, 0);
    lv_obj_clear_flag(cont, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(cont, gesture_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(cont, gesture_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(cont, gesture_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(cont, gesture_cb, LV_EVENT_PRESS_LOST, NULL);

    s_page_cont = cont;
    s_page = page;
    app_ui_pages_build(page, cont, param);
    page_animate_in(cont, from);
}

static void router_go_ex(app_ui_page_t page, const char *param, lv_dir_t from, bool push, bool preserve_ai)
{
    bool same_page = (page == s_page);
    if (same_page && page == APP_UI_PAGE_STUB) {
        const char *want = param ? param : "";
        same_page = (strcmp(s_stub_param, want) == 0);
    }
    if (same_page) {
        if (preserve_ai && (s_ai_overlay_active || app_ui_aura_is_active())) {
            app_ui_aura_on_ai_action();
        }
        return;
    }

    if (preserve_ai) {
        /* AI-driven automation jump must never be silently dropped by an in-flight anim */
        s_animating = false;
        s_nav_animating = false;
        s_nav_commit_pending = false;
    } else if ((s_animating || s_nav_animating) && !(page == APP_UI_PAGE_HOME && !push)) {
        return;
    }

    /* User-driven navigation (or standalone DIAG screen) exits active AI overlay;
     * AI-driven automation jumps keep the voice session + glowing Aura rim alive! */
    if ((!preserve_ai || page == APP_UI_PAGE_DIAG) && (s_ai_overlay_active || app_ui_aura_is_active())) {
        ai_overlay_stop_now();
    }

    wake_from_ambient(false);
    expand_anim_clear();

    if (page == APP_UI_PAGE_HOME) {
        s_nav_depth = 1;
        s_nav_stack[0] = APP_UI_PAGE_HOME;
        s_nav_params[0][0] = '\0';
        subpage_leave();
        s_page = APP_UI_PAGE_HOME;
        s_stub_param[0] = '\0';
        home_set_visible(true);
        update_cur_page_key(APP_UI_PAGE_HOME, NULL);
        if (preserve_ai && (s_ai_overlay_active || app_ui_aura_is_active())) {
            app_ui_aura_set_live_passthrough(false);
            app_ui_aura_on_ai_action();
        }
        return;
    }

    if (page == APP_UI_PAGE_STUB) {
        snprintf(s_stub_param, sizeof(s_stub_param), "%s", param ? param : "");
        param = s_stub_param;
    } else {
        s_stub_param[0] = '\0';
    }

    if (preserve_ai) {
        /* Keep navigation stack shallow (HOME -> target) so manual back always returns HOME cleanly */
        s_nav_stack[0] = APP_UI_PAGE_HOME;
        s_nav_params[0][0] = '\0';
        s_nav_stack[1] = page;
        snprintf(s_nav_params[1], sizeof(s_nav_params[1]), "%s", s_stub_param);
        s_nav_depth = 2;
    } else if (push && s_nav_depth < NAV_STACK_DEPTH) {
        s_nav_stack[s_nav_depth] = page;
        snprintf(s_nav_params[s_nav_depth], sizeof(s_nav_params[s_nav_depth]), "%s", s_stub_param);
        s_nav_depth++;
    }

    if (page == APP_UI_PAGE_AI) from = LV_DIR_NONE;          /* Siri rim halo + iris bloom */
    else if (page == APP_UI_PAGE_WALLET) from = LV_DIR_NONE; /* cards do staggered spring rise */

    subpage_leave();
    home_set_visible(true);
    router_build_subpage(page, param, from);
    update_cur_page_key(page, param);

    if (preserve_ai && page != APP_UI_PAGE_DIAG && (s_ai_overlay_active || app_ui_aura_is_active())) {
        app_ui_aura_set_live_passthrough(true);
        app_ui_aura_on_ai_action();
    }
    ESP_LOGI(TAG, "Nav -> page %d [%s] (depth %d, ai=%d)", (int)page, s_cur_page_key, s_nav_depth, (int)preserve_ai);
}

static void router_go(app_ui_page_t page, const char *param, lv_dir_t from, bool push)
{
    router_go_ex(page, param, from, push, false);
}

static void router_pop_now_ex(bool skip_enter, bool preserve_ai)
{
    if (!preserve_ai && (s_ai_overlay_active || app_ui_aura_is_active())) {
        ai_overlay_stop_now();
    }
    if (s_nav_depth <= 2) {
        /* Returning directly to persistent live HOME — ZERO rebuild! */
        s_nav_depth = 1;
        s_nav_stack[0] = APP_UI_PAGE_HOME;
        subpage_leave();
        s_page = APP_UI_PAGE_HOME;
        s_stub_param[0] = '\0';
        home_set_visible(true);
        update_cur_page_key(APP_UI_PAGE_HOME, NULL);
        if (preserve_ai && (s_ai_overlay_active || app_ui_aura_is_active())) {
            app_ui_aura_set_live_passthrough(false);
            app_ui_aura_on_ai_action();
        }
        ESP_LOGI(TAG, "Nav back -> HOME (live underlay)");
        return;
    }
    s_nav_depth--;
    app_ui_page_t prev = s_nav_stack[s_nav_depth - 1];
    snprintf(s_stub_param, sizeof(s_stub_param), "%s", s_nav_params[s_nav_depth - 1]);
    const char *param = (prev == APP_UI_PAGE_STUB) ? s_stub_param : NULL;
    subpage_leave();
    home_set_visible(prev == APP_UI_PAGE_AI || prev == APP_UI_PAGE_WALLET);
    router_build_subpage(prev, param, LV_DIR_NONE);
    if (skip_enter && s_page_cont) {
        lv_anim_del(s_page_cont, NULL);
        lv_obj_set_pos(s_page_cont, 0, 0);
        s_animating = false;
    }
    update_cur_page_key(prev, param);
    if (preserve_ai && (s_ai_overlay_active || app_ui_aura_is_active())) {
        app_ui_aura_set_live_passthrough(prev != APP_UI_PAGE_HOME);
        app_ui_aura_on_ai_action();
    }
    ESP_LOGI(TAG, "Nav back -> page %d [%s] (depth %d)", (int)prev, s_cur_page_key, s_nav_depth);
}

static void router_pop_now(bool skip_enter)
{
    router_pop_now_ex(skip_enter, false);
}

static void snap_back_y_ready_cb(lv_anim_t *a)
{
    (void)a;
    if (s_page == APP_UI_PAGE_QUICK && s_home_cont) {
        home_set_visible(false);
    }
}

static void overlay_close_ready_cb(lv_anim_t *a)
{
    (void)a;
    s_nav_animating = false;
    bsp_haptic_play_async(HAP_TAP);
    router_pop_now(true);
}

static void close_overlay_anim(void)
{
    if (s_nav_animating || !s_page_cont) {
        router_pop_now(true);
        return;
    }
    s_nav_animating = true;
    lv_anim_del(s_page_cont, NULL);
    if (s_nav_depth <= 2) home_set_visible(true);

    /* Pure vertical drop (zero container opa layer -> 60FPS!) */
    anim_start_prop(s_page_cont, anim_set_y_cb,
                    lv_obj_get_y(s_page_cont), 466, 180,
                    lv_anim_path_ease_in, overlay_close_ready_cb);
}

static void settle_back_ready_cb(lv_anim_t *a)
{
    (void)a;
    bool commit = s_nav_commit_pending;
    s_nav_animating = false;
    s_nav_commit_pending = false;
    if (commit) {
        if (!s_g_detent_fired) bsp_haptic_play_async(HAP_SELECTION);
        router_pop_now(true);
    } else if (s_page != APP_UI_PAGE_HOME && s_page != APP_UI_PAGE_AI) {
        home_set_visible(false);
    }
}

static void settle_back_anim(int8_t dir, bool commit)
{
    if (s_page == APP_UI_PAGE_AI) {
        if (commit) close_overlay_anim();
        return;
    }
    if (!s_page_cont) {
        if (commit) {
            bsp_haptic_play_async(HAP_SELECTION);
            router_pop_now(true);
        }
        return;
    }
    if (commit && s_nav_depth <= 2) home_set_visible(true);
    s_nav_animating = true;
    s_nav_commit_pending = commit;
    lv_anim_del(s_page_cont, NULL);

    anim_start_prop(s_page_cont, anim_set_x_cb,
                    lv_obj_get_x(s_page_cont), commit ? (int32_t)dir * 466 : 0, 160,
                    lv_anim_path_ease_out, settle_back_ready_cb);
}

void app_ui_notify_activity(void)
{
    s_last_activity_ms = lv_tick_get();
}

void app_ui_ai_backdrop_settled(void)
{
    if (s_page != APP_UI_PAGE_AI || !s_page_cont) return;
    lv_obj_set_style_bg_opa(s_page_cont, LV_OPA_COVER, 0);
    home_set_visible(false);
}

void app_ui_drag_page_x(int16_t dx)
{
    if (!s_page_cont || s_nav_animating) return;
    if (s_nav_depth <= 2) home_set_visible(true);
    if (dx > 466) dx = 466;
    if (dx < -466) dx = -466;
    lv_obj_set_x(s_page_cont, (lv_coord_t)dx);
}

void app_ui_finish_drag_page_x(int8_t dir, bool commit)
{
    if (s_nav_animating) return;
    if (dir == 0) dir = -1;
    /* Wallet already fires its own selection detent during horizontal drag */
    s_g_detent_fired = true;
    settle_back_anim(dir, commit);
}

static void settle_vertical_close(int8_t dir_y)
{
    if (!s_page_cont || s_nav_animating) {
        router_pop_now(true);
        return;
    }
    if (s_nav_depth <= 2) home_set_visible(true);
    s_nav_animating = true;
    s_nav_commit_pending = true;
    lv_anim_del(s_page_cont, NULL);
    anim_start_prop(s_page_cont, anim_set_y_cb,
                    lv_obj_get_y(s_page_cont), (int32_t)dir_y * 466, 180,
                    lv_anim_path_ease_out, settle_back_ready_cb);
}

void app_ui_nav_go(app_ui_page_t page, const char *param)
{
    expand_anim_clear();
    if (page == APP_UI_PAGE_AI) {
        /* Unified System Liquid Aura overlay: keep live HOME/DOCK visible instead of replacing screen */
        if (s_page == APP_UI_PAGE_LAUNCHER) {
            router_go(APP_UI_PAGE_HOME, NULL, LV_DIR_NONE, false);
        }
        app_ui_start_ai_overlay(false);
        return;
    }
    lv_dir_t from = (page == APP_UI_PAGE_EDIT || page == APP_UI_PAGE_WALLET ||
                     page == APP_UI_PAGE_DOCK ||
                     page == APP_UI_PAGE_HOME) ? LV_DIR_NONE : LV_DIR_RIGHT;
    router_go(page, param, from, true);
}

void app_ui_nav_back(void)
{
    if (s_nav_animating) return;
    if (s_page == APP_UI_PAGE_AI) {
        close_overlay_anim();
        return;
    }
    if (s_page == APP_UI_PAGE_WALLET) {
        s_g_detent_fired = false;
        settle_back_anim(-1, true);
        return;
    }
    if (s_page == APP_UI_PAGE_QUICK && s_nav_depth == 2) {
        settle_vertical_close(-1);
        return;
    }
    if (s_page == APP_UI_PAGE_LAUNCHER && s_nav_depth == 2) {
        settle_vertical_close(1);
        return;
    }
    router_pop_now(false);
}

void app_ui_nav_back_expand(void)
{
    expand_anim_clear();
    if (!s_scr || !s_home_cont) {
        router_pop_now(false);
        return;
    }
    /* Ensure HOME is momentarily visible to capture a fresh snapshot of the newly chosen face */
    home_set_visible(true);
    lv_obj_update_layout(s_home_cont);
    uint32_t need = lv_snapshot_buf_size_needed(s_home_cont, LV_IMG_CF_TRUE_COLOR);
    if (need > 0 && (!s_snap_buf || s_snap_buf_sz < need)) {
        if (s_snap_buf) heap_caps_free(s_snap_buf);
        s_snap_buf = heap_caps_malloc(need, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        s_snap_buf_sz = s_snap_buf ? need : 0;
    }
    bool got_snap = false;
    if (s_snap_buf && s_snap_buf_sz >= need) {
        memset(s_snap_buf, 0, need);
        got_snap = (lv_snapshot_take_to_buf(s_home_cont, LV_IMG_CF_TRUE_COLOR,
                                            &s_snap_dsc, s_snap_buf, s_snap_buf_sz) == LV_RES_OK);
    }
    router_pop_now(false);
    if (!got_snap || s_page != APP_UI_PAGE_HOME) return;

    home_set_visible(false);
    s_expand_img = lv_img_create(s_scr);
    lv_img_set_src(s_expand_img, &s_snap_dsc);
    lv_obj_set_pos(s_expand_img, 0, -29);
    lv_img_set_pivot(s_expand_img, 233, 233);
    lv_img_set_zoom(s_expand_img, 128);
    lv_img_set_antialias(s_expand_img, false);
    lv_obj_clear_flag(s_expand_img, LV_OBJ_FLAG_CLICKABLE);

    const app_ui_theme_t *th = app_ui_theme_get(s_dark);
    s_expand_ring = lv_obj_create(s_scr);
    lv_obj_set_size(s_expand_ring, 249, 249);
    lv_obj_set_pos(s_expand_ring, 108, 80);
    lv_obj_set_style_radius(s_expand_ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_expand_ring, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_expand_ring, 3, 0);
    lv_obj_set_style_border_color(s_expand_ring, th->accent, 0);
    lv_obj_set_style_border_opa(s_expand_ring, 220, 0);
    lv_obj_set_style_shadow_width(s_expand_ring, 0, 0);
    lv_obj_clear_flag(s_expand_ring, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    anim_start_prop(s_expand_img, expand_step_cb, 0, 1024, 210,
                    lv_anim_path_ease_out, expand_ready_cb);
}

static void router_home(void)
{
    bool was_ambient = s_ambient;
    wake_from_ambient(false);
    expand_anim_clear();

    /* First BOOT single-click during Pomodoro alarm silences ringing right away */
    if (app_ui_focus_is_alarming()) {
        app_ui_focus_silence_alarm();
        bsp_haptic_play_async(HAP_TAP);
        s_last_activity_ms = lv_tick_get();
        ESP_LOGI(TAG, "BOOT single-click -> silence Pomodoro alarm");
        return;
    }

    /* If System Liquid Aura (AI overlay or offline demo) is active, BOOT 1x cleanly
     * dismisses it with Phase 5 edge contraction without touching the live page! */
    if (app_ui_aura_is_active() || s_ai_overlay_active) {
        ai_overlay_stop();
        ESP_LOGI(TAG, "BOOT single-click -> dismiss System Liquid Aura");
        return;
    }

    if (s_page == APP_UI_PAGE_HOME && s_nav_depth <= 1) {
        if (!was_ambient) {
            /* Awake HOME + BOOT 1x -> System Liquid Aura 2D wavefront from 200 deg (6:40)
             * directly over the live watch face (zero page switch!) */
            bsp_wifi_time_status_t wt = {0};
            bsp_wifi_time_get_status(&wt);
            if (wt.state != BSP_WIFI_STATE_PORTAL) {
                app_ui_start_ai_overlay(true);
                ESP_LOGI(TAG, "BOOT single-click on awake HOME -> System Liquid Aura (200 deg)");
            }
        }
        return;
    }
    s_animating = false;
    s_nav_animating = false;
    router_go(APP_UI_PAGE_HOME, NULL, LV_DIR_NONE, false);
    ESP_LOGI(TAG, "Nav -> HOME (BOOT)");
}

/* ---- unified interactive gesture engine ---- */

static void gesture_cb(lv_event_t *e)
{
    if (s_nav_animating) return;
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_get_act();
    if (!indev) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);

    if (code == LV_EVENT_PRESSED) {
        s_last_touch_ms = lv_tick_get();
        if (s_ambient) {
            wake_from_ambient(true);
            return;
        }
        s_last_activity_ms = lv_tick_get();
        s_g_pressed = true;
        s_g_dragged = false;
        s_g_long_fired = false;
        s_g_hold_pre_fired = false;
        s_g_detent_fired = false;
        s_g_sx = p.x;
        s_g_sy = p.y;
        s_g_st_ms = lv_tick_get();
        s_g_home_axis = 0;
        s_g_back_locked = false;
        s_g_back_rejected = false;
        s_g_back_dir = 0;
        s_g_quick_arc_used = false;

        lv_obj_t *tgt = lv_event_get_target(e);
        s_g_on_blank = (tgt == s_page_cont || tgt == s_home_cont);
        bool on_interactive_toy = s_page == APP_UI_PAGE_STUB &&
            ((p.x >= 48 && strcmp(s_stub_param, "棘轮") == 0) ||
             (p.x >= APP_UI_DICE_BACK_WIDTH && strcmp(s_stub_param, "骰子") == 0));
        s_g_on_slider = on_interactive_toy ||
                        (tgt != NULL && (lv_obj_check_type(tgt, &lv_slider_class) ||
                                         lv_obj_check_type(tgt, &lv_arc_class)));
        return;
    }

    if (s_aod_wake_swallow) {
        if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
            s_aod_wake_swallow = false;
        }
        return;
    }

    if (code == LV_EVENT_PRESSING) {
        if (!s_g_pressed || s_g_long_fired) return;
        s_last_activity_ms = lv_tick_get();
        int dx = p.x - s_g_sx;
        int dy = p.y - s_g_sy;
        int adx = dx < 0 ? -dx : dx;
        int ady = dy < 0 ? -dy : dy;
        int dist = adx > ady ? adx : ady;

        if (dist > BACK_LOCK_PX) s_g_dragged = true;
        if (s_g_on_slider) return;

        /* 1. HOME live 1:1 follow-finger drag + threshold detent haptic */
        if (s_page == APP_UI_PAGE_HOME && s_home_cont) {
            if (s_g_home_axis == 0 && dist > 10) {
                hold_ring_clear();
                if (s_ai_overlay_active || app_ui_aura_is_active()) {
                    ai_overlay_stop_now();
                }
                s_g_home_axis = (adx >= ady) ? 1 : 2;
            }
            if (s_g_home_axis != 0) {
                int primary = (s_g_home_axis == 1) ? dx : dy;
                int ap = primary < 0 ? -primary : primary;
                int shift = (primary * 42) / 100;
                if (shift > 64) shift = 64;
                if (shift < -64) shift = -64;
                lv_anim_del(s_home_cont, anim_set_x_cb);
                lv_anim_del(s_home_cont, anim_set_y_cb);
                lv_obj_set_pos(s_home_cont,
                               s_g_home_axis == 1 ? (lv_coord_t)shift : 0,
                               s_g_home_axis == 2 ? (lv_coord_t)shift : 0);

                if (!s_g_detent_fired && ap >= HOME_SWIPE_COMMIT) {
                    s_g_detent_fired = true;
                    bsp_haptic_play_async(HAP_SELECTION);
                    bsp_audio_play_tick_async();
                } else if (s_g_detent_fired && ap < HOME_SWIPE_COMMIT - 18) {
                    s_g_detent_fired = false;
                }
                return;
            }
            /* Still stationary: check 600ms long-press for face edit (Apple Watch Force-Touch ramp) */
            uint32_t dt = lv_tick_get() - s_g_st_ms;
            if (dist < TAP_MAX_DIST_PX && dt >= 80) {
                hold_ring_update(dt);
                if (!s_g_hold_pre_fired && dt >= (LONG_PRESS_MS / 2)) {
                    s_g_hold_pre_fired = true;
                    bsp_haptic_play_async(HAP_SELECTION);
                    bsp_audio_play_tick_async();
                }
            }
            if (dt >= LONG_PRESS_MS && dist < TAP_MAX_DIST_PX) {
                s_g_long_fired = true;
                bsp_haptic_play_async(HAP_CONFIRM);
                bsp_audio_play_press_async();
                app_ui_nav_go(APP_UI_PAGE_EDIT, NULL);
                hold_ring_clear();
            }
            return;
        }

        if (s_page == APP_UI_PAGE_QUICK && app_ui_pages_quick_arc_active()) {
            s_g_quick_arc_used = true;
            return;
        }
        /* 2. Sub-page effortless full-screen right-swipe back (skipped while dragging QUICK arc) */
        if (s_page != APP_UI_PAGE_DIAG && s_page != APP_UI_PAGE_EDIT &&
            s_page != APP_UI_PAGE_AI && s_page != APP_UI_PAGE_WALLET &&
            !(s_page == APP_UI_PAGE_QUICK && (s_nav_depth <= 2 || s_g_quick_arc_used)) &&
            !s_animating) {
            if (!s_g_back_locked && !s_g_back_rejected && dist > BACK_LOCK_PX) {
                if (dx > 0 && adx * 10 > ady * 14) {
                    /* Right swipe from anywhere on screen! Reveal HOME behind it. */
                    s_g_back_locked = true;
                    s_g_back_dir = 1;
                    if (s_nav_depth <= 2) home_set_visible(true);
                } else if (s_g_sx >= 416 && dx < 0 && adx * 10 > ady * 14) {
                    s_g_back_locked = true;
                    s_g_back_dir = -1;
                    if (s_nav_depth <= 2) home_set_visible(true);
                } else {
                    s_g_back_rejected = true;
                }
            }
            if (s_g_back_locked && s_page_cont) {
                int amount = dx * s_g_back_dir;
                if (amount < 0) amount = 0;
                if (amount > 466) amount = 466;
                lv_obj_set_x(s_page_cont, (lv_coord_t)(s_g_back_dir * amount));

                if (!s_g_detent_fired && amount >= BACK_COMMIT_PX) {
                    s_g_detent_fired = true;
                    bsp_haptic_play_async(HAP_SELECTION);
                    bsp_audio_play_tick_async();
                } else if (s_g_detent_fired && amount < BACK_COMMIT_PX - 18) {
                    s_g_detent_fired = false;
                }
                return;
            }
        }

        /* 3. Modal overlay live pull-down drag & QUICK bottom-1/3 (y>=312) pull-up dismiss */
        if (s_page == APP_UI_PAGE_QUICK && s_nav_depth == 2 && s_page_cont &&
            s_g_sy >= 312 && !s_g_quick_arc_used && !app_ui_pages_quick_arc_active() &&
            dy < -14 && ady * 10 > adx * 14) {
            home_set_visible(true);
            lv_anim_del(s_page_cont, anim_set_y_cb);
            int lift = dy < -280 ? -280 : dy;
            lv_obj_set_y(s_page_cont, (lv_coord_t)lift);
            return;
        }
        if (s_page == APP_UI_PAGE_AI &&
            s_page_cont && dy > 16 && ady * 10 > adx * 14) {
            if (s_nav_depth <= 2) home_set_visible(true);
            lv_anim_del(s_page_cont, anim_set_y_cb);
            int drop = dy > 260 ? 260 : dy;
            lv_obj_set_y(s_page_cont, (lv_coord_t)drop);
        }
        return;
    }

    if (code == LV_EVENT_PRESS_LOST) {
        hold_ring_clear();
        s_g_pressed = false;
        if (s_page == APP_UI_PAGE_HOME && s_g_home_axis != 0) {
            s_g_home_axis = 0;
            home_set_visible(true);
        } else if (s_g_back_locked) {
            int8_t dir = s_g_back_dir;
            s_g_back_locked = false;
            settle_back_anim(dir, false);
        } else if ((s_page == APP_UI_PAGE_QUICK || s_page == APP_UI_PAGE_AI) &&
                   s_page_cont && lv_obj_get_y(s_page_cont) != 0) {
            lv_anim_del(s_page_cont, anim_set_y_cb);
            anim_start_prop(s_page_cont, anim_set_y_cb, lv_obj_get_y(s_page_cont), 0, 150,
                            lv_anim_path_ease_out, snap_back_y_ready_cb);
        }
        return;
    }
    if (code != LV_EVENT_RELEASED) return;

    hold_ring_clear();
    if (!s_g_pressed) return;
    s_g_pressed = false;
    s_last_activity_ms = lv_tick_get();
    if (s_g_long_fired) return;

    int dx = p.x - s_g_sx;
    int dy = p.y - s_g_sy;
    uint32_t dt = lv_tick_get() - s_g_st_ms;
    int adx = dx < 0 ? -dx : dx;
    int ady = dy < 0 ? -dy : dy;
    int dist = adx > ady ? adx : ady;

    /* LVGL dispatches CLICKED after RELEASED, even for a cancelled drag.
     * Sliders own the entire gesture, including motion past either end. */
    if (s_g_on_slider) return;
    if (s_g_dragged || dist > BACK_LOCK_PX) lv_indev_reset(indev, NULL);

    /* Commit or spring-back for interactive right-swipe back */
    if (s_g_back_locked) {
        int8_t dir = s_g_back_dir;
        s_g_back_locked = false;
        bool commit = (dx * dir >= BACK_COMMIT_PX) && (adx * 100 > ady * 125);
        settle_back_anim(dir, commit);
        return;
    }

    /* Commit or spring-back for HOME 4-way drag */
    if (s_page == APP_UI_PAGE_HOME) {
        int8_t axis = s_g_home_axis;
        s_g_home_axis = 0;
        if (axis == 0) return;

        app_ui_page_t target = APP_UI_PAGE_HOME;
        lv_dir_t from = LV_DIR_NONE;
        if (axis == 1 && adx >= HOME_SWIPE_COMMIT) {
            if (dx > 0) { target = APP_UI_PAGE_WALLET; from = LV_DIR_BOTTOM; }
            else        { target = APP_UI_PAGE_FOCUS;  from = LV_DIR_RIGHT;  }
        } else if (axis == 2 && ady >= HOME_SWIPE_COMMIT) {
            if (dy > 0) { target = APP_UI_PAGE_QUICK;    from = LV_DIR_TOP;    }
            else        { target = APP_UI_PAGE_LAUNCHER; from = LV_DIR_BOTTOM; }
        }

        if (target != APP_UI_PAGE_HOME) {
            if (!s_g_detent_fired) bsp_haptic_play_async(HAP_SELECTION);
            router_go(target, NULL, from, true);
        } else {
            /* Spring HOME smoothly back to center */
            if (s_home_cont) {
                lv_anim_del(s_home_cont, anim_set_x_cb);
                lv_anim_del(s_home_cont, anim_set_y_cb);
                anim_start_prop(s_home_cont, anim_set_x_cb, lv_obj_get_x(s_home_cont), 0, 160, lv_anim_path_ease_out, NULL);
                anim_start_prop(s_home_cont, anim_set_y_cb, lv_obj_get_y(s_home_cont), 0, 160, lv_anim_path_ease_out, NULL);
            }
        }
        return;
    }

    /* Modal overlay tap on dark scrim above sheet -> close; EDIT tap -> apply immediately */
    if (!s_g_dragged && dist < TAP_MAX_DIST_PX) {
        if (s_page == APP_UI_PAGE_EDIT && dt < 500U) {
            app_ui_pages_edit_apply();
            return;
        }
        if (dt < TAP_MAX_MS && s_g_on_blank && s_page == APP_UI_PAGE_AI) {
            close_overlay_anim();
        }
        return;
    }

    /* Reverse the opening swipe even when starting on a button (direction-conserved). */
    if (s_nav_depth == 2 && s_nav_stack[0] == APP_UI_PAGE_HOME) {
        if (s_page == APP_UI_PAGE_QUICK) {
            if (s_g_sy >= 312 && !s_g_quick_arc_used && !app_ui_pages_quick_arc_active() &&
                dy <= -55 && ady * 10 > adx * 14) {
                bsp_haptic_play_async(HAP_SELECTION);
                settle_vertical_close(-1);
                return;
            }
            if (s_page_cont && lv_obj_get_y(s_page_cont) != 0) {
                lv_anim_del(s_page_cont, anim_set_y_cb);
                anim_start_prop(s_page_cont, anim_set_y_cb, lv_obj_get_y(s_page_cont), 0, 150,
                                lv_anim_path_ease_out, snap_back_y_ready_cb);
            }
        }
        if (s_page == APP_UI_PAGE_LAUNCHER && dy >= 60 && ady * 10 > adx * 14) {
            bsp_haptic_play_async(HAP_SELECTION);
            settle_vertical_close(1);
            return;
        }
    }

    /* Horizontal swipes browse faces. Pull down to leave without applying. */
    if (s_page == APP_UI_PAGE_EDIT && dy >= 64 && ady * 10 >= adx * 14) {
        bsp_haptic_play_async(HAP_SELECTION);
        app_ui_nav_back();
        return;
    }
    if (s_page == APP_UI_PAGE_EDIT && dist >= 64 && adx * 10 >= ady * 14) {
        bsp_haptic_play_async(HAP_SELECTION);
        bsp_audio_play_tick_async();
        app_ui_pages_edit_swipe(dx < 0);
        return;
    }

    /* AI modal overlay: swipe down closes (or snaps back if short).
     * WALLET owns its own full-screen vertical-stack / horizontal-back gesture layer. */
    if (s_page == APP_UI_PAGE_AI) {
        if (dy >= 65 && ady * 100 > adx * 125) {
            close_overlay_anim();
            return;
        }
        if (s_page_cont && lv_obj_get_y(s_page_cont) != 0) {
            lv_anim_del(s_page_cont, anim_set_y_cb);
            anim_start_prop(s_page_cont, anim_set_y_cb, lv_obj_get_y(s_page_cont), 0, 160,
                            lv_anim_path_ease_out, snap_back_y_ready_cb);
        }
    }
}

/* ---- real hardware sensor & button event engine (IMU + P5 + P7) ---- */

static void poll_hardware_events(void)
{
    if (s_page == APP_UI_PAGE_DIAG) return;
    uint32_t now = lv_tick_get();

    /* Track global capacitive touch activity (including custom toy hit layers)
     * so front-screen taps (e.g. woodfish, dice, buttons) never trip back double-tap. */
    bsp_touch_state_t ts = {0};
    if (bsp_touch_is_ready()) {
        bsp_touch_get_state(&ts);
        if (ts.pressed || ts.total_samples != s_last_touch_samples) {
            s_last_touch_samples = ts.total_samples;
            s_last_touch_ms = now;
        }
        /* Manual screen touch outside the floating AI pill hands control back to the user */
        if (ts.pressed && !s_touch_prev_pressed &&
            s_ai_overlay_active && !app_ui_aura_is_demo() &&
            (uint32_t)(now - s_ai_overlay_t0_ms) >= 600U &&
            !app_ui_aura_point_in_pill((int16_t)ts.x, (int16_t)ts.y)) {
            ESP_LOGI(TAG, "Manual touch at (%u,%u) outside AI pill -> dismiss Aura",
                     (unsigned)ts.x, (unsigned)ts.y);
            ai_overlay_stop();
        }
        s_touch_prev_pressed = ts.pressed;
    }

    /* 1. IMU: raise-to-wake AOD, back double-tap -> AI, face-down flip Pomodoro */
    if (bsp_imu_is_ready()) {
        bsp_imu_data_t imu = {0};
        bsp_imu_get_data(&imu);
        if (imu.ready && !imu.calibrating) {
            /* Sync initial double-tap counter on first valid sample */
            if (!s_double_tap_inited) {
                s_last_double_tap_seq = imu.double_tap_seq;
                s_double_tap_inited = true;
            } else if (imu.double_tap_seq != s_last_double_tap_seq) {
                s_last_double_tap_seq = imu.double_tap_seq;
                bool recent_front_touch = ts.pressed || ((uint32_t)(now - s_last_touch_ms) < 650U);
                if (!recent_front_touch && !imu.shaking && !imu.face_down && !s_nav_animating) {
                    bsp_wifi_time_status_t wt = {0};
                    bsp_wifi_time_get_status(&wt);
                    if (wt.state != BSP_WIFI_STATE_PORTAL) {
                        if (s_ai_overlay_active) {
                            s_last_activity_ms = now;
                            s_ai_idle_since_ms = 0;
                            bsp_haptic_play_async(HAP_SELECTION);
                            app_ui_aura_pulse_ripple();
                            if (s_ai_enter_pending) {
                                s_ai_enter_pending = false;
                                bsp_ai_enter();
                            } else {
                                bsp_ai_toggle_listen();
                            }
                            ESP_LOGI(TAG, "Back double-tap -> toggle AI listen / barge-in");
                        } else if (app_ui_aura_is_demo()) {
                            app_ui_aura_dismiss();
                        } else {
                            /* Stay right on the current live page — launch System Liquid Aura! */
                            app_ui_start_ai_overlay(false);
                            ESP_LOGI(TAG, "Back double-tap -> System Liquid Aura (center 2D wavefront)");
                        }
                    }
                }
            }

            /* Raise-to-wake from AMOLED AOD */
            if (s_ambient && imu.az > 0.65f &&
                (fabsf(imu.gx) + fabsf(imu.gy)) > 42.0f) {
                wake_from_ambient(false);
            }

            // 骰盅朝下时仍允许后台计时，避免翻转操作暂停番茄钟。
            bool dice = s_page == APP_UI_PAGE_STUB && strcmp(s_stub_param, "骰子") == 0;
            if (dice && imu.shaking) s_last_activity_ms = now;

            /* Face-down flip toggles Pomodoro (400ms stable + 1.5s cooldown) */
            if (imu.face_down) {
                if (s_flip_down_ticks < 20) s_flip_down_ticks++;
                if (s_flip_down_ticks >= 4 && !s_flip_latched &&
                    (int32_t)(now - s_flip_cooldown_ms) >= 0) {
                    s_flip_latched = true;
                    s_flip_cooldown_ms = now + 1500;
                    if (!dice && (s_page == APP_UI_PAGE_FOCUS || app_ui_focus_is_running() ||
                                  app_ui_focus_is_alarming())) {
                        s_last_activity_ms = now;
                        app_ui_focus_toggle_from_flip();
                        ESP_LOGI(TAG, "IMU face-down flip -> toggle Pomodoro");
                    }
                }
            } else {
                s_flip_down_ticks = 0;
                s_flip_latched = false;
            }

        }
    }

    /* 2. IO Expander: P7 magnetic charging dock detection (no P5 side button on board) */
    if (bsp_ioexp_is_ready()) {
        bsp_ioexp_status_t io = {0};
        if (bsp_ioexp_read_status(&io) == ESP_OK && io.ready) {
            /* P7 CHRG# magnetic charging dock detection */
            if (io.mag_charging) {
                s_mag_off_ticks = 0;
                if (s_mag_on_ticks < 10) s_mag_on_ticks++;
                if (s_mag_on_ticks >= 2 && !s_mag_docked && !s_animating && !s_nav_animating) {
                    s_mag_docked = true;
                    wake_from_ambient(false);
                    /* Skip heavy LRA boost thump if already sitting on the dock at boot
                     * or while VBAT is low (<3.6V on TP4054 without power-path isolation). */
                    bsp_battery_info_t bat = {0};
                    bool low_vbat = (bsp_power_read_battery(&bat) == ESP_OK &&
                                     bat.voltage_mv >= 1500 && bat.voltage_mv < 3600);
                    if (now >= 3000 && !low_vbat) {
                        bsp_haptic_play_async(HAP_IMPACT);
                    }
                    bsp_wifi_time_status_t wt = {0};
                    bsp_wifi_time_get_status(&wt);
                    if (s_page != APP_UI_PAGE_AI && s_page != APP_UI_PAGE_WALLET &&
                        s_page != APP_UI_PAGE_DOCK && !s_ai_overlay_active &&
                        !app_ui_aura_is_active() && !app_ui_focus_is_alarming() &&
                        wt.state != BSP_WIFI_STATE_PORTAL) {
                        router_go(APP_UI_PAGE_DOCK, NULL, LV_DIR_NONE, true);
                    }
                    ESP_LOGI(TAG, "P7 CHRG# low -> Magnetic Dock mode");
                }
            } else {
                s_mag_on_ticks = 0;
                if (s_mag_off_ticks < 10) s_mag_off_ticks++;
                if (s_mag_off_ticks >= 3 && s_mag_docked) {
                    s_mag_docked = false;
                    ESP_LOGI(TAG, "P7 CHRG# released -> exiting Magnetic Dock mode");
                    if (s_page == APP_UI_PAGE_DOCK && !s_ai_overlay_active && !app_ui_aura_is_active()) {
                        s_animating = false;
                        s_nav_animating = false;
                        router_go(APP_UI_PAGE_HOME, NULL, LV_DIR_NONE, false);
                    }
                }
            }
        }
    }
}

/* ---- Core 0 (AI MCP) -> Core 1 (LVGL) thread-safe live automation queue ---- */
typedef enum {
    UI_AI_ACT_NONE = 0,
    UI_AI_ACT_NAVIGATE,
    UI_AI_ACT_GO_BACK,
    UI_AI_ACT_BRIGHTNESS,
    UI_AI_ACT_VOLUME,
    UI_AI_ACT_THEME,
    UI_AI_ACT_WATCHFACE,
    UI_AI_ACT_HAPTIC_PRESET,
    UI_AI_ACT_NFC_CARD,
    UI_AI_ACT_FOCUS_START,
    UI_AI_ACT_FOCUS_REST,
    UI_AI_ACT_FOCUS_PAUSE,
    UI_AI_ACT_FOCUS_STOP,
    UI_AI_ACT_ROLL_DICE,
    UI_AI_ACT_KNOCK_WOODFISH,
    UI_AI_ACT_SPIN_RATCHET,
    UI_AI_ACT_PET_COMPANION,
} ui_ai_act_type_t;

typedef struct {
    ui_ai_act_type_t type;
    int value;
    char param[24];
} ui_ai_act_t;

static QueueHandle_t s_ai_act_q = NULL;

static void post_ai_act(ui_ai_act_type_t type, int value, const char *param)
{
    if (!s_ai_act_q) return;
    ui_ai_act_t act = {0};
    act.type = type;
    act.value = value;
    if (param && param[0]) {
        snprintf(act.param, sizeof(act.param), "%s", param);
    }
    xQueueSend(s_ai_act_q, &act, 0);
}

static bool ai_hook_get_dark(void) { return s_dark; }
static bool ai_hook_get_focus(int *rem, bool *rest, bool *paused)
{
    return app_ui_focus_get_live(rem, rest, paused);
}
static const char *ai_hook_get_page(void)       { return s_cur_page_key; }
static const char *ai_hook_get_watchface(void)  { return app_ui_pages_get_face_name(); }
static unsigned ai_hook_get_woodfish_cnt(void)  { return app_ui_pages_woodfish_get_count(); }

static void ai_hook_navigate(const char *key)   { post_ai_act(UI_AI_ACT_NAVIGATE, 0, key); }
static void ai_hook_go_back(bool to_home)       { post_ai_act(UI_AI_ACT_GO_BACK, to_home ? 1 : 0, NULL); }
static void ai_hook_set_brightness(uint8_t pct) { post_ai_act(UI_AI_ACT_BRIGHTNESS, (int)pct, NULL); }
static void ai_hook_set_volume(uint8_t pct)     { post_ai_act(UI_AI_ACT_VOLUME, (int)pct, NULL); }
static void ai_hook_set_theme(bool dark)        { post_ai_act(UI_AI_ACT_THEME, dark ? 1 : 0, NULL); }
static void ai_hook_set_watchface(int idx)      { post_ai_act(UI_AI_ACT_WATCHFACE, idx, NULL); }
static void ai_hook_set_haptic(int idx)         { post_ai_act(UI_AI_ACT_HAPTIC_PRESET, idx, NULL); }
static void ai_hook_nfc_card(int card_idx)      { post_ai_act(UI_AI_ACT_NFC_CARD, card_idx, NULL); }
static void ai_hook_focus_start(int mins)       { post_ai_act(UI_AI_ACT_FOCUS_START, mins, NULL); }
static void ai_hook_focus_rest(int mins)        { post_ai_act(UI_AI_ACT_FOCUS_REST, mins, NULL); }
static void ai_hook_focus_pause(bool pause)     { post_ai_act(UI_AI_ACT_FOCUS_PAUSE, pause ? 1 : 0, NULL); }
static void ai_hook_focus_stop(void)            { post_ai_act(UI_AI_ACT_FOCUS_STOP, 0, NULL); }
static void ai_hook_roll_dice(void)             { post_ai_act(UI_AI_ACT_ROLL_DICE, 0, NULL); }
static void ai_hook_knock_woodfish(int count)   { post_ai_act(UI_AI_ACT_KNOCK_WOODFISH, count, NULL); }
static void ai_hook_spin_ratchet(int mode)      { post_ai_act(UI_AI_ACT_SPIN_RATCHET, mode, NULL); }
static void ai_hook_pet_companion(void)         { post_ai_act(UI_AI_ACT_PET_COMPANION, 0, NULL); }

static void ai_jump_to(app_ui_page_t page, const char *param)
{
    expand_anim_clear();
    lv_dir_t from = (page == APP_UI_PAGE_HOME || page == APP_UI_PAGE_WALLET ||
                     page == APP_UI_PAGE_EDIT || page == APP_UI_PAGE_DOCK)
                    ? LV_DIR_NONE : LV_DIR_RIGHT;
    if (page == APP_UI_PAGE_QUICK) from = LV_DIR_TOP;
    else if (page == APP_UI_PAGE_LAUNCHER) from = LV_DIR_BOTTOM;
    router_go_ex(page, param, from, true, true);
}

static bool ai_resolve_page_key(const char *key, app_ui_page_t *out_page, const char **out_param)
{
    if (!key || !key[0]) return false;
    *out_param = NULL;
    if (strcmp(key, "home") == 0)     { *out_page = APP_UI_PAGE_HOME; return true; }
    if (strcmp(key, "quick") == 0)    { *out_page = APP_UI_PAGE_QUICK; return true; }
    if (strcmp(key, "launcher") == 0) { *out_page = APP_UI_PAGE_LAUNCHER; return true; }
    if (strcmp(key, "wallet") == 0)   { *out_page = APP_UI_PAGE_WALLET; return true; }
    if (strcmp(key, "focus") == 0)    { *out_page = APP_UI_PAGE_FOCUS; return true; }
    if (strcmp(key, "edit") == 0)     { *out_page = APP_UI_PAGE_EDIT; return true; }
    if (strcmp(key, "settings") == 0) { *out_page = APP_UI_PAGE_SETTINGS; return true; }
    if (strcmp(key, "wifi") == 0)     { *out_page = APP_UI_PAGE_WIFI; return true; }
    if (strcmp(key, "glance") == 0)   { *out_page = APP_UI_PAGE_GLANCE; return true; }
    if (strcmp(key, "dock") == 0)     { *out_page = APP_UI_PAGE_DOCK; return true; }
    if (strcmp(key, "diag") == 0)     { *out_page = APP_UI_PAGE_DIAG; return true; }
    if (strcmp(key, "dice") == 0)     { *out_page = APP_UI_PAGE_STUB; *out_param = "骰子"; return true; }
    if (strcmp(key, "woodfish") == 0) { *out_page = APP_UI_PAGE_STUB; *out_param = "木鱼"; return true; }
    if (strcmp(key, "ratchet") == 0)  { *out_page = APP_UI_PAGE_STUB; *out_param = "棘轮"; return true; }
    if (strcmp(key, "pet") == 0)      { *out_page = APP_UI_PAGE_STUB; *out_param = "电子宠物"; return true; }
    if (strcmp(key, "haptic") == 0)   { *out_page = APP_UI_PAGE_STUB; *out_param = "触觉反馈"; return true; }
    if (strcmp(key, "about") == 0)    { *out_page = APP_UI_PAGE_STUB; *out_param = "关于设备"; return true; }
    return false;
}

static void drain_ai_actions(void)
{
    if (!s_ai_act_q) return;
    ui_ai_act_t act;
    while (xQueueReceive(s_ai_act_q, &act, 0) == pdTRUE) {
        s_last_activity_ms = lv_tick_get();
        s_ai_idle_since_ms = 0;
        wake_from_ambient(false);
        switch (act.type) {
        case UI_AI_ACT_NAVIGATE: {
            app_ui_page_t target = APP_UI_PAGE_HOME;
            const char *param = NULL;
            if (ai_resolve_page_key(act.param, &target, &param)) {
                ai_jump_to(target, param);
            }
            break;
        }
        case UI_AI_ACT_GO_BACK:
            if (act.value != 0) {
                ai_jump_to(APP_UI_PAGE_HOME, NULL);
            } else {
                router_pop_now_ex(false, true);
            }
            break;
        case UI_AI_ACT_BRIGHTNESS:
            ai_jump_to(APP_UI_PAGE_QUICK, NULL);
            app_ui_pages_quick_animate_brightness(act.value);
            break;
        case UI_AI_ACT_VOLUME:
            ai_jump_to(APP_UI_PAGE_QUICK, NULL);
            app_ui_pages_quick_animate_volume(act.value);
            break;
        case UI_AI_ACT_THEME:
            app_ui_set_dark(act.value != 0);
            if (app_ui_aura_is_active()) {
                app_ui_aura_invalidate_bg();
                app_ui_aura_on_ai_action();
            }
            break;
        case UI_AI_ACT_WATCHFACE:
            app_ui_pages_set_face(act.value);
            ai_jump_to(APP_UI_PAGE_HOME, NULL);
            if (app_ui_aura_is_active()) {
                app_ui_aura_invalidate_bg();
                app_ui_aura_on_ai_action();
            }
            break;
        case UI_AI_ACT_HAPTIC_PRESET:
            ai_jump_to(APP_UI_PAGE_STUB, "触觉反馈");
            app_ui_pages_haptic_set_preset(act.value);
            break;
        case UI_AI_ACT_NFC_CARD:
            app_ui_wallet_select_card(act.value);
            ai_jump_to(APP_UI_PAGE_WALLET, NULL);
            break;
        case UI_AI_ACT_FOCUS_START:
            ai_jump_to(APP_UI_PAGE_FOCUS, NULL);
            app_ui_focus_start_minutes(act.value);
            break;
        case UI_AI_ACT_FOCUS_REST:
            ai_jump_to(APP_UI_PAGE_FOCUS, NULL);
            app_ui_focus_start_rest(act.value);
            break;
        case UI_AI_ACT_FOCUS_PAUSE:
            ai_jump_to(APP_UI_PAGE_FOCUS, NULL);
            if (act.value) app_ui_focus_pause();
            else           app_ui_focus_resume();
            break;
        case UI_AI_ACT_FOCUS_STOP:
            ai_jump_to(APP_UI_PAGE_FOCUS, NULL);
            app_ui_focus_stop();
            break;
        case UI_AI_ACT_ROLL_DICE:
            ai_jump_to(APP_UI_PAGE_STUB, "骰子");
            app_ui_pages_dice_roll_now();
            break;
        case UI_AI_ACT_KNOCK_WOODFISH:
            ai_jump_to(APP_UI_PAGE_STUB, "木鱼");
            app_ui_pages_woodfish_knock(act.value);
            break;
        case UI_AI_ACT_SPIN_RATCHET:
            ai_jump_to(APP_UI_PAGE_STUB, "棘轮");
            app_ui_pages_ratchet_spin(act.value, 1);
            break;
        case UI_AI_ACT_PET_COMPANION:
            ai_jump_to(APP_UI_PAGE_STUB, "电子宠物");
            app_ui_pages_pet_stroke();
            break;
        default:
            break;
        }
    }
}

/* ---- 100ms tick: BOOT flag, hardware sensors, smooth brightness, AOD, auto-home ---- */

static void tick_cb(lv_timer_t *t)
{
    (void)t;
    if (s_home_requested) {
        s_home_requested = false;
        router_home();
        return;
    }
    app_ui_focus_tick();
    drain_ai_actions();
    if (s_wallet_requested) {
        s_wallet_requested = false;
        s_last_activity_ms = lv_tick_get();
        wake_from_ambient(false);
        ai_overlay_stop_now();
        if (s_page == APP_UI_PAGE_WALLET) {
            app_ui_pages_wallet_quick_switch();
        } else if (s_page != APP_UI_PAGE_DIAG) {
            bsp_wifi_time_status_t wt = {0};
            bsp_wifi_time_get_status(&wt);
            if (wt.state != BSP_WIFI_STATE_PORTAL) {
                /* Cancel any in-flight transition so BOOT double-click never silently drops */
                s_animating = false;
                s_nav_animating = false;
                router_go(APP_UI_PAGE_WALLET, NULL, LV_DIR_NONE, true);
            }
        }
        return;
    }

    poll_hardware_events();

    /* Smooth brightness ramp (~150-200ms) */
    if (s_cur_brightness != s_target_brightness) {
        int diff = s_target_brightness - s_cur_brightness;
        int step = (diff > 0) ? ((diff + 2) / 3) : ((diff - 2) / 3);
        if (step == 0) step = (diff > 0) ? 1 : -1;
        s_cur_brightness += step;
        bsp_display_set_brightness((uint8_t)s_cur_brightness);
    }

    /* Living device idle state machine */
    uint32_t now = lv_tick_get();
    ai_overlay_sync_pill();
    bool ai_demo = app_ui_aura_is_demo();
    bsp_ai_status_t ast = {0};
    if (!ai_demo && (s_ai_overlay_active || s_page == APP_UI_PAGE_AI)) {
        bsp_ai_get_status(&ast);
    }
    if (ast.listening_timed_out && !s_ai_enter_pending) {
        ESP_LOGI(TAG, "AI listening timeout: 6s silence");
        if (s_ai_overlay_active) ai_overlay_stop();
        else app_ui_nav_back();
        s_last_activity_ms = now;
    } else if (s_ai_overlay_active && !ai_demo) {
        bool keep_awake = s_ai_enter_pending || bsp_ai_is_active() ||
                          ast.state == BSP_AI_STATE_ACTIVATING;
        if (keep_awake) {
            s_last_activity_ms = now;
            s_ai_idle_since_ms = 0;
        } else {
            /* Auto-dismiss idle overlay (after server goodbye or error) so AMOLED can enter AOD & restore SFX */
            if (s_ai_idle_since_ms == 0) {
                s_ai_idle_since_ms = now;
            } else if ((uint32_t)(now - s_ai_idle_since_ms) >= 10000U) {
                ESP_LOGI(TAG, "AI overlay idle timeout (state=%d) -> auto dismiss", (int)ast.state);
                ai_overlay_stop();
            }
        }
    } else if ((s_page == APP_UI_PAGE_AI && bsp_ai_is_active()) || ai_demo) {
        s_last_activity_ms = now;
    }
    if (app_ui_focus_is_alarming()) {
        s_last_activity_ms = now;
    }
    uint32_t idle = now - s_last_activity_ms;
    if (s_page == APP_UI_PAGE_HOME && !s_ambient && !app_ui_aura_is_active() && idle >= AOD_IDLE_MS) {
        enter_ambient();
    } else if (s_page == APP_UI_PAGE_FOCUS && !s_ambient &&
               app_ui_focus_is_running() && !app_ui_focus_is_alarming() &&
               !app_ui_aura_is_active() && idle >= FOCUS_AUTO_AOD_IDLE_MS) {
        /* Smoothly settle an actively running Pomodoro into Home AOD with outer bezel progress ring */
        router_go(APP_UI_PAGE_HOME, NULL, LV_DIR_NONE, false);
        enter_ambient();
        ESP_LOGI(TAG, "Pomodoro running 20s idle -> settle into Home AOD progress ring");
    } else if (s_page != APP_UI_PAGE_HOME && s_page != APP_UI_PAGE_DIAG &&
               s_page != APP_UI_PAGE_DOCK && idle >= AUTO_HOME_IDLE_MS &&
               !app_ui_focus_is_alarming() &&
               !app_ui_aura_is_active() &&
               !(s_page == APP_UI_PAGE_AI && bsp_ai_is_active())) {
        bsp_wifi_time_status_t wt = {0};
        bsp_wifi_time_get_status(&wt);
        if (wt.state != BSP_WIFI_STATE_PORTAL) {
            router_go(APP_UI_PAGE_HOME, NULL, LV_DIR_NONE, false);
            if (app_ui_focus_is_running()) {
                enter_ambient();
                ESP_LOGI(TAG, "Sub-page 60s idle while Pomodoro running -> settle into Home AOD");
            }
        }
    }

    /* Keep HOME watch face ticked even when dimmed behind overlays/sub-pages */
    if (s_home_cont && s_page != APP_UI_PAGE_DIAG) {
        app_ui_pages_tick(APP_UI_PAGE_HOME);
    }
    if (app_ui_focus_consume_just_finished()) {
        s_last_activity_ms = now;
        wake_from_ambient(false);
        if (s_page != APP_UI_PAGE_FOCUS && s_page != APP_UI_PAGE_DIAG) {
            bsp_wifi_time_status_t wt = {0};
            bsp_wifi_time_get_status(&wt);
            if (wt.state != BSP_WIFI_STATE_PORTAL) {
                s_animating = false;
                s_nav_animating = false;
                router_go(APP_UI_PAGE_FOCUS, NULL, LV_DIR_NONE, true);
            }
        }
        ESP_LOGI(TAG, "Pomodoro finished -> wake & popup Focus Done screen");
    }
    if (s_page != APP_UI_PAGE_HOME && s_page != APP_UI_PAGE_DIAG) {
        app_ui_pages_tick(s_page);
    }
}

void app_ui_create(void)
{
    setenv("TZ", "CST-8", 1);
    tzset();

    s_user_brightness = bsp_display_get_brightness();
    if (s_user_brightness < 20) s_user_brightness = 80;
    s_cur_brightness = (int)s_user_brightness;
    s_target_brightness = (int)s_user_brightness;
    s_last_activity_ms = lv_tick_get();

    s_scr = lv_scr_act();
    lv_obj_set_style_bg_color(s_scr, app_ui_theme_get(s_dark)->bg, 0);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_scr, 0, 0);
    lv_obj_set_style_pad_all(s_scr, 0, 0);
    lv_obj_clear_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);

    s_nav_depth = 1;
    s_nav_stack[0] = APP_UI_PAGE_HOME;
    s_page = APP_UI_PAGE_HOME;
    update_cur_page_key(APP_UI_PAGE_HOME, NULL);
    build_home_container();
    app_ui_aura_init();

    /* Enable continuous IMU polling for raise-to-wake, flip Pomodoro, and shake */
    bsp_imu_set_polling(true);

    if (!s_ai_act_q) {
        s_ai_act_q = xQueueCreate(12, sizeof(ui_ai_act_t));
    }
    const bsp_ai_app_hooks_t ai_hooks = {
        .get_dark_theme = ai_hook_get_dark,
        .get_focus_state = ai_hook_get_focus,
        .get_current_page = ai_hook_get_page,
        .get_watchface_name = ai_hook_get_watchface,
        .get_woodfish_count = ai_hook_get_woodfish_cnt,
        .on_navigate = ai_hook_navigate,
        .on_go_back = ai_hook_go_back,
        .on_set_brightness = ai_hook_set_brightness,
        .on_set_volume = ai_hook_set_volume,
        .on_set_theme = ai_hook_set_theme,
        .on_set_watchface = ai_hook_set_watchface,
        .on_set_haptic_preset = ai_hook_set_haptic,
        .on_nfc_select_card = ai_hook_nfc_card,
        .on_focus_start = ai_hook_focus_start,
        .on_focus_rest = ai_hook_focus_rest,
        .on_focus_pause = ai_hook_focus_pause,
        .on_focus_stop = ai_hook_focus_stop,
        .on_roll_dice = ai_hook_roll_dice,
        .on_knock_woodfish = ai_hook_knock_woodfish,
        .on_spin_ratchet = ai_hook_spin_ratchet,
        .on_pet_companion = ai_hook_pet_companion,
    };
    bsp_ai_register_app_hooks(&ai_hooks);

    s_tick_timer = lv_timer_create(tick_cb, TICK_PERIOD_MS, NULL);
    ESP_LOGI(TAG, "app_ui Apple-grade live-underlay shell ready");
}
