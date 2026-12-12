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
 * - Living device loop: 15s idle on HOME enters minimalist AMOLED AOD (12%
 *   smooth brightness fade + quiet time-only face); 60s idle on sub-pages
 *   auto-returns to HOME (paused during active Pomodoro or Captive Portal).
 */

#include "app_ui.h"
#include "app_ui_theme.h"
#include "app_ui_pages.h"

#include "bsp_display.h"
#include "bsp_haptic.h"
#include "bsp_i2c.h"
#include "bsp_imu.h"
#include "bsp_ioexp.h"
#include "bsp_nfc.h"
#include "bsp_power.h"
#include "bsp_wifi_time.h"
#include "hw_diag_ui.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>
#include "esp_log.h"
#include "lvgl.h"

static const char *TAG = "app_ui";

/* ---- gesture thresholds ---- */
#define TAP_MAX_DIST_PX     12
#define TAP_MAX_MS          250
#define LONG_PRESS_MS       600
#define HOME_SWIPE_COMMIT   68
#define BACK_LOCK_PX        18
#define BACK_COMMIT_PX      80
#define NAV_STACK_DEPTH     8
#define TICK_PERIOD_MS      100

/* ---- living system timeouts ---- */
#define AOD_IDLE_MS         15000
#define AUTO_HOME_IDLE_MS   60000
#define AOD_BRIGHTNESS_PCT  12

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
static bool s_g_detent_fired = false;
static bool s_g_dragged = false;
static bool s_g_on_blank = false;
static bool s_g_on_slider = false;
static int8_t s_g_home_axis = 0;     /* 0=none, 1=horizontal, 2=vertical */
static int8_t s_g_back_dir = 0;      /* +1 right-swipe back, -1 right-edge left-swipe back */
static bool s_g_back_locked = false;
static bool s_g_back_rejected = false;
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
static uint32_t s_shake_cooldown_ms = 0;
static bool s_mag_docked = false;
static uint8_t s_mag_on_ticks = 0;
static uint8_t s_mag_off_ticks = 0;

static void gesture_cb(lv_event_t *e);
static void build_home_container(void);
static void router_build_subpage(app_ui_page_t page, const char *param, lv_dir_t from);
static void close_overlay_anim(void);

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
    s_target_brightness = AOD_BRIGHTNESS_PCT;
    app_ui_pages_set_ambient(true);
    ESP_LOGI(TAG, "Enter AMOLED AOD ambient mode");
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

/* ---- hold ring for long-press on HOME ---- */

static void hold_ring_clear(void)
{
    if (s_hold_ring) {
        lv_obj_del(s_hold_ring);
        s_hold_ring = NULL;
    }
}

static void hold_ring_update(uint32_t dt_ms)
{
    if (!s_scr) return;
    if (!s_hold_ring) {
        const app_ui_theme_t *th = app_ui_theme_get(s_dark);
        s_hold_ring = lv_arc_create(s_scr);
        lv_obj_set_size(s_hold_ring, 442, 442);
        lv_obj_set_pos(s_hold_ring, 12, 12);
        lv_arc_set_rotation(s_hold_ring, 270);
        lv_arc_set_bg_angles(s_hold_ring, 0, 360);
        lv_arc_set_range(s_hold_ring, 0, LONG_PRESS_MS);
        lv_obj_set_style_arc_opa(s_hold_ring, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_arc_width(s_hold_ring, 5, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(s_hold_ring, th->accent, LV_PART_INDICATOR);
        lv_obj_set_style_arc_rounded(s_hold_ring, true, LV_PART_INDICATOR);
        lv_obj_set_style_bg_opa(s_hold_ring, LV_OPA_TRANSP, LV_PART_KNOB);
        lv_obj_set_style_bg_opa(s_hold_ring, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(s_hold_ring, 0, 0);
        lv_obj_clear_flag(s_hold_ring, LV_OBJ_FLAG_CLICKABLE);
    }
    int32_t val = (int32_t)(dt_ms > LONG_PRESS_MS ? LONG_PRESS_MS : dt_ms);
    lv_arc_set_value(s_hold_ring, val);
}

/* ---- theme & getters ---- */

void app_ui_set_dark(bool dark)
{
    if (s_dark == dark) return;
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
    build_home_container();
    if (cur != APP_UI_PAGE_HOME) {
        home_set_visible(cur == APP_UI_PAGE_AI || cur == APP_UI_PAGE_WALLET);
        router_build_subpage(cur, param, LV_DIR_NONE);
    }
}

bool app_ui_is_dark(void) { return s_dark; }
app_ui_page_t app_ui_get_page(void) { return s_page; }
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
    if (s_page == APP_UI_PAGE_WALLET) {
        home_set_visible(false);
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

static void router_build_subpage(app_ui_page_t page, const char *param, lv_dir_t from)
{
    if (page == APP_UI_PAGE_DIAG) {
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

    /* Only AI keeps the dimmed watchface behind its bottom sheet; Wallet uses a
     * pure AMOLED black canvas (like Apple Watch Wallet) for clean contrast & 60FPS! */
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

    if (is_overlay) {
        lv_obj_t *shade = lv_obj_create(cont);
        lv_obj_set_size(shade, 466, 466);
        lv_obj_set_pos(shade, 0, 0);
        lv_obj_set_style_bg_color(shade, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(shade, LV_OPA_40, 0);
        lv_obj_set_style_border_width(shade, 0, 0);
        lv_obj_clear_flag(shade, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    }

    s_page_cont = cont;
    s_page = page;
    app_ui_pages_build(page, cont, param);
    page_animate_in(cont, from);
}

static void router_go(app_ui_page_t page, const char *param, lv_dir_t from, bool push)
{
    if (page == s_page) return;
    if ((s_animating || s_nav_animating) && !(page == APP_UI_PAGE_HOME && !push)) return;

    wake_from_ambient(false);

    if (page == APP_UI_PAGE_HOME) {
        s_nav_depth = 1;
        s_nav_stack[0] = APP_UI_PAGE_HOME;
        subpage_leave();
        s_page = APP_UI_PAGE_HOME;
        home_set_visible(true);
        return;
    }

    if (page == APP_UI_PAGE_STUB && param) {
        snprintf(s_stub_param, sizeof(s_stub_param), "%s", param);
        param = s_stub_param;
    }
    if (push && s_nav_depth < NAV_STACK_DEPTH) {
        s_nav_stack[s_nav_depth++] = page;
    }

    if (page == APP_UI_PAGE_AI) from = LV_DIR_BOTTOM;
    else if (page == APP_UI_PAGE_WALLET) from = LV_DIR_NONE; /* cards do staggered spring rise */

    subpage_leave();
    home_set_visible(true);
    router_build_subpage(page, param, from);
    ESP_LOGI(TAG, "Nav -> page %d (depth %d)", (int)page, s_nav_depth);
}

static void router_pop_now(bool skip_enter)
{
    if (s_nav_depth <= 2) {
        /* Returning directly to persistent live HOME — ZERO rebuild! */
        s_nav_depth = 1;
        s_nav_stack[0] = APP_UI_PAGE_HOME;
        subpage_leave();
        s_page = APP_UI_PAGE_HOME;
        home_set_visible(true);
        ESP_LOGI(TAG, "Nav back -> HOME (live underlay)");
        return;
    }
    s_nav_depth--;
    app_ui_page_t prev = s_nav_stack[s_nav_depth - 1];
    const char *param = (prev == APP_UI_PAGE_STUB) ? s_stub_param : NULL;
    subpage_leave();
    home_set_visible(prev == APP_UI_PAGE_AI || prev == APP_UI_PAGE_WALLET);
    router_build_subpage(prev, param, LV_DIR_NONE);
    if (skip_enter && s_page_cont) {
        lv_anim_del(s_page_cont, NULL);
        lv_obj_set_pos(s_page_cont, 0, 0);
        s_animating = false;
    }
    ESP_LOGI(TAG, "Nav back -> page %d (depth %d)", (int)prev, s_nav_depth);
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
    } else if (s_page != APP_UI_PAGE_HOME && s_page != APP_UI_PAGE_AI && s_page != APP_UI_PAGE_WALLET) {
        home_set_visible(false);
    }
}

static void settle_back_anim(int8_t dir, bool commit)
{
    if (s_page == APP_UI_PAGE_AI || s_page == APP_UI_PAGE_WALLET) {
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
    s_nav_animating = true;
    s_nav_commit_pending = commit;
    lv_anim_del(s_page_cont, NULL);

    anim_start_prop(s_page_cont, anim_set_x_cb,
                    lv_obj_get_x(s_page_cont), commit ? (int32_t)dir * 466 : 0, 160,
                    lv_anim_path_ease_out, settle_back_ready_cb);
}

void app_ui_nav_go(app_ui_page_t page, const char *param)
{
    router_go(page, param, LV_DIR_NONE, true);
}

void app_ui_nav_back(void)
{
    if (s_nav_animating) return;
    if (s_page == APP_UI_PAGE_AI || s_page == APP_UI_PAGE_WALLET) {
        close_overlay_anim();
        return;
    }
    router_pop_now(false);
}

static void router_home(void)
{
    wake_from_ambient(false);
    if (s_page == APP_UI_PAGE_HOME && s_nav_depth <= 1) return;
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
        if (s_ambient) {
            wake_from_ambient(true);
            return;
        }
        s_last_activity_ms = lv_tick_get();
        s_g_pressed = true;
        s_g_dragged = false;
        s_g_long_fired = false;
        s_g_detent_fired = false;
        s_g_sx = p.x;
        s_g_sy = p.y;
        s_g_st_ms = lv_tick_get();
        s_g_home_axis = 0;
        s_g_back_locked = false;
        s_g_back_rejected = false;
        s_g_back_dir = 0;

        lv_obj_t *tgt = lv_event_get_target(e);
        s_g_on_blank = (tgt == s_page_cont || tgt == s_home_cont);
        s_g_on_slider = (tgt != NULL && lv_obj_check_type(tgt, &lv_slider_class));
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
                s_g_home_axis = (adx >= ady) ? 1 : 2;
            }
            if (s_g_home_axis != 0) {
                int primary = (s_g_home_axis == 1) ? dx : dy;
                int ap = primary < 0 ? -primary : primary;
                int shift = (primary * 42) / 100;
                if (shift > 64) shift = 64;
                if (shift < -64) shift = -64;
                lv_obj_set_pos(s_home_cont,
                               s_g_home_axis == 1 ? (lv_coord_t)shift : 0,
                               s_g_home_axis == 2 ? (lv_coord_t)shift : 0);

                if (!s_g_detent_fired && ap >= HOME_SWIPE_COMMIT) {
                    s_g_detent_fired = true;
                    bsp_haptic_play_async(HAP_SELECTION);
                } else if (s_g_detent_fired && ap < HOME_SWIPE_COMMIT - 18) {
                    s_g_detent_fired = false;
                }
                return;
            }
            /* Still stationary: check 600ms long-press for face edit */
            uint32_t dt = lv_tick_get() - s_g_st_ms;
            if (dist < TAP_MAX_DIST_PX && dt >= 80) {
                hold_ring_update(dt);
            }
            if (dt >= LONG_PRESS_MS && dist < TAP_MAX_DIST_PX) {
                s_g_long_fired = true;
                hold_ring_clear();
                bsp_haptic_play_async(HAP_CONFIRM);
                app_ui_nav_go(APP_UI_PAGE_EDIT, NULL);
            }
            return;
        }

        /* 2. Sub-page effortless full-screen right-swipe back (or right-edge inward) */
        if (s_page != APP_UI_PAGE_DIAG && s_page != APP_UI_PAGE_EDIT &&
            s_page != APP_UI_PAGE_AI && s_page != APP_UI_PAGE_WALLET &&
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
                } else if (s_g_detent_fired && amount < BACK_COMMIT_PX - 18) {
                    s_g_detent_fired = false;
                }
                return;
            }
        }

        /* 3. Modal overlay live pull-down drag (pure y translation -> 60FPS) */
        if ((s_page == APP_UI_PAGE_AI || s_page == APP_UI_PAGE_WALLET) &&
            s_page_cont && dy > 16 && ady * 10 > adx * 14) {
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
            else        { target = APP_UI_PAGE_GLANCE; from = LV_DIR_RIGHT; }
        } else if (axis == 2 && ady >= HOME_SWIPE_COMMIT) {
            if (dy > 0) { target = APP_UI_PAGE_QUICK;    from = LV_DIR_TOP; }
            else        { target = APP_UI_PAGE_LAUNCHER; from = LV_DIR_BOTTOM; }
        }

        if (target != APP_UI_PAGE_HOME) {
            if (!s_g_detent_fired) bsp_haptic_play_async(HAP_SELECTION);
            router_go(target, NULL, from, true);
        } else {
            /* Spring HOME smoothly back to center */
            if (s_home_cont) {
                anim_start_prop(s_home_cont, anim_set_x_cb, lv_obj_get_x(s_home_cont), 0, 160, lv_anim_path_ease_out, NULL);
                anim_start_prop(s_home_cont, anim_set_y_cb, lv_obj_get_y(s_home_cont), 0, 160, lv_anim_path_ease_out, NULL);
            }
        }
        return;
    }

    /* Modal overlay tap on dark scrim above sheet -> close */
    if (!s_g_dragged && dist < TAP_MAX_DIST_PX && dt < TAP_MAX_MS) {
        if (s_g_on_blank &&
            ((s_page == APP_UI_PAGE_AI && p.y < 220) ||
             (s_page == APP_UI_PAGE_WALLET && p.y < 68))) {
            close_overlay_anim();
        }
        return;
    }

    /* Reverse the opening swipe even when starting on a button. */
    if (s_nav_depth == 2 && s_nav_stack[0] == APP_UI_PAGE_HOME) {
        if ((s_page == APP_UI_PAGE_QUICK    && dy <= -60 && ady * 10 > adx * 14) ||
            (s_page == APP_UI_PAGE_LAUNCHER && dy >=  60 && ady * 10 > adx * 14)) {
            bsp_haptic_play_async(HAP_SELECTION);
            app_ui_nav_back();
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
        app_ui_pages_edit_swipe(dx < 0);
        return;
    }

    /* Modal overlays: swipe down closes (or snaps back if short); Wallet card flip */
    if (s_page == APP_UI_PAGE_AI || s_page == APP_UI_PAGE_WALLET) {
        if (dy >= 65 && ady * 100 > adx * 125) {
            close_overlay_anim();
            return;
        }
        if (s_page_cont && lv_obj_get_y(s_page_cont) != 0) {
            anim_start_prop(s_page_cont, anim_set_y_cb, lv_obj_get_y(s_page_cont), 0, 160, lv_anim_path_ease_out, NULL);
        }
        if (s_page == APP_UI_PAGE_WALLET &&
            ((adx >= 60 && adx * 100 > ady * 125) ||
             (dy <= -60 && ady * 100 > adx * 125))) {
            app_ui_pages_wallet_toggle();
        }
    }
}

/* ---- real hardware sensor & button event engine (IMU + P5 + P7) ---- */

static void poll_hardware_events(void)
{
    if (s_page == APP_UI_PAGE_DIAG) return;
    uint32_t now = lv_tick_get();

    /* 1. IMU: raise-to-wake AOD, face-down flip Pomodoro, shake gestures */
    if (bsp_imu_is_ready()) {
        bsp_imu_data_t imu = {0};
        bsp_imu_get_data(&imu);
        if (imu.ready && !imu.calibrating) {
            /* Raise-to-wake from AMOLED AOD */
            if (s_ambient && imu.az > 0.65f &&
                (fabsf(imu.gx) + fabsf(imu.gy)) > 42.0f) {
                wake_from_ambient(false);
            }

            /* Face-down flip toggles Pomodoro (400ms stable + 1.5s cooldown) */
            if (imu.face_down) {
                if (s_flip_down_ticks < 20) s_flip_down_ticks++;
                if (s_flip_down_ticks >= 4 && !s_flip_latched &&
                    (int32_t)(now - s_flip_cooldown_ms) >= 0) {
                    s_flip_latched = true;
                    s_flip_cooldown_ms = now + 1500;
                    if (s_page == APP_UI_PAGE_FOCUS || app_ui_focus_is_running()) {
                        s_last_activity_ms = now;
                        app_ui_focus_toggle_from_flip();
                        ESP_LOGI(TAG, "IMU face-down flip -> toggle Pomodoro");
                    }
                }
            } else {
                s_flip_down_ticks = 0;
                s_flip_latched = false;
            }

            /* Shake gesture (1.2s cooldown): Dice roll only (disabled on Wallet
             * to prevent accidental card switching when tapping a door reader;
             * use touch swipe or BOOT double-click to switch cards). */
            if (imu.shaking && (int32_t)(now - s_shake_cooldown_ms) >= 0) {
                s_shake_cooldown_ms = now + 1200;
                if (s_page == APP_UI_PAGE_STUB) {
                    s_last_activity_ms = now;
                    app_ui_pages_toy_shake();
                }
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
                if (s_mag_on_ticks >= 2 && !s_mag_docked) {
                    s_mag_docked = true;
                    wake_from_ambient(false);
                    bsp_haptic_play_async(HAP_IMPACT);
                    bsp_wifi_time_status_t wt = {0};
                    bsp_wifi_time_get_status(&wt);
                    if (s_page != APP_UI_PAGE_AI && s_page != APP_UI_PAGE_WALLET &&
                        s_page != APP_UI_PAGE_DOCK && wt.state != BSP_WIFI_STATE_PORTAL) {
                        router_go(APP_UI_PAGE_DOCK, NULL, LV_DIR_NONE, true);
                    }
                    ESP_LOGI(TAG, "P7 CHRG# low -> Magnetic Dock mode");
                }
            } else {
                s_mag_on_ticks = 0;
                if (s_mag_off_ticks < 10) s_mag_off_ticks++;
                if (s_mag_off_ticks >= 3 && s_mag_docked) {
                    s_mag_docked = false;
                    ESP_LOGI(TAG, "P7 CHRG# released; charging stopped, physical dock state unknown");
                }
            }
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
    if (s_wallet_requested) {
        s_wallet_requested = false;
        if (!s_ambient && s_page != APP_UI_PAGE_DIAG && s_page != APP_UI_PAGE_WALLET) {
            router_go(APP_UI_PAGE_WALLET, NULL, LV_DIR_BOTTOM, true);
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
    uint32_t idle = lv_tick_get() - s_last_activity_ms;
    if (s_page == APP_UI_PAGE_HOME && !s_ambient && idle >= AOD_IDLE_MS) {
        enter_ambient();
    } else if (s_page != APP_UI_PAGE_HOME && s_page != APP_UI_PAGE_DIAG &&
               s_page != APP_UI_PAGE_DOCK && idle >= AUTO_HOME_IDLE_MS &&
               !app_ui_focus_is_running()) {
        bsp_wifi_time_status_t wt = {0};
        bsp_wifi_time_get_status(&wt);
        if (wt.state != BSP_WIFI_STATE_PORTAL) {
            router_go(APP_UI_PAGE_HOME, NULL, LV_DIR_NONE, false);
        }
    }

    /* Keep HOME watch face ticked even when dimmed behind overlays/sub-pages */
    if (s_home_cont && s_page != APP_UI_PAGE_DIAG) {
        app_ui_pages_tick(APP_UI_PAGE_HOME);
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
    build_home_container();

    /* Enable continuous IMU polling for raise-to-wake, flip Pomodoro, and shake */
    bsp_imu_set_polling(true);

    s_tick_timer = lv_timer_create(tick_cb, TICK_PERIOD_MS, NULL);
    ESP_LOGI(TAG, "app_ui Apple-grade live-underlay shell ready");
}
