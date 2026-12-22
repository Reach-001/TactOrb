/* TactOrb product pages. See docs/ui/SOFT_ORB_UI.md. */

#include "app_ui_pages.h"
#include "app_ui_aura.h"
#include "app_ui_theme.h"

#include "bsp_ai.h"
#include "bsp_audio.h"
#include "bsp_display.h"
#include "bsp_haptic.h"
#include "bsp_ioexp.h"
#include "bsp_nfc.h"
#include "bsp_power.h"
#include "bsp_wifi_time.h"

#include <stdio.h>
#include <math.h>
#include <string.h>
#include <time.h>
#ifdef ESP_PLATFORM
#include "esp_attr.h"
#endif
#ifndef EXT_RAM_BSS_ATTR
#define EXT_RAM_BSS_ATTR
#endif
#include "esp_log.h"
#include "esp_random.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "lvgl.h"
#include "extra/libs/qrcode/qrcodegen.h"
#include "extra/others/snapshot/lv_snapshot.h"
#include "tactorb_woodfish_img.h"
#include "tactorb_dice3d.h"

static const char *TAG = "app_ui_pages";
void app_ui_focus_build(lv_obj_t *parent);
void app_ui_focus_cleanup(void);
bool app_ui_focus_is_running(void);
bool app_ui_focus_get_live(int *out_remain_sec, bool *out_resting, bool *out_paused);
void app_ui_wallet_build(lv_obj_t *parent);
void app_ui_wallet_tick(void);
void app_ui_wallet_cleanup(void);

/* Circle-first layout: chord width uses both vertical edges of a box. */
static int chord_width(int y_center, int h, int r)
{
    int top_d = (y_center - h / 2) - 233;
    int bot_d = (y_center + h / 2) - 233;
    if (top_d < 0) top_d = -top_d;
    if (bot_d < 0) bot_d = -bot_d;
    int d = top_d > bot_d ? top_d : bot_d;
    int rr = r * r - d * d;
    if (rr <= 0) return 0;
    return (int)(2.0f * sqrtf((float)rr));
}

/* ---- gesture thresholds (spec §4, initial values) ---- */
#define TAP_MAX_DIST_PX     12
#define TAP_MAX_MS          250
#define SWIPE_MIN_PX        72
/* swipe dominant/minor axis ratio >= 1.4 */
#define SWIPE_RATIO_NUM     14
#define SWIPE_RATIO_DEN     10

/* ---- wallet switch ---- */
#define WALLET_SWITCH_TIMEOUT_MS 3000

/* ---- press morph transition (zero transform_zoom layer -> native 60FPS!) ---- */
static const lv_style_prop_t s_trans_props[] = { LV_STYLE_BG_OPA, LV_STYLE_RADIUS, 0 };
static lv_style_transition_dsc_t s_trans;
static bool s_trans_inited = false;

static void ensure_trans_init(void)
{
    if (s_trans_inited) return;
    lv_style_transition_dsc_init(&s_trans, s_trans_props,
                                 lv_anim_path_ease_out, 120, 0, NULL);
    s_trans_inited = true;
}

/* Every press-styled control gives the same light TAP on click, so handlers
 * below must not add their own TICK (that would double-fire). */
static void orb_tap_haptic_cb(lv_event_t *e)
{
    (void)e;
    bsp_haptic_play_async(HAP_TAP);
}

static void orb_press_fx(lv_obj_t *btn, int radius_pressed)
{
    ensure_trans_init();
    lv_obj_set_style_transition(btn, &s_trans, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_70, LV_STATE_PRESSED);
    lv_obj_set_style_radius(btn, radius_pressed, LV_STATE_PRESSED);
    lv_obj_add_event_cb(btn, orb_tap_haptic_cb, LV_EVENT_CLICKED, NULL);
}

/* For buttons whose handler plays a stronger semantic haptic itself. */
static void orb_no_tap(lv_obj_t *btn)
{
    lv_obj_remove_event_cb(btn, orb_tap_haptic_cb);
}

/* ================= shared widgets ================= */

/* Center the title on the dial. Navigation uses gestures. */
static void page_header(lv_obj_t *parent, const char *title)
{
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());

    lv_obj_t *t = lv_label_create(parent);
    lv_label_set_text(t, title);
    lv_obj_set_width(t, 220);
    lv_obj_set_pos(t, 123, 39);
    lv_obj_set_style_text_font(t, UI_FONT_CN_TITLE, 0);
    lv_obj_set_style_text_color(t, th->label, 0);
    lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_clear_flag(t, LV_OBJ_FLAG_CLICKABLE);
}

/* Full-chord info row (height 78, r=229 safe chord -> up to 424px wide). */
static lv_obj_t *info_row_create(lv_obj_t *parent, int y, const char *title,
                                 const char *sub, bool active,
                                 lv_obj_t **sub_out)
{
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    int w = (chord_width(y + 39, 78, 229) / 2) * 2;
    if (w > 424) w = 424;
    if (w < 200) w = 200;
    int x = (466 - w) / 2;
    lv_color_t bg = active ? th->blue : th->surface;
    lv_color_t fg = active ? th->on_blue : th->label;
    lv_color_t sub_fg = active ? th->on_blue : th->muted;

    lv_obj_t *row = lv_btn_create(parent);
    lv_obj_set_size(row, w, 78);
    lv_obj_set_pos(row, x, y);
    lv_obj_set_style_radius(row, active ? 39 : 28, 0);
    lv_obj_set_style_bg_color(row, bg, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_shadow_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_add_flag(row, LV_OBJ_FLAG_EVENT_BUBBLE);
    orb_press_fx(row, 20);

    lv_obj_t *t = lv_label_create(row);
    lv_label_set_text(t, title);
    lv_obj_set_size(t, w - 86, UI_FONT_CN_BODY->line_height);
    lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(t, &tactorb_cn24, 0);
    lv_obj_set_style_text_color(t, fg, 0);
    lv_obj_align(t, LV_ALIGN_TOP_LEFT, 24, sub ? 10 : 22);

    if (sub) {
        lv_obj_t *s = lv_label_create(row);
        lv_label_set_text(s, sub);
        lv_obj_set_size(s, w - 86, UI_FONT_CN_CAPTION->line_height);
        lv_label_set_long_mode(s, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_font(s, UI_FONT_CN_CAPTION, 0);
        lv_obj_set_style_text_color(s, sub_fg, 0);
        lv_obj_align(s, LV_ALIGN_BOTTOM_LEFT, 24, -10);
        if (sub_out) *sub_out = s;
    }

    lv_obj_t *chev = lv_label_create(row);
    lv_label_set_text(chev, LV_SYMBOL_RIGHT);
    lv_obj_set_style_text_font(chev, UI_FONT_SMALL, 0);
    lv_obj_set_style_text_color(chev, sub_fg, 0);
    lv_obj_align(chev, LV_ALIGN_RIGHT_MID, -22, 0);
    return row;
}

/* Rounded tile button with a main label and an optional sub label. */
static lv_obj_t *tile_btn_create(lv_obj_t *parent, int x, int y, int w, int h,
                                 lv_color_t fill, lv_color_t fg,
                                 const char *label, const char *sub,
                                 lv_obj_t **lbl_out, lv_obj_t **sub_out)
{
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    (void)th;
    int radius = h / 2;
    if (radius > 42) radius = 42;

    lv_obj_t *btn = lv_btn_create(parent);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_style_radius(btn, radius, 0);
    lv_obj_set_style_bg_color(btn, fill, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_EVENT_BUBBLE);
    orb_press_fx(btn, radius > 12 ? radius - 8 : radius);

    lv_obj_t *l = lv_label_create(btn);
    lv_label_set_text(l, label);
    lv_obj_set_style_text_font(l, &tactorb_cn24, 0);
    lv_obj_set_style_text_color(l, fg, 0);
    if (sub) {
        lv_obj_align(l, LV_ALIGN_CENTER, 0, -12);
    } else {
        lv_obj_center(l);
    }
    if (lbl_out) *lbl_out = l;

    if (sub) {
        lv_obj_t *s = lv_label_create(btn);
        lv_label_set_text(s, sub);
        lv_obj_set_style_text_font(s, UI_FONT_CN_CAPTION, 0);
        lv_obj_set_style_text_color(s, fg, 0);
        lv_obj_align(s, LV_ALIGN_CENTER, 0, 14);
        if (sub_out) *sub_out = s;
    }
    return btn;
}

/* Bottom edge-hugging capsule button maximizing lower round-screen chord (83,366,300,68). */
static lv_obj_t *edge_btn_create(lv_obj_t *parent, const char *label,
                                 lv_color_t fill, lv_color_t fg,
                                 lv_obj_t **lbl_out)
{
    lv_obj_t *btn = lv_btn_create(parent);
    lv_obj_set_size(btn, 300, 68);
    lv_obj_set_pos(btn, 83, 366);
    lv_obj_set_style_radius(btn, 34, 0);
    lv_obj_set_style_bg_color(btn, fill, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_EVENT_BUBBLE);
    orb_press_fx(btn, 20);

    lv_obj_t *l = lv_label_create(btn);
    lv_label_set_text(l, label);
    lv_obj_set_style_text_font(l, &tactorb_cn24, 0);
    lv_obj_set_style_text_color(l, fg, 0);
    lv_obj_center(l);
    if (lbl_out) *lbl_out = l;
    return btn;
}

/* ---- backend text helpers (real data only) ---- */

static const char *nfc_mode_name(bsp_nfc_mode_t mode)
{
    switch (mode) {
        case BSP_NFC_MODE_CARD1:  return "CARD 1";
        case BSP_NFC_MODE_CARD2:  return "CARD 2";
        case BSP_NFC_MODE_ACTIVE: return "READER";
        case BSP_NFC_MODE_CE:     return "SHARE";
        default:                  return "--";
    }
}

/* Time validity: the RTC is unset after a cold boot (year < 2025) and
 * there is no NTP/pairing time source yet. Invalid time shows "--"
 * (never fabricated). */
static bool time_is_valid(void)
{
    bsp_wifi_time_status_t wt = {0};
    bsp_wifi_time_get_status(&wt);
    return wt.time_synced;
}

static const char *WDAY_CN[] = { "日", "一", "二", "三", "四", "五", "六" };

/* ================= HOME — watch faces (redesign 2026-12-11) ================= */
/*
 * User redesign (image "三种重新设计的表盘"): three faces, long-press
 * HOME opens the edit/preview page.
 *  0 Orbit Type   : tick ring + date + 124px "19:25" (lavender dot
 *                    colon) + battery + lavender battery arc (bottom)
 *  1 Soft Analog : 60-tick meter dial + hour/minute hands + date + battery
 *  2 Orbit Split : lavender ring + date + "19" white / "25" lavender
 *                    stacked 132px + battery
 * The active face persists in NVS (namespace "ui", key "face").
 */

static const char *FACE_NAMES[3] = { "精密刻度", "经典指针", "极简大字" };
static int s_face = 0;          /* active face index 0..2 */
static int s_preview_face = 0;  /* face shown in the edit preview */
static bool s_face_loaded = false;

static void face_ensure_loaded(void)
{
    if (s_face_loaded) return;
    s_face_loaded = true;
    nvs_handle_t h;
    if (nvs_open("ui", NVS_READONLY, &h) == ESP_OK) {
        uint8_t v = 0;
        if (nvs_get_u8(h, "face", &v) == ESP_OK && v < 3) s_face = (int)v;
        nvs_close(h);
    }
}

static void face_save(void)
{
    nvs_handle_t h;
    if (nvs_open("ui", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "face", (uint8_t)s_face);
        nvs_commit(h);
        nvs_close(h);
    }
}

int app_ui_pages_get_face(void)
{
    face_ensure_loaded();
    return s_face;
}

const char *app_ui_pages_get_face_name(void)
{
    face_ensure_loaded();
    return FACE_NAMES[(s_face >= 0 && s_face < 3) ? s_face : 0];
}

/* Per-face live handles. Home and the edit preview each own one ctx,
 * so the two never clobber each other. */
typedef struct {
    lv_obj_t *date_lbl;
    lv_obj_t *time_lbl;             /* single-line time (legacy faces) */
    lv_obj_t *hour_lbl;            /* Orbit Type / Orbit Split hour */
    lv_obj_t *min_lbl;             /* Orbit Type / Orbit Split minute */
    lv_obj_t *dot1;                /* Orbit Type colon dot (upper) */
    lv_obj_t *dot2;                /* Orbit Type colon dot (lower) */
    lv_obj_t *bat_lbl;
    lv_obj_t *hour_hand;           /* Soft Analog rounded hour hand */
    lv_obj_t *min_hand;            /* Soft Analog rounded minute hand */
    lv_point_t hand_pts[2][2];     /* [0]=hour, [1]=minute */
    lv_obj_t *arc;                 /* Orbit Split outer battery ring */
    lv_obj_t *bat_arc;             /* Orbit Type bottom battery arc */
    lv_obj_t *ticks[60];
    lv_point_t tick_points[60][2];
    bool preview;
    int last_min;
    int last_mday;
    uint32_t last_bat_ms;
    uint32_t last_sync_seq;
} face_ctx_t;

static EXT_RAM_BSS_ATTR face_ctx_t s_home_ctx;
static EXT_RAM_BSS_ATTR face_ctx_t s_prev_ctx;

static void face_ctx_clear(face_ctx_t *ctx)
{
    memset(ctx, 0, sizeof(*ctx));
    ctx->last_min = -1;
    ctx->last_mday = -1;
    ctx->last_bat_ms = 0;
}

/* V6 Battery text: merged into a single string ("82%" or "82% · 充电中"),
 * no separate battery/lightning icon overlaid. */
static void face_bat_text(char *buf, size_t n, uint8_t *pct_out, bool *charging_out)
{
    bsp_battery_info_t bat = {0};
    if (bsp_power_read_battery(&bat) == ESP_OK) {
        bool mag_chg = false;
        if (bsp_ioexp_is_ready()) {
            bsp_ioexp_status_t io = {0};
            if (bsp_ioexp_read_status(&io) == ESP_OK && io.ready) {
                mag_chg = io.mag_charging;
            }
        }
        bool is_chg = bat.charging || mag_chg;
        if (pct_out) *pct_out = bat.percent;
        if (charging_out) *charging_out = is_chg;
        if (is_chg) {
            snprintf(buf, n, "%u%% · 充电中", (unsigned)bat.percent);
        } else {
            snprintf(buf, n, "%u%%", (unsigned)bat.percent);
        }
    } else {
        if (pct_out) *pct_out = 0;
        if (charging_out) *charging_out = false;
        snprintf(buf, n, "--%%");
    }
}

static void face_date_text(char *buf, size_t n, const struct tm *tmv)
{
    snprintf(buf, n, "%d月%d日 周%s", tmv->tm_mon + 1, tmv->tm_mday, WDAY_CN[tmv->tm_wday]);
}

#define FACE_TICK_RADIUS 231.0f
#define PREVIEW_SIZE 233

/* Orbit Type uses proportional digits, centered as a single group. */
static void build_face_orbit_type(lv_obj_t *parent, face_ctx_t *ctx)
{
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());

    /* Allow for the 5 px highlighted tick's round cap at the panel edge. */
    const float center = (466.0f - 1.0f) / 2.0f;
    const float outer = FACE_TICK_RADIUS;
    for (int i = 0; i < 60; i++) {
        float a = (float)i * 6.28318530718f / 60.0f;
        float inner = outer - (i % 5 == 0 ? 12.0f : 6.0f);
        ctx->tick_points[i][0].x = (lv_coord_t)lroundf(center + outer * sinf(a));
        ctx->tick_points[i][0].y = (lv_coord_t)lroundf(center - outer * cosf(a));
        ctx->tick_points[i][1].x = (lv_coord_t)lroundf(center + inner * sinf(a));
        ctx->tick_points[i][1].y = (lv_coord_t)lroundf(center - inner * cosf(a));
        ctx->ticks[i] = lv_line_create(parent);
        lv_line_set_points(ctx->ticks[i], ctx->tick_points[i], 2);
        lv_obj_set_style_line_color(ctx->ticks[i], lv_color_hex(i % 5 == 0 ? 0x53515F : 0x25252E), 0);
        lv_obj_set_style_line_width(ctx->ticks[i], i % 5 == 0 ? 3 : 2, 0);
        lv_obj_set_style_line_rounded(ctx->ticks[i], true, 0);
        lv_obj_clear_flag(ctx->ticks[i], LV_OBJ_FLAG_CLICKABLE);
    }

    ctx->date_lbl = lv_label_create(parent);
    lv_label_set_text(ctx->date_lbl, "--");
    lv_obj_set_size(ctx->date_lbl, 200, 30);
    lv_obj_set_pos(ctx->date_lbl, 133, 104);
    lv_obj_set_style_text_font(ctx->date_lbl, &tactorb_cn24, 0);
    lv_obj_set_style_text_color(ctx->date_lbl, th->muted, 0);
    lv_obj_set_style_text_align(ctx->date_lbl, LV_TEXT_ALIGN_CENTER, 0);

    ctx->hour_lbl = lv_label_create(parent);
    lv_label_set_text(ctx->hour_lbl, "--");
    lv_obj_set_size(ctx->hour_lbl, 170, 135);
    lv_obj_set_pos(ctx->hour_lbl, 48, 188);
    lv_obj_set_style_text_font(ctx->hour_lbl, &lv_font_montserrat_124, 0);
    lv_obj_set_style_text_color(ctx->hour_lbl, th->label, 0);
    lv_obj_set_style_text_align(ctx->hour_lbl, LV_TEXT_ALIGN_RIGHT, 0);

    ctx->dot1 = lv_obj_create(parent);
    lv_obj_set_size(ctx->dot1, 14, 14);
    lv_obj_set_pos(ctx->dot1, 226, 207);
    lv_obj_set_style_radius(ctx->dot1, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(ctx->dot1, th->accent, 0);
    lv_obj_set_style_bg_opa(ctx->dot1, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(ctx->dot1, 0, 0);
    lv_obj_set_style_shadow_width(ctx->dot1, 0, 0);
    lv_obj_set_style_pad_all(ctx->dot1, 0, 0);
    lv_obj_clear_flag(ctx->dot1, LV_OBJ_FLAG_CLICKABLE);

    ctx->dot2 = lv_obj_create(parent);
    lv_obj_set_size(ctx->dot2, 14, 14);
    lv_obj_set_pos(ctx->dot2, 226, 245);
    lv_obj_set_style_radius(ctx->dot2, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(ctx->dot2, th->accent, 0);
    lv_obj_set_style_bg_opa(ctx->dot2, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(ctx->dot2, 0, 0);
    lv_obj_set_style_shadow_width(ctx->dot2, 0, 0);
    lv_obj_set_style_pad_all(ctx->dot2, 0, 0);
    lv_obj_clear_flag(ctx->dot2, LV_OBJ_FLAG_CLICKABLE);

    ctx->min_lbl = lv_label_create(parent);
    lv_label_set_text(ctx->min_lbl, "--");
    lv_obj_set_size(ctx->min_lbl, 170, 135);
    lv_obj_set_pos(ctx->min_lbl, 248, 188);
    lv_obj_set_style_text_font(ctx->min_lbl, &lv_font_montserrat_124, 0);
    lv_obj_set_style_text_color(ctx->min_lbl, th->label, 0);
    lv_obj_set_style_text_align(ctx->min_lbl, LV_TEXT_ALIGN_LEFT, 0);

    ctx->bat_lbl = lv_label_create(parent);
    lv_label_set_text(ctx->bat_lbl, "--%");
    lv_obj_set_size(ctx->bat_lbl, 280, 26);
    lv_obj_set_pos(ctx->bat_lbl, 93, 326);
    lv_obj_set_style_text_font(ctx->bat_lbl, UI_FONT_CN_CAPTION, 0);
    lv_obj_set_style_text_color(ctx->bat_lbl, th->muted, 0);
    lv_obj_set_style_text_align(ctx->bat_lbl, LV_TEXT_ALIGN_CENTER, 0);

    lv_obj_t *barc = lv_arc_create(parent);
    lv_obj_set_size(barc, 368, 368);
    lv_obj_set_pos(barc, 49, 49);
    lv_obj_set_style_arc_width(barc, 5, LV_PART_MAIN);
    lv_obj_set_style_arc_color(barc, lv_color_hex(0x282830), LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(barc, true, LV_PART_MAIN);
    lv_obj_set_style_arc_width(barc, 5, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(barc, th->accent, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(barc, true, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(barc, LV_OPA_TRANSP, LV_PART_KNOB);
    lv_obj_set_style_bg_opa(barc, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(barc, 0, 0);
    lv_obj_set_style_shadow_width(barc, 0, 0);
    lv_obj_set_style_pad_all(barc, 0, 0);
    lv_obj_clear_flag(barc, LV_OBJ_FLAG_CLICKABLE);
    lv_arc_set_bg_angles(barc, 53, 127);
    lv_arc_set_rotation(barc, 0);
    lv_arc_set_mode(barc, LV_ARC_MODE_REVERSE);
    lv_arc_set_range(barc, 0, 100);
    lv_arc_set_value(barc, 0);
    ctx->bat_arc = barc;
}

/* Face 1 - Soft Analog (V6): exact 60 radial ticks (no 12-o'clock overlap),
 * rounded hour hand (len 106, w 18) & minute hand (len 127, w 10), center dot
 * r=11, date & battery placed strictly outside the hand sweep radius. */
static void build_face_analog(lv_obj_t *parent, face_ctx_t *ctx)
{
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());

    for (int i = 0; i < 60; i++) {
        bool major = (i % 5 == 0);
        float a = (float)i * 6.28318530718f / 60.0f;
        const float center = 232.5f;
        float r_out = FACE_TICK_RADIUS;
        float r_in = r_out - (major ? 18.0f : 7.0f);
        ctx->tick_points[i][0].x = (lv_coord_t)lroundf(center + r_out * sinf(a));
        ctx->tick_points[i][0].y = (lv_coord_t)lroundf(center - r_out * cosf(a));
        ctx->tick_points[i][1].x = (lv_coord_t)lroundf(center + r_in * sinf(a));
        ctx->tick_points[i][1].y = (lv_coord_t)lroundf(center - r_in * cosf(a));
        ctx->ticks[i] = lv_line_create(parent);
        lv_line_set_points(ctx->ticks[i], ctx->tick_points[i], 2);
        lv_obj_set_style_line_color(ctx->ticks[i], major ? th->accent : lv_color_hex(0x41404A), 0);
        lv_obj_set_style_line_width(ctx->ticks[i], major ? 4 : 2, 0);
        lv_obj_set_style_line_rounded(ctx->ticks[i], true, 0);
        lv_obj_clear_flag(ctx->ticks[i], LV_OBJ_FLAG_CLICKABLE);
    }

    ctx->date_lbl = lv_label_create(parent);
    lv_label_set_text(ctx->date_lbl, "--");
    lv_obj_set_size(ctx->date_lbl, 220, 30);
    lv_obj_set_pos(ctx->date_lbl, 123, 56);
    lv_obj_set_style_text_font(ctx->date_lbl, &tactorb_cn24, 0);
    lv_obj_set_style_text_color(ctx->date_lbl, th->muted, 0);
    lv_obj_set_style_text_align(ctx->date_lbl, LV_TEXT_ALIGN_CENTER, 0);

    ctx->bat_lbl = lv_label_create(parent);
    lv_label_set_text(ctx->bat_lbl, "--%");
    lv_obj_set_size(ctx->bat_lbl, 280, 30);
    lv_obj_set_pos(ctx->bat_lbl, 93, 385);
    lv_obj_set_style_text_font(ctx->bat_lbl, &tactorb_cn24, 0);
    lv_obj_set_style_text_color(ctx->bat_lbl, th->muted, 0);
    lv_obj_set_style_text_align(ctx->bat_lbl, LV_TEXT_ALIGN_CENTER, 0);

    ctx->hand_pts[0][0].x = 233; ctx->hand_pts[0][0].y = 233;
    ctx->hand_pts[0][1].x = 233; ctx->hand_pts[0][1].y = 127;
    ctx->hour_hand = lv_line_create(parent);
    lv_line_set_points(ctx->hour_hand, ctx->hand_pts[0], 2);
    lv_obj_set_style_line_color(ctx->hour_hand, th->label, 0);
    lv_obj_set_style_line_width(ctx->hour_hand, 16, 0);
    lv_obj_set_style_line_rounded(ctx->hour_hand, true, 0);
    lv_obj_clear_flag(ctx->hour_hand, LV_OBJ_FLAG_CLICKABLE);

    ctx->hand_pts[1][0].x = 233; ctx->hand_pts[1][0].y = 233;
    ctx->hand_pts[1][1].x = 233; ctx->hand_pts[1][1].y = 104;
    ctx->min_hand = lv_line_create(parent);
    lv_line_set_points(ctx->min_hand, ctx->hand_pts[1], 2);
    lv_obj_set_style_line_color(ctx->min_hand, th->label, 0);
    lv_obj_set_style_line_width(ctx->min_hand, 9, 0);
    lv_obj_set_style_line_rounded(ctx->min_hand, true, 0);
    lv_obj_clear_flag(ctx->min_hand, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *dot = lv_obj_create(parent);
    lv_obj_set_size(dot, 22, 22);
    lv_obj_set_pos(dot, 222, 222);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(dot, th->accent, 0);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(dot, 0, 0);
    lv_obj_set_style_shadow_width(dot, 0, 0);
    lv_obj_set_style_pad_all(dot, 0, 0);
    lv_obj_clear_flag(dot, LV_OBJ_FLAG_CLICKABLE);
}

/* Face 2 - Orbit Split (V6): outer battery arc r=232 (15°..345°), date top,
 * "19" white and "25" lavender stacked with no card background, battery bottom. */
static void build_face_orbit_split(lv_obj_t *parent, face_ctx_t *ctx)
{
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());

    lv_obj_t *arc = lv_arc_create(parent);
    lv_obj_set_size(arc, 464, 464);
    lv_obj_set_pos(arc, 1, 1);
    lv_obj_set_style_arc_width(arc, 4, LV_PART_MAIN);
    lv_obj_set_style_arc_color(arc, lv_color_hex(0x24242D), LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(arc, true, LV_PART_MAIN);
    lv_obj_set_style_arc_width(arc, 5, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(arc, th->accent, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(arc, true, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(arc, LV_OPA_TRANSP, LV_PART_KNOB);
    lv_obj_set_style_bg_opa(arc, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(arc, 0, 0);
    lv_obj_set_style_shadow_width(arc, 0, 0);
    lv_obj_set_style_pad_all(arc, 0, 0);
    lv_obj_clear_flag(arc, LV_OBJ_FLAG_CLICKABLE);
    lv_arc_set_bg_angles(arc, 0, 330);
    lv_arc_set_rotation(arc, 285);
    lv_arc_set_range(arc, 0, 100);
    lv_arc_set_value(arc, 0);
    ctx->arc = arc;

    ctx->date_lbl = lv_label_create(parent);
    lv_label_set_text(ctx->date_lbl, "--");
    lv_obj_set_size(ctx->date_lbl, 220, 30);
    lv_obj_set_pos(ctx->date_lbl, 123, 61);
    lv_obj_set_style_text_font(ctx->date_lbl, &tactorb_cn24, 0);
    lv_obj_set_style_text_color(ctx->date_lbl, th->muted, 0);
    lv_obj_set_style_text_align(ctx->date_lbl, LV_TEXT_ALIGN_CENTER, 0);

    ctx->hour_lbl = lv_label_create(parent);
    lv_label_set_text(ctx->hour_lbl, "--");
    lv_obj_set_size(ctx->hour_lbl, 400, 135);
    lv_obj_set_pos(ctx->hour_lbl, 33, 100);
    lv_obj_set_style_text_font(ctx->hour_lbl, UI_FONT_DISPLAY_132, 0);
    lv_obj_set_style_text_color(ctx->hour_lbl, th->label, 0);
    lv_obj_set_style_text_align(ctx->hour_lbl, LV_TEXT_ALIGN_CENTER, 0);

    ctx->min_lbl = lv_label_create(parent);
    lv_label_set_text(ctx->min_lbl, "--");
    lv_obj_set_size(ctx->min_lbl, 400, 135);
    lv_obj_set_pos(ctx->min_lbl, 33, 231);
    lv_obj_set_style_text_font(ctx->min_lbl, UI_FONT_DISPLAY_132, 0);
    lv_obj_set_style_text_color(ctx->min_lbl, th->green, 0);
    lv_obj_set_style_text_align(ctx->min_lbl, LV_TEXT_ALIGN_CENTER, 0);

    ctx->bat_lbl = lv_label_create(parent);
    lv_label_set_text(ctx->bat_lbl, "--%");
    lv_obj_set_size(ctx->bat_lbl, 280, 30);
    lv_obj_set_pos(ctx->bat_lbl, 93, 376);
    lv_obj_set_style_text_font(ctx->bat_lbl, &tactorb_cn24, 0);
    lv_obj_set_style_text_color(ctx->bat_lbl, th->muted, 0);
    lv_obj_set_style_text_align(ctx->bat_lbl, LV_TEXT_ALIGN_CENTER, 0);
}

/* Render the editor directly at half size. Keep each line's point storage
 * in its own face context so the hidden home face stays independent. */
static void preview_layout(lv_obj_t *parent, face_ctx_t *ctx, int idx)
{
    ctx->preview = true;
    for (uint32_t i = 0; i < lv_obj_get_child_cnt(parent); i++) {
        lv_obj_t *obj = lv_obj_get_child(parent, i);
        if (lv_obj_check_type(obj, &lv_line_class)) {
            int width = lv_obj_get_style_line_width(obj, 0);
            lv_obj_set_style_line_width(obj, (width + 1) / 2, 0);
            continue;
        }
        int x = lv_obj_get_style_x(obj, 0) / 2;
        int y = lv_obj_get_style_y(obj, 0) / 2;
        int w = lv_obj_get_style_width(obj, 0) / 2;
        int h = lv_obj_get_style_height(obj, 0) / 2;
        if (obj == ctx->date_lbl || obj == ctx->bat_lbl) {
            lv_obj_set_style_text_font(obj, UI_FONT_CN_CAPTION, 0);
            w = 182;
            x = (PREVIEW_SIZE - w) / 2;
            h = UI_FONT_CN_CAPTION->line_height;
            y = obj == ctx->date_lbl ? (idx == 0 ? 46 : 26) : (idx == 0 ? 151 : 183);
        } else if (obj == ctx->hour_lbl || obj == ctx->min_lbl) {
            lv_obj_set_style_text_font(obj, UI_FONT_TIME, 0);
            h = UI_FONT_TIME->line_height;
            y = (idx == 0 ? 116 : obj == ctx->hour_lbl ? 80 : 144) - h / 2;
        } else if (obj == ctx->arc || obj == ctx->bat_arc) {
            lv_obj_set_style_arc_width(obj, 2, LV_PART_MAIN);
            lv_obj_set_style_arc_width(obj, 3, LV_PART_INDICATOR);
        }
        lv_obj_set_pos(obj, x, y);
        lv_obj_set_size(obj, w, h);
    }
    for (int i = 0; i < 60 && ctx->ticks[i]; i++) {
        for (int j = 0; j < 2; j++) {
            ctx->tick_points[i][j].x /= 2;
            ctx->tick_points[i][j].y /= 2;
        }
        lv_line_set_points(ctx->ticks[i], ctx->tick_points[i], 2);
    }
    if (ctx->hour_hand) {
        for (int i = 0; i < 2; i++) {
            for (int j = 0; j < 2; j++) {
                ctx->hand_pts[i][j].x /= 2;
                ctx->hand_pts[i][j].y /= 2;
            }
            lv_line_set_points(i ? ctx->min_hand : ctx->hour_hand, ctx->hand_pts[i], 2);
        }
    }
}

static void face_build(int idx, lv_obj_t *parent, face_ctx_t *ctx)
{
    face_ctx_clear(ctx);
    switch (idx) {
        case 1: build_face_analog(parent, ctx); break;
        case 2: build_face_orbit_split(parent, ctx); break;
        default: build_face_orbit_type(parent, ctx); break;
    }
    if (ctx == &s_prev_ctx) preview_layout(parent, ctx, idx);
}

static void face_tick(face_ctx_t *ctx, int idx)
{
    if (!ctx->date_lbl || !ctx->bat_lbl) return;
    /* Faces 0 and 2 show hour/minute in separate labels; face 1 is
     * analog (hands only, no digital time). */
    if (idx != 1 && !ctx->hour_lbl && !ctx->time_lbl) return;

    int previous_min = ctx->last_min;
    /* Detect immediate clock jump when SNTP or phone portal syncs time. */
    bsp_wifi_time_status_t wt = {0};
    bsp_wifi_time_get_status(&wt);
    if (wt.sync_seq != ctx->last_sync_seq) {
        ctx->last_sync_seq = wt.sync_seq;
        ctx->last_min = -1;
        ctx->last_mday = -1;
    }

    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);

    if (!time_is_valid()) {
        if (ctx->last_min != -2) {
            ctx->last_min = -2;
            if (ctx->time_lbl) lv_label_set_text(ctx->time_lbl, "--:--");
            if (ctx->hour_lbl) lv_label_set_text(ctx->hour_lbl, "--");
            if (ctx->min_lbl) lv_label_set_text(ctx->min_lbl, "--");
            lv_label_set_text(ctx->date_lbl, "--");
            ESP_LOGI(TAG, "Face %d: RTC invalid, showing --:--", idx);
        }
    } else if (tmv.tm_min != ctx->last_min || tmv.tm_mday != ctx->last_mday) {
        bool first = (ctx->last_min == -1);
        if (idx == 0 && ctx->ticks[0]) {
            const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
            if (previous_min >= 0 && previous_min < 60) {
                int old = previous_min;
                lv_obj_set_style_line_color(ctx->ticks[old], lv_color_hex(old % 5 == 0 ? 0x53515F : 0x25252E), 0);
                int width = old % 5 == 0 ? 3 : 2;
                lv_obj_set_style_line_width(ctx->ticks[old], ctx->preview ? width - 1 : width, 0);
            }
            lv_obj_set_style_line_color(ctx->ticks[tmv.tm_min], th->accent, 0);
            lv_obj_set_style_line_width(ctx->ticks[tmv.tm_min], ctx->preview ? 3 : 5, 0);
        }
        ctx->last_min = tmv.tm_min;
        ctx->last_mday = tmv.tm_mday;
        char buf[32];
        if (ctx->time_lbl) {
            snprintf(buf, sizeof(buf), "%02d:%02d", tmv.tm_hour, tmv.tm_min);
            lv_label_set_text(ctx->time_lbl, buf);
            if (first) ESP_LOGI(TAG, "Face %d: time set to %s", idx, buf);
        }
        if (ctx->hour_lbl || ctx->min_lbl) {
            if (ctx->hour_lbl) {
                snprintf(buf, sizeof(buf), "%02d", tmv.tm_hour);
                lv_label_set_text(ctx->hour_lbl, buf);
            }
            if (ctx->min_lbl) {
                snprintf(buf, sizeof(buf), "%02d", tmv.tm_min);
                lv_label_set_text(ctx->min_lbl, buf);
            }
            if (idx == 0) {
                const lv_font_t *font = lv_obj_get_style_text_font(ctx->hour_lbl, 0);
                int hw = lv_txt_get_width(lv_label_get_text(ctx->hour_lbl), 2, font, 0, 0);
                int mw = lv_txt_get_width(lv_label_get_text(ctx->min_lbl), 2, font, 0, 0);
                int center = (ctx->preview ? 116 : 233) + (hw - mw) / 2;
                int gap = ctx->preview ? 8 : 15;
                int dot = ctx->preview ? 3 : 7;
                lv_obj_set_x(ctx->hour_lbl, center - gap - lv_obj_get_style_width(ctx->hour_lbl, 0));
                lv_obj_set_x(ctx->min_lbl, center + gap);
                lv_obj_set_x(ctx->dot1, center - dot);
                lv_obj_set_x(ctx->dot2, center - dot);
            }
            if (first) {
                ESP_LOGI(TAG, "Face %d: time set to %02d:%02d", idx,
                         tmv.tm_hour, tmv.tm_min);
            }
        }
        face_date_text(buf, sizeof(buf), &tmv);
        lv_label_set_text(ctx->date_lbl, buf);
        if (idx == 1 && ctx->hour_hand && ctx->min_hand) {
            float ha = ((float)(tmv.tm_hour % 12) + (float)tmv.tm_min / 60.0f) * 3.14159265f / 6.0f;
            float ma = (float)tmv.tm_min * 3.14159265f / 30.0f;
            float scale = ctx->preview ? 0.5f : 1.0f;
            float center = ctx->hand_pts[0][0].x;
            ctx->hand_pts[0][1].x = (lv_coord_t)lroundf(center + scale * 106.0f * sinf(ha));
            ctx->hand_pts[0][1].y = (lv_coord_t)lroundf(center - scale * 106.0f * cosf(ha));
            ctx->hand_pts[1][1].x = (lv_coord_t)lroundf(center + scale * 127.0f * sinf(ma));
            ctx->hand_pts[1][1].y = (lv_coord_t)lroundf(center - scale * 127.0f * cosf(ma));
            lv_line_set_points(ctx->hour_hand, ctx->hand_pts[0], 2);
            lv_line_set_points(ctx->min_hand, ctx->hand_pts[1], 2);
        }
    }

    /* Battery: real sampling only, refreshed every 15s (immediate on first tick). */
    uint32_t ms = lv_tick_get();
    if (ms - ctx->last_bat_ms >= 15000 || ctx->last_bat_ms == 0) {
        ctx->last_bat_ms = ms ? ms : 1;
        char buf[32];
        uint8_t pct = 0;
        bool charging = false;
        face_bat_text(buf, sizeof(buf), &pct, &charging);
        const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
        if (strcmp(lv_label_get_text(ctx->bat_lbl), buf) != 0) {
            lv_label_set_text(ctx->bat_lbl, buf);
        }
        lv_obj_set_style_text_color(ctx->bat_lbl, charging ? th->green : th->muted, 0);
        lv_color_t arc_col = charging ? th->green : th->accent;
        if (idx == 0 && ctx->bat_arc) {
            lv_arc_set_value(ctx->bat_arc, pct);
            lv_obj_set_style_arc_color(ctx->bat_arc, arc_col, LV_PART_INDICATOR);
        }
        if (idx == 2 && ctx->arc) {
            lv_arc_set_value(ctx->arc, pct);
            lv_obj_set_style_arc_color(ctx->arc, arc_col, LV_PART_INDICATOR);
        }
    }
}

/* Live Focus countdown pill (watchOS Live Activity / M3 pill at top of HOME face)
 * + AOD outer bezel progress ring & subtle remaining-minute badge while dimmed. */
static lv_obj_t *s_home_focus_pill = NULL;
static lv_obj_t *s_home_focus_dot = NULL;
static lv_obj_t *s_home_focus_lbl = NULL;
static lv_obj_t *s_home_aod_focus_arc = NULL;
static lv_obj_t *s_home_aod_focus_lbl = NULL;
static int s_home_aod_focus_last_pm = -1;
static int s_home_aod_focus_last_style = -1;
static bool s_home_is_ambient = false;

static void on_home_focus_pill_clicked(lv_event_t *e)
{
    (void)e;
    app_ui_nav_go(APP_UI_PAGE_FOCUS, NULL);
}

static void tick_home_focus_pill(void)
{
    int rem = 0, total = 0, pm = 0;
    bool resting = false, paused = false;
    bool live = app_ui_focus_get_progress(&rem, &total, &pm, &resting, &paused);

    /* 1. Active (awake) Home screen: interactive top countdown pill */
    if (s_home_focus_pill && s_home_focus_dot && s_home_focus_lbl) {
        if (!s_home_is_ambient && live) {
            lv_obj_clear_flag(s_home_focus_pill, LV_OBJ_FLAG_HIDDEN);
            uint32_t col = paused ? 0x8E8E93U : (resting ? 0x30D158U : 0xFF9F0AU);
            lv_obj_set_style_bg_color(s_home_focus_dot, lv_color_hex(col), 0);
            lv_obj_set_style_border_color(s_home_focus_pill, lv_color_hex(col), 0);

            char buf[16];
            snprintf(buf, sizeof(buf), "%02d:%02d", rem / 60, rem % 60);
            if (strcmp(lv_label_get_text(s_home_focus_lbl), buf) != 0) {
                lv_label_set_text(s_home_focus_lbl, buf);
            }
        } else {
            lv_obj_add_flag(s_home_focus_pill, LV_OBJ_FLAG_HIDDEN);
        }
    }

    /* 2. Ambient (AOD) Home screen: serene outer bezel progress ring + subtle bottom minutes */
    if (s_home_aod_focus_arc && s_home_aod_focus_lbl) {
        if (s_home_is_ambient && live) {
            bool dark = app_ui_is_dark();
            int style_key = (paused ? 2 : (resting ? 1 : 0)) + (dark ? 0 : 10);
            if (style_key != s_home_aod_focus_last_style) {
                s_home_aod_focus_last_style = style_key;
                uint32_t ind_col, trk_col;
                if (paused) {
                    ind_col = 0x8E8E93U;
                    trk_col = dark ? 0x222226U : 0xDCDCE0U;
                } else if (resting) {
                    ind_col = dark ? 0xCFE4B4U : 0x5B8C3AU;
                    trk_col = dark ? 0x182214U : 0xDCE8D3U;
                } else {
                    ind_col = dark ? 0xF7C488U : 0xC97A2BU;
                    trk_col = dark ? 0x261D12U : 0xEFE2D1U;
                }
                lv_obj_set_style_arc_color(s_home_aod_focus_arc, lv_color_hex(trk_col), LV_PART_MAIN);
                lv_obj_set_style_arc_color(s_home_aod_focus_arc, lv_color_hex(ind_col), LV_PART_INDICATOR);
                lv_obj_set_style_text_color(s_home_aod_focus_lbl, lv_color_hex(ind_col), 0);
            }

            if (s_home_aod_focus_last_pm < 0 || pm == 0 || pm == 1000 ||
                (pm - s_home_aod_focus_last_pm >= 2) || (s_home_aod_focus_last_pm - pm >= 2)) {
                s_home_aod_focus_last_pm = pm;
                lv_arc_set_value(s_home_aod_focus_arc, pm);
            }

            char abuf[32];
            int mins_ceil = (rem + 59) / 60;
            if (paused) {
                if (rem < 60) snprintf(abuf, sizeof(abuf), "已暂停 · 不足1分");
                else          snprintf(abuf, sizeof(abuf), "已暂停 · %d分", mins_ceil);
            } else {
                const char *tag = resting ? "休息" : "专注";
                if (rem < 60) snprintf(abuf, sizeof(abuf), "%s · 不足1分", tag);
                else          snprintf(abuf, sizeof(abuf), "%s · 剩 %d 分", tag, mins_ceil);
            }
            if (strcmp(lv_label_get_text(s_home_aod_focus_lbl), abuf) != 0) {
                lv_label_set_text(s_home_aod_focus_lbl, abuf);
            }
            lv_obj_clear_flag(s_home_aod_focus_arc, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(s_home_aod_focus_lbl, LV_OBJ_FLAG_HIDDEN);
        } else {
            s_home_aod_focus_last_pm = -1;
            lv_obj_add_flag(s_home_aod_focus_arc, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_home_aod_focus_lbl, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void build_home(lv_obj_t *parent)
{
    s_home_is_ambient = false;
    s_home_aod_focus_last_pm = -1;
    s_home_aod_focus_last_style = -1;
    face_ensure_loaded();
    face_build(s_face, parent, &s_home_ctx);
    face_tick(&s_home_ctx, s_face);

    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());

    /* AOD outer bezel Pomodoro progress ring (concentric r=227, 6px serene luminous arc) */
    s_home_aod_focus_arc = lv_arc_create(parent);
    lv_obj_set_size(s_home_aod_focus_arc, 454, 454);
    lv_obj_set_pos(s_home_aod_focus_arc, 6, 6);
    lv_arc_set_rotation(s_home_aod_focus_arc, 270);
    lv_arc_set_bg_angles(s_home_aod_focus_arc, 0, 360);
    lv_arc_set_range(s_home_aod_focus_arc, 0, 1000);
    lv_obj_set_style_arc_width(s_home_aod_focus_arc, 6, LV_PART_MAIN);
    lv_obj_set_style_arc_opa(s_home_aod_focus_arc, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_home_aod_focus_arc, 6, LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(s_home_aod_focus_arc, LV_OPA_90, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_home_aod_focus_arc, true, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_home_aod_focus_arc, LV_OPA_TRANSP, LV_PART_KNOB);
    lv_obj_set_style_bg_opa(s_home_aod_focus_arc, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_home_aod_focus_arc, 0, 0);
    lv_obj_set_style_shadow_width(s_home_aod_focus_arc, 0, 0);
    lv_obj_set_style_pad_all(s_home_aod_focus_arc, 0, 0);
    lv_obj_clear_flag(s_home_aod_focus_arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_home_aod_focus_arc, LV_OBJ_FLAG_HIDDEN);

    s_home_aod_focus_lbl = lv_label_create(parent);
    lv_label_set_text(s_home_aod_focus_lbl, "");
    lv_obj_set_size(s_home_aod_focus_lbl, 240, 28);
    lv_obj_set_pos(s_home_aod_focus_lbl, 113, 382);
    lv_obj_set_style_text_font(s_home_aod_focus_lbl, UI_FONT_CN_CAPTION, 0);
    lv_obj_set_style_text_opa(s_home_aod_focus_lbl, LV_OPA_70, 0);
    lv_obj_set_style_text_align(s_home_aod_focus_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_clear_flag(s_home_aod_focus_lbl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_home_aod_focus_lbl, LV_OBJ_FLAG_HIDDEN);

    s_home_focus_pill = lv_btn_create(parent);
    lv_obj_set_size(s_home_focus_pill, 108, 32);
    lv_obj_set_pos(s_home_focus_pill, 179, 26);
    lv_obj_set_style_radius(s_home_focus_pill, 16, 0);
    lv_obj_set_style_bg_color(s_home_focus_pill, th->surface, 0);
    lv_obj_set_style_bg_opa(s_home_focus_pill, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_home_focus_pill, 1, 0);
    lv_obj_set_style_border_opa(s_home_focus_pill, LV_OPA_60, 0);
    lv_obj_set_style_shadow_width(s_home_focus_pill, 0, 0);
    lv_obj_set_style_pad_all(s_home_focus_pill, 0, 0);
    lv_obj_add_flag(s_home_focus_pill, LV_OBJ_FLAG_EVENT_BUBBLE);
    orb_press_fx(s_home_focus_pill, 12);
    lv_obj_add_event_cb(s_home_focus_pill, on_home_focus_pill_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(s_home_focus_pill, LV_OBJ_FLAG_HIDDEN);

    s_home_focus_dot = lv_obj_create(s_home_focus_pill);
    lv_obj_set_size(s_home_focus_dot, 8, 8);
    lv_obj_align(s_home_focus_dot, LV_ALIGN_LEFT_MID, 14, 0);
    lv_obj_set_style_radius(s_home_focus_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_home_focus_dot, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_home_focus_dot, 0, 0);
    lv_obj_clear_flag(s_home_focus_dot, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    s_home_focus_lbl = lv_label_create(s_home_focus_pill);
    lv_label_set_text(s_home_focus_lbl, "25:00");
    lv_obj_set_style_text_font(s_home_focus_lbl, UI_FONT_AUX, 0);
    lv_obj_set_style_text_color(s_home_focus_lbl, th->label, 0);
    lv_obj_align(s_home_focus_lbl, LV_ALIGN_LEFT_MID, 30, 0);

    tick_home_focus_pill();
}

static void tick_home(void)
{
    face_tick(&s_home_ctx, s_face);
    tick_home_focus_pill();
}

/* ================= EDIT (Apple Watch face switcher) ================= */
static lv_obj_t *s_edit_frame = NULL;
static lv_obj_t *s_edit_prev_cont = NULL;
static lv_obj_t *s_edit_name_lbl = NULL;
static lv_obj_t *s_edit_dots[3] = {0};

static void edit_anim_x_cb(void *var, int32_t v)   { lv_obj_set_x((lv_obj_t *)var, (lv_coord_t)v); }
static void edit_anim_opa_cb(void *var, int32_t v) { lv_obj_set_style_opa((lv_obj_t *)var, (lv_opa_t)v, 0); }

static void edit_refresh_dots(void)
{
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    for (int i = 0; i < 3; i++) {
        if (!s_edit_dots[i]) continue;
        bool active = (i == (int)s_preview_face);
        lv_obj_set_size(s_edit_dots[i], active ? 18 : 6, 6);
        lv_obj_set_style_bg_color(s_edit_dots[i], active ? th->accent : th->muted, 0);
        lv_obj_set_style_bg_opa(s_edit_dots[i], active ? LV_OPA_COVER : LV_OPA_50, 0);
    }
}

static void edit_rebuild_preview(void)
{
    if (!s_edit_prev_cont) return;
    lv_obj_clean(s_edit_prev_cont);
    face_build(s_preview_face, s_edit_prev_cont, &s_prev_ctx);
    face_tick(&s_prev_ctx, s_preview_face);
    if (s_edit_name_lbl) {
        lv_label_set_text(s_edit_name_lbl, FACE_NAMES[s_preview_face]);
    }
    edit_refresh_dots();
}

void app_ui_pages_set_face(int face_idx)
{
    face_ensure_loaded();
    if (face_idx < 0) face_idx = 0;
    if (face_idx > 2) face_idx = 2;
    s_face = face_idx;
    s_preview_face = face_idx;
    face_save();
    bsp_haptic_play_async(HAP_SUCCESS);
    bsp_audio_play_success_async();
    app_ui_rebuild_home();
    if (s_edit_prev_cont) {
        edit_rebuild_preview();
    }
}

void app_ui_pages_edit_apply(void)
{
    if (!s_edit_prev_cont) return;
    s_face = s_preview_face;
    face_save();
    bsp_haptic_play_async(HAP_SUCCESS);
    bsp_audio_play_success_async();
    app_ui_rebuild_home();
    app_ui_nav_back_expand();
}

static void build_edit(lv_obj_t *parent)
{
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    face_ensure_loaded();
    s_preview_face = s_face;

    /* Sleek circular preview card bezel centered cleanly */
    lv_obj_t *frame = lv_obj_create(parent);
    s_edit_frame = frame;
    lv_obj_set_size(frame, PREVIEW_SIZE + 16, PREVIEW_SIZE + 16);
    lv_obj_set_pos(frame, (466 - (PREVIEW_SIZE + 16)) / 2, 80);
    lv_obj_set_style_radius(frame, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(frame, lv_color_hex(0x0A0A0C), 0);
    lv_obj_set_style_bg_opa(frame, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(frame, 3, 0);
    lv_obj_set_style_border_color(frame, th->accent, 0);
    lv_obj_set_style_border_opa(frame, LV_OPA_90, 0);
    lv_obj_set_style_shadow_width(frame, 0, 0);
    lv_obj_set_style_pad_all(frame, 0, 0);
    lv_obj_clear_flag(frame, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    s_edit_prev_cont = lv_obj_create(frame);
    lv_obj_remove_style_all(s_edit_prev_cont);
    lv_obj_set_size(s_edit_prev_cont, PREVIEW_SIZE, PREVIEW_SIZE);
    lv_obj_center(s_edit_prev_cont);
    lv_obj_clear_flag(s_edit_prev_cont, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    /* Face name below preview */
    s_edit_name_lbl = lv_label_create(parent);
    lv_obj_set_style_text_font(s_edit_name_lbl, UI_FONT_CN_BODY, 0);
    lv_obj_set_style_text_color(s_edit_name_lbl, th->label, 0);
    lv_obj_align(s_edit_name_lbl, LV_ALIGN_TOP_MID, 0, 354);

    /* 3 minimal pagination dots */
    lv_obj_t *dot_row = lv_obj_create(parent);
    lv_obj_remove_style_all(dot_row);
    lv_obj_set_size(dot_row, 84, 14);
    lv_obj_align(dot_row, LV_ALIGN_TOP_MID, 0, 398);
    lv_obj_set_flex_flow(dot_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(dot_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(dot_row, 8, 0);
    lv_obj_clear_flag(dot_row, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    for (int i = 0; i < 3; i++) {
        lv_obj_t *d = lv_obj_create(dot_row);
        lv_obj_set_size(d, 6, 6);
        lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(d, 0, 0);
        lv_obj_set_style_pad_all(d, 0, 0);
        lv_obj_clear_flag(d, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        s_edit_dots[i] = d;
    }

    edit_rebuild_preview();

    /* Fade in only the face name & pagination dots so the circular preview hands off
     * pixel-for-pixel from the shrunk HOME watch face with zero jump! */
    lv_anim_t ao;
    lv_anim_init(&ao);
    lv_anim_set_var(&ao, s_edit_name_lbl);
    lv_anim_set_exec_cb(&ao, edit_anim_opa_cb);
    lv_anim_set_values(&ao, 0, 255);
    lv_anim_set_time(&ao, 180);
    lv_anim_set_path_cb(&ao, lv_anim_path_ease_out);
    lv_anim_start(&ao);

    lv_anim_t ad;
    lv_anim_init(&ad);
    lv_anim_set_var(&ad, dot_row);
    lv_anim_set_exec_cb(&ad, edit_anim_opa_cb);
    lv_anim_set_values(&ad, 0, 255);
    lv_anim_set_time(&ad, 180);
    lv_anim_set_path_cb(&ad, lv_anim_path_ease_out);
    lv_anim_start(&ad);
}

static void tick_edit(void)
{
    face_tick(&s_prev_ctx, s_preview_face);
}

void app_ui_pages_edit_swipe(bool next)
{
    if (!s_edit_prev_cont) return;
    s_preview_face = next ? (s_preview_face + 1) % 3 : (s_preview_face + 2) % 3;
    edit_rebuild_preview();
    if (s_edit_frame) {
        int base_x = (466 - (PREVIEW_SIZE + 16)) / 2;
        lv_anim_del(s_edit_frame, edit_anim_x_cb);
        lv_anim_t ax;
        lv_anim_init(&ax);
        lv_anim_set_var(&ax, s_edit_frame);
        lv_anim_set_exec_cb(&ax, edit_anim_x_cb);
        lv_anim_set_values(&ax, base_x + (next ? 48 : -48), base_x);
        lv_anim_set_time(&ax, 190);
        lv_anim_set_path_cb(&ax, lv_anim_path_ease_out);
        lv_anim_start(&ax);
    }
}

/* ================= QUICK (Circular Native Arc Control Dial) ================= */

#define VOL_PILL_CX      233
#define VOL_PILL_CY      237
#define VOL_PILL_W       136
#define VOL_PILL_H       246
#define VOL_PILL_R       42
#define VOL_HOLD_PRE_MS  180
#define VOL_HOLD_POP_MS  360

static lv_obj_t *s_quick_parent = NULL;
static lv_obj_t *s_quick_wifi_btn = NULL;
static lv_obj_t *s_quick_wifi_icon = NULL;
static lv_obj_t *s_quick_wifi_sub = NULL;
static lv_obj_t *s_quick_mute_btn = NULL;
static lv_obj_t *s_quick_mute_icon = NULL;
static lv_obj_t *s_quick_mute_sub = NULL;
static lv_obj_t *s_quick_bright_lbl = NULL;
static lv_obj_t *s_quick_arc = NULL;
static uint8_t s_quick_vol_before_mute = 75;
static int s_quick_last_br_step;
static int s_quick_last_wifi;
static int s_quick_last_mute;
static bool s_quick_arc_armed = false;
static bool s_quick_arc_locked = false;
static int16_t s_quick_arc_sx = 0, s_quick_arc_sy = 0;
static float s_quick_arc_prev_deg = 0.0f;
static float s_quick_arc_val_f = 80.0f;

/* Apple Control Center Haptic-Touch Volume Capsule overlay */
static lv_obj_t *s_quick_vol_scrim = NULL;
static lv_obj_t *s_quick_vol_pill = NULL;
static lv_obj_t *s_quick_vol_fill = NULL;
static lv_obj_t *s_quick_vol_icon = NULL;
static lv_obj_t *s_quick_vol_pct_lbl = NULL;
static lv_obj_t *s_quick_vol_cap_lbl = NULL;
static lv_obj_t *s_quick_vol_hint_lbl = NULL;
static bool s_quick_vol_open = false;
static bool s_quick_vol_closing = false;
static bool s_quick_vol_hold_pressed = false;
static bool s_quick_vol_hold_pre = false;
static bool s_quick_vol_hold_fired = false;
static bool s_quick_vol_hold_moved = false;
static uint32_t s_quick_vol_hold_t0 = 0;
static int16_t s_quick_vol_hold_sx = 0, s_quick_vol_hold_sy = 0;
static bool s_quick_vol_drag_armed = false;
static bool s_quick_vol_drag_locked = false;
static int16_t s_quick_vol_drag_sx = 0, s_quick_vol_drag_sy = 0;
static int16_t s_quick_vol_drag_prev_y = 0;
static float s_quick_vol_val_f = 75.0f;
static float s_quick_vol_overscroll = 0.0f;
static int s_quick_vol_stretch = 0;
static int s_quick_vol_cur = 75;
static int s_quick_vol_last_step = -1;

bool app_ui_pages_quick_arc_active(void)
{
    return s_quick_arc_armed || s_quick_arc_locked ||
           s_quick_vol_open || s_quick_vol_hold_fired;
}

/* Pure circular ceramic orb toggle (122x122) for Control Dial & Radial Launcher. */
static lv_obj_t *radial_orb_btn(lv_obj_t *parent, int x, int y, int sz,
                                lv_color_t bg, lv_color_t fg,
                                const char *symbol, const char *caption,
                                lv_obj_t **icon_out, lv_obj_t **cap_out)
{
    lv_obj_t *b = lv_btn_create(parent);
    lv_obj_set_size(b, sz, sz);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(b, bg, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(b, 0, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_style_pad_all(b, 0, 0);
    lv_obj_add_flag(b, LV_OBJ_FLAG_EVENT_BUBBLE);
    orb_press_fx(b, sz / 2 - 14);

    if (symbol && symbol[0]) {
        lv_obj_t *ic = lv_label_create(b);
        lv_label_set_text(ic, symbol);
        lv_obj_set_style_text_font(ic, UI_FONT_TITLE, 0);
        lv_obj_set_style_text_color(ic, fg, 0);
        lv_obj_align(ic, LV_ALIGN_CENTER, 0, -15);
        if (icon_out) *icon_out = ic;
    }

    if (caption && caption[0]) {
        lv_obj_t *cap = lv_label_create(b);
        lv_label_set_text(cap, caption);
        lv_obj_set_style_text_font(cap, UI_FONT_CN_CAPTION, 0);
        lv_obj_set_style_text_color(cap, fg, 0);
        lv_obj_align(cap, LV_ALIGN_CENTER, 0, 22);
        if (cap_out) *cap_out = cap;
    }
    return b;
}

static void on_quick_wifi_clicked(lv_event_t *e)
{
    (void)e;
    app_ui_nav_go(APP_UI_PAGE_WIFI, NULL);
}

static void quick_refresh_wifi(void)
{
    if (!s_quick_wifi_btn || !s_quick_wifi_icon || !s_quick_wifi_sub) return;
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    bsp_wifi_time_status_t wt = {0};
    bsp_wifi_time_get_status(&wt);
    if ((int)wt.state == s_quick_last_wifi) return;
    s_quick_last_wifi = wt.state;
    bool active = (wt.state == BSP_WIFI_STATE_CONNECTED || wt.state == BSP_WIFI_STATE_PORTAL);
    lv_obj_set_style_bg_color(s_quick_wifi_btn, active ? th->blue : th->surface, 0);
    lv_obj_set_style_text_color(s_quick_wifi_icon, active ? th->on_blue : th->label, 0);
    const char *cap = (wt.state == BSP_WIFI_STATE_PORTAL) ? "配网中"
                    : (wt.state == BSP_WIFI_STATE_CONNECTED) ? "已连接"
                    : (wt.state == BSP_WIFI_STATE_CONNECTING) ? "连接中"
                    : "Wi-Fi";
    if (strcmp(lv_label_get_text(s_quick_wifi_sub), cap) != 0) {
        lv_label_set_text(s_quick_wifi_sub, cap);
    }
    lv_obj_set_style_text_color(s_quick_wifi_sub, active ? th->on_blue : th->muted, 0);
}

static void quick_refresh_sound(void)
{
    bsp_audio_status_t au = {0};
    bsp_audio_get_status(&au);
    int vol = (int)au.volume;
    if (!s_quick_mute_btn || s_quick_last_mute == vol) return;
    s_quick_last_mute = vol;
    bool muted = (vol == 0);
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    lv_color_t fg = muted ? th->on_accent : th->label;
    lv_obj_set_style_bg_color(s_quick_mute_btn, muted ? th->accent : th->surface, 0);
    lv_label_set_text(s_quick_mute_icon, muted ? LV_SYMBOL_MUTE : LV_SYMBOL_VOLUME_MAX);
    if (muted) {
        lv_label_set_text(s_quick_mute_sub, "已静音");
    } else {
        lv_label_set_text_fmt(s_quick_mute_sub, "音量 %d%%", vol);
    }
    lv_obj_set_style_text_color(s_quick_mute_icon, fg, 0);
    lv_obj_set_style_text_color(s_quick_mute_sub, muted ? th->on_accent : th->muted, 0);
}

static void quick_vol_overlay_close_now(void);
static void quick_vol_overlay_close(void);
static void quick_vol_overlay_open(void);

static void quick_vol_update_visuals(int vol, int pill_h)
{
    vol = LV_CLAMP(0, vol, 100);
    s_quick_vol_cur = vol;
    if (pill_h < 1) pill_h = VOL_PILL_H;

    bool dark = app_ui_is_dark();
    const app_ui_theme_t *th = app_ui_theme_get(dark);

    if (s_quick_vol_fill) {
        if (vol <= 0) {
            lv_obj_add_flag(s_quick_vol_fill, LV_OBJ_FLAG_HIDDEN);
        } else {
            int fh = (pill_h * vol + 50) / 100;
            if (fh < 4) fh = 4;
            if (fh > pill_h) fh = pill_h;
            lv_obj_clear_flag(s_quick_vol_fill, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_height(s_quick_vol_fill, (lv_coord_t)fh);
        }
    }
    if (s_quick_vol_icon) {
        const char *sym = (vol == 0) ? LV_SYMBOL_MUTE
                        : (vol <= 50) ? LV_SYMBOL_VOLUME_MID
                        : LV_SYMBOL_VOLUME_MAX;
        if (strcmp(lv_label_get_text(s_quick_vol_icon), sym) != 0) {
            lv_label_set_text(s_quick_vol_icon, sym);
        }
        bool covered = (vol >= 18);
        lv_color_t ic_col = covered ? (dark ? lv_color_hex(0x111116) : th->on_accent)
                                    : (vol == 0 ? th->muted : th->label);
        lv_obj_set_style_text_color(s_quick_vol_icon, ic_col, 0);
    }
    if (s_quick_vol_pct_lbl) {
        lv_label_set_text_fmt(s_quick_vol_pct_lbl, "%d%%", vol);
    }
    if (s_quick_vol_cap_lbl) {
        const char *cap = (vol == 0) ? "已静音" : "媒体音量";
        if (strcmp(lv_label_get_text(s_quick_vol_cap_lbl), cap) != 0) {
            lv_label_set_text(s_quick_vol_cap_lbl, cap);
        }
        lv_obj_set_style_text_color(s_quick_vol_cap_lbl, vol == 0 ? th->accent : th->muted, 0);
    }
    if (s_quick_vol_hint_lbl) {
        if (app_ui_aura_is_active()) lv_obj_add_flag(s_quick_vol_hint_lbl, LV_OBJ_FLAG_HIDDEN);
        else                         lv_obj_clear_flag(s_quick_vol_hint_lbl, LV_OBJ_FLAG_HIDDEN);
    }
}

static void quick_vol_apply(int value, bool with_feedback)
{
    value = LV_CLAMP(0, value, 100);
    if (value > 0) s_quick_vol_before_mute = (uint8_t)value;
    bsp_audio_set_volume((uint8_t)value);
    quick_refresh_sound();

    int pill_h = s_quick_vol_pill ? lv_obj_get_height(s_quick_vol_pill) : VOL_PILL_H;
    quick_vol_update_visuals(value, pill_h);

    if (with_feedback) {
        int step = (value == 0) ? 0 : (value == 100) ? 21 : (1 + (value - 1) / 5);
        if (step != s_quick_vol_last_step) {
            s_quick_vol_last_step = step;
            if (value == 0 || value == 100) {
                bsp_haptic_play_async(HAP_CONFIRM);
                if (value == 100) bsp_audio_play_bound_async();
            } else {
                bsp_haptic_play_async(HAP_SELECTION);
                bsp_audio_play_tick_async();
            }
        }
    }
}

static void quick_vol_apply_stretch(int stretch_px)
{
    stretch_px = LV_CLAMP(-12, stretch_px, 12);
    s_quick_vol_stretch = stretch_px;
    if (!s_quick_vol_pill) return;
    int abs_s = stretch_px < 0 ? -stretch_px : stretch_px;
    int w = VOL_PILL_W - (abs_s / 2);
    int h = VOL_PILL_H + abs_s;
    int x = VOL_PILL_CX - w / 2;
    /* Anchor opposite end while pulling past 0% or 100% (authentic iOS rubber-band) */
    int y_off = (stretch_px > 0) ? -(abs_s * 3 / 4) : -(abs_s / 4);
    int y = (VOL_PILL_CY - VOL_PILL_H / 2) + y_off;
    lv_obj_set_pos(s_quick_vol_pill, (lv_coord_t)x, (lv_coord_t)y);
    lv_obj_set_size(s_quick_vol_pill, (lv_coord_t)w, (lv_coord_t)h);
    quick_vol_update_visuals(s_quick_vol_cur, h);
}

static void vol_anim_stretch_cb(void *var, int32_t v)
{
    (void)var;
    quick_vol_apply_stretch((int)v);
}

static void quick_vol_release_stretch(void)
{
    s_quick_vol_overscroll = 0.0f;
    if (!s_quick_vol_pill || s_quick_vol_stretch == 0) return;
    lv_anim_del(s_quick_vol_pill, vol_anim_stretch_cb);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_quick_vol_pill);
    lv_anim_set_exec_cb(&a, vol_anim_stretch_cb);
    lv_anim_set_values(&a, s_quick_vol_stretch, 0);
    lv_anim_set_time(&a, 180);
    lv_anim_set_path_cb(&a, lv_anim_path_overshoot);
    lv_anim_start(&a);
}

static void vol_anim_open_cb(void *var, int32_t v)
{
    (void)var;
    if (!s_quick_vol_pill) return;
    int w = 104 + ((VOL_PILL_W - 104) * (int)v) / 256;
    int h = 188 + ((VOL_PILL_H - 188) * (int)v) / 256;
    if (w < 64) w = 64;
    if (h < 100) h = 100;
    lv_obj_set_pos(s_quick_vol_pill, (lv_coord_t)(VOL_PILL_CX - w / 2),
                   (lv_coord_t)(VOL_PILL_CY - h / 2));
    lv_obj_set_size(s_quick_vol_pill, (lv_coord_t)w, (lv_coord_t)h);
    quick_vol_update_visuals(s_quick_vol_cur, h);
}

static void vol_anim_scrim_cb(void *var, int32_t v)
{
    (void)var;
    int opa = LV_CLAMP(0, (int)v, 255);
    if (s_quick_vol_scrim) {
        lv_obj_set_style_bg_opa(s_quick_vol_scrim, (lv_opa_t)((opa * 232) / 255), 0);
    }
    if (s_quick_vol_pct_lbl) {
        lv_obj_set_style_text_opa(s_quick_vol_pct_lbl, (lv_opa_t)opa, 0);
    }
    if (s_quick_vol_cap_lbl) {
        lv_obj_set_style_text_opa(s_quick_vol_cap_lbl, (lv_opa_t)opa, 0);
    }
    if (s_quick_vol_hint_lbl) {
        lv_obj_set_style_text_opa(s_quick_vol_hint_lbl, (lv_opa_t)((opa * 155) / 255), 0);
    }
}

static void vol_anim_close_ready_cb(lv_anim_t *a)
{
    (void)a;
    quick_vol_overlay_close_now();
}

static void vol_anim_level_cb(void *var, int32_t v)
{
    (void)var;
    if (!s_quick_vol_pill || s_quick_vol_drag_locked || s_quick_vol_hold_fired) return;
    s_quick_vol_val_f = (float)v;
    quick_vol_apply((int)v, false);
}

static void quick_vol_clear_ptrs(void)
{
    s_quick_vol_scrim = NULL;
    s_quick_vol_pill = NULL;
    s_quick_vol_fill = NULL;
    s_quick_vol_icon = NULL;
    s_quick_vol_pct_lbl = NULL;
    s_quick_vol_cap_lbl = NULL;
    s_quick_vol_hint_lbl = NULL;
    s_quick_vol_open = false;
    s_quick_vol_closing = false;
    s_quick_vol_drag_armed = false;
    s_quick_vol_drag_locked = false;
    s_quick_vol_overscroll = 0.0f;
    s_quick_vol_stretch = 0;
}

static void quick_vol_overlay_close_now(void)
{
    if (s_quick_vol_scrim) lv_anim_del(s_quick_vol_scrim, NULL);
    if (s_quick_vol_pill)  lv_anim_del(s_quick_vol_pill, NULL);
    if (s_quick_vol_fill)  lv_anim_del(s_quick_vol_fill, NULL);
    if (s_quick_vol_scrim) {
        lv_obj_del(s_quick_vol_scrim);
    }
    quick_vol_clear_ptrs();
}

static void quick_vol_overlay_close(void)
{
    if (!s_quick_vol_scrim || s_quick_vol_closing) return;
    s_quick_vol_closing = true;
    s_quick_vol_open = false;
    s_quick_vol_drag_armed = false;
    s_quick_vol_drag_locked = false;
    lv_obj_clear_flag(s_quick_vol_scrim, LV_OBJ_FLAG_CLICKABLE);
    lv_anim_del(s_quick_vol_scrim, NULL);
    lv_anim_del(s_quick_vol_pill, NULL);
    lv_anim_del(s_quick_vol_fill, NULL);

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_quick_vol_scrim);
    lv_anim_set_exec_cb(&a, vol_anim_scrim_cb);
    lv_anim_set_values(&a, 255, 0);
    lv_anim_set_time(&a, 140);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_ready_cb(&a, vol_anim_close_ready_cb);
    lv_anim_start(&a);

    if (s_quick_vol_pill) {
        lv_anim_t ap;
        lv_anim_init(&ap);
        lv_anim_set_var(&ap, s_quick_vol_pill);
        lv_anim_set_exec_cb(&ap, vol_anim_open_cb);
        lv_anim_set_values(&ap, 256, 0);
        lv_anim_set_time(&ap, 130);
        lv_anim_set_path_cb(&ap, lv_anim_path_ease_in);
        lv_anim_start(&ap);
    }
}

static void quick_vol_drag_step(int16_t cur_y)
{
    if (!s_quick_vol_pill) return;
    int dy = (int)cur_y - (int)s_quick_vol_drag_prev_y;
    s_quick_vol_drag_prev_y = cur_y;
    if (dy == 0) return;

    /* Interrupt open/stretch/level anims once user actively drags */
    if (lv_anim_get(s_quick_vol_pill, vol_anim_open_cb)) {
        lv_anim_del(s_quick_vol_pill, vol_anim_open_cb);
        quick_vol_apply_stretch(0);
    }
    if (lv_anim_get(s_quick_vol_pill, vol_anim_stretch_cb)) {
        lv_anim_del(s_quick_vol_pill, vol_anim_stretch_cb);
    }
    if (s_quick_vol_fill && lv_anim_get(s_quick_vol_fill, vol_anim_level_cb)) {
        lv_anim_del(s_quick_vol_fill, vol_anim_level_cb);
    }

    /* 210px vertical travel covers full 0%..100% smoothly (up = louder, down = quieter) */
    float dv = -(float)dy * (100.0f / 210.0f);
    float next = s_quick_vol_val_f + dv;
    if (next > 100.0f) {
        s_quick_vol_overscroll += (next - 100.0f) * 0.45f;
        if (s_quick_vol_overscroll > 24.0f) s_quick_vol_overscroll = 24.0f;
        next = 100.0f;
    } else if (next < 0.0f) {
        s_quick_vol_overscroll += next * 0.45f;
        if (s_quick_vol_overscroll < -24.0f) s_quick_vol_overscroll = -24.0f;
        next = 0.0f;
    } else {
        /* Relax elastic overscroll back toward zero when dragging inward */
        s_quick_vol_overscroll *= 0.5f;
        if (fabsf(s_quick_vol_overscroll) < 0.5f) s_quick_vol_overscroll = 0.0f;
    }

    s_quick_vol_val_f = next;
    int target_stretch = (int)lroundf(s_quick_vol_overscroll * 0.5f);
    if (target_stretch != s_quick_vol_stretch) {
        quick_vol_apply_stretch(target_stretch);
    }
    quick_vol_apply((int)lroundf(s_quick_vol_val_f), true);
}

static void on_quick_vol_scrim_touch(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_get_act();
    if (!indev || s_quick_vol_closing) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);

    if (code == LV_EVENT_PRESSED) {
        s_quick_vol_drag_sx = p.x;
        s_quick_vol_drag_sy = p.y;
        s_quick_vol_drag_prev_y = p.y;
        s_quick_vol_drag_locked = false;
        s_quick_vol_overscroll = 0.0f;
        /* Generous hit zone around the 136x246 center capsule */
        s_quick_vol_drag_armed = (p.x >= 115 && p.x <= 351 && p.y >= 90 && p.y <= 380);
        if (s_quick_vol_drag_armed) {
            bsp_audio_status_t au = {0};
            bsp_audio_get_status(&au);
            s_quick_vol_val_f = (float)au.volume;
            s_quick_vol_last_step = (au.volume == 0) ? 0
                                  : (au.volume == 100) ? 21
                                  : (1 + (au.volume - 1) / 5);
        }
    } else if (code == LV_EVENT_PRESSING) {
        if (!s_quick_vol_drag_armed && !s_quick_vol_drag_locked) return;
        int mdx = p.x - s_quick_vol_drag_sx;
        int mdy = p.y - s_quick_vol_drag_sy;
        int amdx = mdx < 0 ? -mdx : mdx;
        int amdy = mdy < 0 ? -mdy : mdy;
        if (!s_quick_vol_drag_locked) {
            if (amdy < 6 && amdx < 10) return;
            if (amdy >= amdx || amdy >= 8) {
                s_quick_vol_drag_locked = true;
                s_quick_vol_drag_prev_y = p.y;
            } else {
                return;
            }
        }
        quick_vol_drag_step(p.y);
    } else if (code == LV_EVENT_RELEASED) {
        if (s_quick_vol_drag_locked) {
            s_quick_vol_drag_locked = false;
            s_quick_vol_drag_armed = false;
            quick_vol_release_stretch();
            return;
        }
        int mdx = p.x - s_quick_vol_drag_sx;
        int mdy = p.y - s_quick_vol_drag_sy;
        int dist = (mdx < 0 ? -mdx : mdx) + (mdy < 0 ? -mdy : mdy);
        bool was_armed = s_quick_vol_drag_armed;
        s_quick_vol_drag_armed = false;

        /* Tap on bottom speaker icon inside the capsule -> toggle mute smoothly */
        if (was_armed && dist < 24 &&
            p.x >= (VOL_PILL_CX - VOL_PILL_W / 2) && p.x <= (VOL_PILL_CX + VOL_PILL_W / 2) &&
            p.y >= 286 && p.y <= (VOL_PILL_CY + VOL_PILL_H / 2 + 8)) {
            bsp_haptic_play_async(HAP_TAP);
            bsp_audio_status_t au = {0};
            bsp_audio_get_status(&au);
            int cur = (int)au.volume;
            if (cur > 0) s_quick_vol_before_mute = (uint8_t)cur;
            int target = cur > 0 ? 0 : (int)s_quick_vol_before_mute;
            if (s_quick_vol_fill) {
                lv_anim_del(s_quick_vol_fill, vol_anim_level_cb);
                lv_anim_t a;
                lv_anim_init(&a);
                lv_anim_set_var(&a, s_quick_vol_fill);
                lv_anim_set_exec_cb(&a, vol_anim_level_cb);
                lv_anim_set_values(&a, cur, target);
                lv_anim_set_time(&a, 220);
                lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
                lv_anim_start(&a);
            } else {
                quick_vol_apply(target, false);
            }
            return;
        }

        /* Tap or swipe outside the capsule -> dismiss smoothly back to Control Center */
        bool inside_pill = (p.x >= (VOL_PILL_CX - VOL_PILL_W / 2 - 12) &&
                            p.x <= (VOL_PILL_CX + VOL_PILL_W / 2 + 12) &&
                            p.y >= (VOL_PILL_CY - VOL_PILL_H / 2 - 12) &&
                            p.y <= (VOL_PILL_CY + VOL_PILL_H / 2 + 12));
        if (!inside_pill || !was_armed) {
            bsp_haptic_play_async(HAP_TAP);
            quick_vol_overlay_close();
        }
    } else if (code == LV_EVENT_PRESS_LOST) {
        s_quick_vol_drag_armed = false;
        s_quick_vol_drag_locked = false;
        quick_vol_release_stretch();
    }
}

static void quick_vol_overlay_open(void)
{
    if (!s_quick_parent) return;
    if (s_quick_vol_open && !s_quick_vol_closing && s_quick_vol_scrim) return;
    if (s_quick_vol_scrim) quick_vol_overlay_close_now();

    bool dark = app_ui_is_dark();
    const app_ui_theme_t *th = app_ui_theme_get(dark);
    bsp_audio_status_t au = {0};
    bsp_audio_get_status(&au);
    s_quick_vol_cur = (int)au.volume;
    s_quick_vol_val_f = (float)au.volume;
    s_quick_vol_last_step = (au.volume == 0) ? 0
                          : (au.volume == 100) ? 21
                          : (1 + (au.volume - 1) / 5);
    s_quick_vol_overscroll = 0.0f;
    s_quick_vol_stretch = 0;

    /* 1. Full-screen frosted focus backdrop */
    s_quick_vol_scrim = lv_obj_create(s_quick_parent);
    lv_obj_remove_style_all(s_quick_vol_scrim);
    lv_obj_set_size(s_quick_vol_scrim, 466, 466);
    lv_obj_set_pos(s_quick_vol_scrim, 0, 0);
    lv_obj_set_style_bg_color(s_quick_vol_scrim, dark ? lv_color_hex(0x000000) : th->bg, 0);
    lv_obj_set_style_bg_opa(s_quick_vol_scrim, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(s_quick_vol_scrim, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_clear_flag(s_quick_vol_scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_quick_vol_scrim, on_quick_vol_scrim_touch, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_quick_vol_scrim, on_quick_vol_scrim_touch, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_quick_vol_scrim, on_quick_vol_scrim_touch, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_quick_vol_scrim, on_quick_vol_scrim_touch, LV_EVENT_PRESS_LOST, NULL);

    /* 2. Top focal percentage readout + live status caption */
    s_quick_vol_pct_lbl = lv_label_create(s_quick_vol_scrim);
    lv_obj_set_style_text_font(s_quick_vol_pct_lbl, UI_FONT_TIME, 0);
    lv_obj_set_style_text_color(s_quick_vol_pct_lbl, th->label, 0);
    lv_obj_set_style_text_opa(s_quick_vol_pct_lbl, LV_OPA_TRANSP, 0);
    lv_label_set_text_fmt(s_quick_vol_pct_lbl, "%d%%", s_quick_vol_cur);
    lv_obj_align(s_quick_vol_pct_lbl, LV_ALIGN_TOP_MID, 0, 26);
    lv_obj_clear_flag(s_quick_vol_pct_lbl, LV_OBJ_FLAG_CLICKABLE);

    s_quick_vol_cap_lbl = lv_label_create(s_quick_vol_scrim);
    lv_obj_set_style_text_font(s_quick_vol_cap_lbl, UI_FONT_CN_CAPTION, 0);
    lv_obj_set_style_text_color(s_quick_vol_cap_lbl, th->muted, 0);
    lv_obj_set_style_text_opa(s_quick_vol_cap_lbl, LV_OPA_TRANSP, 0);
    lv_label_set_text(s_quick_vol_cap_lbl, s_quick_vol_cur == 0 ? "已静音" : "媒体音量");
    lv_obj_align(s_quick_vol_cap_lbl, LV_ALIGN_TOP_MID, 0, 78);
    lv_obj_clear_flag(s_quick_vol_cap_lbl, LV_OBJ_FLAG_CLICKABLE);

    /* 3. Iconic Apple Control Center vertical liquid capsule (clip_corner hugs r=42!) */
    s_quick_vol_pill = lv_obj_create(s_quick_vol_scrim);
    lv_obj_remove_style_all(s_quick_vol_pill);
    lv_obj_set_size(s_quick_vol_pill, 104, 188);
    lv_obj_set_pos(s_quick_vol_pill, VOL_PILL_CX - 52, VOL_PILL_CY - 94);
    lv_obj_set_style_radius(s_quick_vol_pill, VOL_PILL_R, 0);
    lv_obj_set_style_clip_corner(s_quick_vol_pill, true, 0);
    lv_obj_set_style_bg_color(s_quick_vol_pill, dark ? lv_color_hex(0x1E1E22) : th->surface_dim, 0);
    lv_obj_set_style_bg_opa(s_quick_vol_pill, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_quick_vol_pill, 1, 0);
    lv_obj_set_style_border_color(s_quick_vol_pill, th->separator, 0);
    lv_obj_set_style_border_opa(s_quick_vol_pill, LV_OPA_70, 0);
    lv_obj_set_style_border_post(s_quick_vol_pill, true, 0);
    lv_obj_clear_flag(s_quick_vol_pill, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    /* Bottom-up luminous liquid fill bar */
    s_quick_vol_fill = lv_obj_create(s_quick_vol_pill);
    lv_obj_remove_style_all(s_quick_vol_fill);
    lv_obj_set_width(s_quick_vol_fill, LV_PCT(100));
    lv_obj_set_height(s_quick_vol_fill, 0);
    lv_obj_align(s_quick_vol_fill, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(s_quick_vol_fill, dark ? lv_color_hex(0xFFFFFF) : th->accent, 0);
    lv_obj_set_style_bg_opa(s_quick_vol_fill, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_quick_vol_fill, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    /* Adaptive bottom speaker icon (flips ink dark/light automatically across fill line) */
    s_quick_vol_icon = lv_label_create(s_quick_vol_pill);
    lv_obj_set_style_text_font(s_quick_vol_icon, UI_FONT_TITLE, 0);
    lv_label_set_text(s_quick_vol_icon, LV_SYMBOL_VOLUME_MAX);
    lv_obj_align(s_quick_vol_icon, LV_ALIGN_BOTTOM_MID, 0, -24);
    lv_obj_clear_flag(s_quick_vol_icon, LV_OBJ_FLAG_CLICKABLE);

    /* 4. Subtle bottom dismiss hint (hidden while floating AI Aura pill occupies y=372) */
    s_quick_vol_hint_lbl = lv_label_create(s_quick_vol_scrim);
    lv_obj_set_style_text_font(s_quick_vol_hint_lbl, UI_FONT_CN_CAPTION, 0);
    lv_obj_set_style_text_color(s_quick_vol_hint_lbl, th->muted, 0);
    lv_obj_set_style_text_opa(s_quick_vol_hint_lbl, LV_OPA_TRANSP, 0);
    lv_label_set_text(s_quick_vol_hint_lbl, "轻点空白处返回");
    lv_obj_align(s_quick_vol_hint_lbl, LV_ALIGN_TOP_MID, 0, 376);
    lv_obj_clear_flag(s_quick_vol_hint_lbl, LV_OBJ_FLAG_CLICKABLE);

    s_quick_vol_open = true;
    s_quick_vol_closing = false;
    quick_vol_update_visuals(s_quick_vol_cur, 188);

    /* Spring-open animation (scrim fade + capsule overshoot pop) */
    lv_anim_t as;
    lv_anim_init(&as);
    lv_anim_set_var(&as, s_quick_vol_scrim);
    lv_anim_set_exec_cb(&as, vol_anim_scrim_cb);
    lv_anim_set_values(&as, 0, 255);
    lv_anim_set_time(&as, 180);
    lv_anim_set_path_cb(&as, lv_anim_path_ease_out);
    lv_anim_start(&as);

    lv_anim_t ap;
    lv_anim_init(&ap);
    lv_anim_set_var(&ap, s_quick_vol_pill);
    lv_anim_set_exec_cb(&ap, vol_anim_open_cb);
    lv_anim_set_values(&ap, 0, 256);
    lv_anim_set_time(&ap, 220);
    lv_anim_set_path_cb(&ap, lv_anim_path_overshoot);
    lv_anim_start(&ap);
}

/* Volume orb interaction:
 * - Short tap (<360ms): toggle mute / unmute with crisp HAP_TAP
 * - Long press (>=360ms): Apple Haptic Touch pop -> open vertical liquid volume capsule,
 *   and seamlessly support continuous hold-and-slide without lifting finger! */
static void on_quick_mute_touch(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_get_act();
    if (!indev) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);

    if (code == LV_EVENT_PRESSED) {
        s_quick_vol_hold_pressed = true;
        s_quick_vol_hold_pre = false;
        s_quick_vol_hold_fired = false;
        s_quick_vol_hold_moved = false;
        s_quick_vol_hold_t0 = lv_tick_get();
        s_quick_vol_hold_sx = p.x;
        s_quick_vol_hold_sy = p.y;
    } else if (code == LV_EVENT_PRESSING) {
        if (!s_quick_vol_hold_pressed) return;
        if (s_quick_vol_hold_fired) {
            /* Seamless one-motion Apple Control Center hold-and-slide! */
            quick_vol_drag_step(p.y);
            return;
        }
        int dx = p.x - s_quick_vol_hold_sx;
        int dy = p.y - s_quick_vol_hold_sy;
        int adx = dx < 0 ? -dx : dx;
        int ady = dy < 0 ? -dy : dy;
        int dist = adx > ady ? adx : ady;
        if (dist > 22) {
            s_quick_vol_hold_moved = true;
            return;
        }
        if (s_quick_vol_hold_moved) return;

        uint32_t dt = lv_tick_get() - s_quick_vol_hold_t0;
        if (!s_quick_vol_hold_pre && dt >= VOL_HOLD_PRE_MS) {
            s_quick_vol_hold_pre = true;
            bsp_haptic_play_async(HAP_SELECTION);
        }
        if (dt >= VOL_HOLD_POP_MS) {
            s_quick_vol_hold_fired = true;
            s_quick_vol_drag_prev_y = p.y;
            bsp_haptic_play_async(HAP_CONFIRM);
            bsp_audio_play_press_async();
            quick_vol_overlay_open();
        }
    } else if (code == LV_EVENT_RELEASED) {
        if (!s_quick_vol_hold_pressed) return;
        s_quick_vol_hold_pressed = false;
        if (s_quick_vol_hold_fired) {
            s_quick_vol_hold_fired = false;
            quick_vol_release_stretch();
            return;
        }
        int dx = p.x - s_quick_vol_hold_sx;
        int dy = p.y - s_quick_vol_hold_sy;
        int adx = dx < 0 ? -dx : dx;
        int ady = dy < 0 ? -dy : dy;
        if (!s_quick_vol_hold_moved && adx <= 26 && ady <= 26) {
            bsp_haptic_play_async(HAP_TAP);
            bsp_audio_status_t au = {0};
            bsp_audio_get_status(&au);
            if (au.volume) s_quick_vol_before_mute = au.volume;
            bsp_audio_set_volume(au.volume ? 0 : s_quick_vol_before_mute);
            quick_refresh_sound();
        }
    } else if (code == LV_EVENT_PRESS_LOST) {
        s_quick_vol_hold_pressed = false;
        if (s_quick_vol_hold_fired) {
            s_quick_vol_hold_fired = false;
            quick_vol_release_stretch();
        }
    }
}

static void quick_apply_brightness(int value)
{
    value = LV_CLAMP(10, value, 100);
    if (s_quick_arc) lv_arc_set_value(s_quick_arc, value);
    bsp_display_set_brightness((uint8_t)value);
    app_ui_notify_brightness((uint8_t)value);

    int step = (value == 10) ? 1 : value / 5;
    if (step != s_quick_last_br_step) {
        s_quick_last_br_step = step;
        if (value == 10 || value == 100) {
            bsp_haptic_play_async(HAP_CONFIRM);
            bsp_audio_play_bound_async();
        } else {
            bsp_haptic_play_async(HAP_SELECTION);
            bsp_audio_play_tick_async();
        }
    }

    if (s_quick_bright_lbl) {
        lv_label_set_text_fmt(s_quick_bright_lbl, "%d%%", value);
    }
}

/* Conflict-free upper-arch brightness touch arbiter:
 * - Zero tap-to-jump on PRESSED (must drag >= 10px tangentially on the upper arch!)
 * - Lower half of the dial (y > 250) is 100% reserved for Swipe-Up to dismiss,
 *   so closing the panel can NEVER accidentally nudge brightness.
 * - Uses smooth relative angular delta so brightness glides 1:1 from its current value. */
static void on_quick_arc_touch(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_get_act();
    if (!indev) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);

    float dx = (float)p.x - 233.0f;
    float dy = (float)p.y - 233.0f;
    float r = hypotf(dx, dy);

    if (code == LV_EVENT_PRESSED) {
        s_quick_arc_locked = false;
        /* Arm only on upper 3/5 perimeter arch (y <= 280, r >= 130);
         * middle band (280..312) is a neutral anti-misfire buffer;
         * bottom 1/3 (y >= 312) is dedicated to Swipe-Up exit. */
        if (p.y <= 280 && r >= 130.0f) {
            s_quick_arc_armed = true;
            s_quick_arc_sx = p.x;
            s_quick_arc_sy = p.y;
            s_quick_arc_prev_deg = atan2f(dy, dx) * 57.2957795f;
            s_quick_arc_val_f = (float)(s_quick_arc ? lv_arc_get_value(s_quick_arc)
                                                    : bsp_display_get_brightness());
        } else {
            s_quick_arc_armed = false;
        }
    } else if (code == LV_EVENT_PRESSING) {
        if (!s_quick_arc_armed && !s_quick_arc_locked) return;
        int mdx = p.x - s_quick_arc_sx;
        int mdy = p.y - s_quick_arc_sy;
        int amdx = mdx < 0 ? -mdx : mdx;
        int amdy = mdy < 0 ? -mdy : mdy;

        if (!s_quick_arc_locked) {
            if (amdx < 8 && amdy < 8) return;
            s_quick_arc_locked = true;
            s_quick_arc_prev_deg = atan2f(dy, dx) * 57.2957795f;
            return;
        }

        if (r < 55.0f) return;
        float deg = atan2f(dy, dx) * 57.2957795f;
        float delta = deg - s_quick_arc_prev_deg;
        if (delta > 180.0f)  delta -= 360.0f;
        if (delta < -180.0f) delta += 360.0f;
        s_quick_arc_prev_deg = deg;

        /* 204-deg clockwise sweep across top 3/5 arch = full 90% span (10%..100%) */
        s_quick_arc_val_f += delta * (90.0f / 192.0f);
        if (s_quick_arc_val_f < 10.0f)  s_quick_arc_val_f = 10.0f;
        if (s_quick_arc_val_f > 100.0f) s_quick_arc_val_f = 100.0f;
        quick_apply_brightness((int)lroundf(s_quick_arc_val_f));
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_quick_arc_armed = false;
        s_quick_arc_locked = false;
    }
}

static void quick_ai_bright_anim_cb(void *var, int32_t v)
{
    (void)var;
    if (!s_quick_arc || s_quick_arc_locked) return;
    s_quick_arc_val_f = (float)v;
    quick_apply_brightness((int)v);
}

void app_ui_pages_quick_animate_brightness(int target_pct)
{
    target_pct = LV_CLAMP(10, target_pct, 100);
    if (s_quick_vol_scrim) {
        quick_vol_overlay_close_now();
    }
    if (!s_quick_arc) {
        bsp_display_set_brightness((uint8_t)target_pct);
        app_ui_notify_brightness((uint8_t)target_pct);
        return;
    }
    int cur = lv_arc_get_value(s_quick_arc);
    lv_anim_del(s_quick_arc, quick_ai_bright_anim_cb);
    if (cur == target_pct) {
        quick_apply_brightness(target_pct);
        return;
    }
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_quick_arc);
    lv_anim_set_exec_cb(&a, quick_ai_bright_anim_cb);
    lv_anim_set_values(&a, cur, target_pct);
    lv_anim_set_time(&a, 280);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);
}

void app_ui_pages_quick_animate_volume(int target_pct)
{
    target_pct = LV_CLAMP(0, target_pct, 100);
    if (!s_quick_parent) {
        if (target_pct > 0) s_quick_vol_before_mute = (uint8_t)target_pct;
        bsp_audio_set_volume((uint8_t)target_pct);
        return;
    }
    bsp_audio_status_t au = {0};
    bsp_audio_get_status(&au);
    int cur = (int)au.volume;
    quick_vol_overlay_open();
    if (!s_quick_vol_fill || cur == target_pct) {
        s_quick_vol_val_f = (float)target_pct;
        quick_vol_apply(target_pct, false);
        return;
    }
    lv_anim_del(s_quick_vol_fill, vol_anim_level_cb);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_quick_vol_fill);
    lv_anim_set_exec_cb(&a, vol_anim_level_cb);
    lv_anim_set_values(&a, cur, target_pct);
    lv_anim_set_time(&a, 300);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);
}

void app_ui_pages_quick_sync_volume(void)
{
    s_quick_last_mute = -1;
    quick_refresh_sound();
}

static void tick_quick(void)
{
    quick_refresh_wifi();
    quick_refresh_sound();
    if (s_quick_vol_open && !s_quick_vol_closing &&
        !s_quick_vol_drag_locked && !s_quick_vol_hold_fired &&
        (!s_quick_vol_fill || !lv_anim_get(s_quick_vol_fill, vol_anim_level_cb))) {
        bsp_audio_status_t au = {0};
        bsp_audio_get_status(&au);
        if ((int)au.volume != s_quick_vol_cur) {
            s_quick_vol_val_f = (float)au.volume;
            int ph = s_quick_vol_pill ? lv_obj_get_height(s_quick_vol_pill) : VOL_PILL_H;
            quick_vol_update_visuals((int)au.volume, ph);
        } else if (s_quick_vol_hint_lbl) {
            if (app_ui_aura_is_active()) lv_obj_add_flag(s_quick_vol_hint_lbl, LV_OBJ_FLAG_HIDDEN);
            else                         lv_obj_clear_flag(s_quick_vol_hint_lbl, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (s_quick_arc && !s_quick_arc_locked && !lv_anim_get(s_quick_arc, quick_ai_bright_anim_cb)) {
        int br = LV_CLAMP(10, (int)bsp_display_get_brightness(), 100);
        if (lv_arc_get_value(s_quick_arc) != br) {
            s_quick_arc_val_f = (float)br;
            lv_arc_set_value(s_quick_arc, br);
            if (s_quick_bright_lbl) {
                lv_label_set_text_fmt(s_quick_bright_lbl, "%d%%", br);
            }
        }
    }
}

static void build_quick(lv_obj_t *parent)
{
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    s_quick_parent = parent;
    quick_vol_clear_ptrs();
    s_quick_vol_hold_pressed = false;
    s_quick_vol_hold_pre = false;
    s_quick_vol_hold_fired = false;
    s_quick_vol_hold_moved = false;
    s_quick_arc_armed = false;
    s_quick_arc_locked = false;

    int br = bsp_display_get_brightness();
    br = LV_CLAMP(10, br, 100);
    s_quick_last_br_step = (br == 10) ? 1 : br / 5;
    s_quick_arc_val_f = (float)br;

    /* 1. Upper 3/5 perimeter brightness arch (168 deg -> 204 deg sweep, tips at y=278):
     *    Leaves a 32px neutral anti-misfire buffer (y=280..312) above bottom 1/3 exit! */
    s_quick_arc = lv_arc_create(parent);
    lv_obj_set_size(s_quick_arc, 432, 432);
    lv_obj_set_pos(s_quick_arc, 17, 17);
    lv_arc_set_rotation(s_quick_arc, 168);
    lv_arc_set_bg_angles(s_quick_arc, 0, 204);
    lv_arc_set_range(s_quick_arc, 10, 100);
    lv_arc_set_value(s_quick_arc, br);
    lv_obj_set_style_arc_width(s_quick_arc, 22, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_quick_arc, th->surface, LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(s_quick_arc, true, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_quick_arc, 22, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_quick_arc, th->accent, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_quick_arc, true, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_quick_arc, th->label, LV_PART_KNOB);
    lv_obj_set_style_bg_opa(s_quick_arc, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_pad_all(s_quick_arc, 4, LV_PART_KNOB);
    lv_obj_set_style_border_width(s_quick_arc, 4, LV_PART_KNOB);
    lv_obj_set_style_border_color(s_quick_arc, th->bg, LV_PART_KNOB);
    lv_obj_set_style_bg_opa(s_quick_arc, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_quick_arc, 0, 0);
    lv_obj_clear_flag(s_quick_arc, LV_OBJ_FLAG_CLICKABLE);

    /* Dedicated upper-3/5 touch layer (y=0..284, stops cleanly above 32px neutral buffer) */
    lv_obj_t *arc_hit = lv_obj_create(parent);
    lv_obj_remove_style_all(arc_hit);
    lv_obj_set_size(arc_hit, 466, 284);
    lv_obj_set_pos(arc_hit, 0, 0);
    lv_obj_add_flag(arc_hit, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_clear_flag(arc_hit, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(arc_hit, on_quick_arc_touch, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(arc_hit, on_quick_arc_touch, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(arc_hit, on_quick_arc_touch, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(arc_hit, on_quick_arc_touch, LV_EVENT_PRESS_LOST, NULL);

    /* 2. Center focal readout: giant 48px brightness value + quiet caption */
    s_quick_bright_lbl = lv_label_create(parent);
    lv_obj_set_style_text_font(s_quick_bright_lbl, UI_FONT_TIME, 0);
    lv_obj_set_style_text_color(s_quick_bright_lbl, th->label, 0);
    lv_label_set_text_fmt(s_quick_bright_lbl, "%d%%", br);
    lv_obj_align(s_quick_bright_lbl, LV_ALIGN_TOP_MID, 0, 96);
    lv_obj_clear_flag(s_quick_bright_lbl, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *cap = lv_label_create(parent);
    lv_label_set_text(cap, "屏幕亮度");
    lv_obj_set_style_text_font(cap, UI_FONT_CN_CAPTION, 0);
    lv_obj_set_style_text_color(cap, th->muted, 0);
    lv_obj_align(cap, LV_ALIGN_TOP_MID, 0, 152);
    lv_obj_clear_flag(cap, LV_OBJ_FLAG_CLICKABLE);

    /* 3. Twin ceramic circular quick orbs cleanly centered above the bottom 1/3 exit zone */
    s_quick_wifi_btn = radial_orb_btn(parent, 104, 198, 118, th->surface, th->label,
                                      LV_SYMBOL_WIFI, "Wi-Fi", &s_quick_wifi_icon, &s_quick_wifi_sub);
    s_quick_mute_btn = radial_orb_btn(parent, 244, 198, 118, th->surface, th->label,
                                      LV_SYMBOL_VOLUME_MAX, "声音", &s_quick_mute_icon, &s_quick_mute_sub);
    lv_obj_add_event_cb(s_quick_wifi_btn, on_quick_wifi_clicked, LV_EVENT_CLICKED, NULL);
    orb_no_tap(s_quick_mute_btn);
    lv_obj_add_event_cb(s_quick_mute_btn, on_quick_mute_touch, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_quick_mute_btn, on_quick_mute_touch, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_quick_mute_btn, on_quick_mute_touch, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_quick_mute_btn, on_quick_mute_touch, LV_EVENT_PRESS_LOST, NULL);
    s_quick_last_wifi = s_quick_last_mute = -1;
    tick_quick();

    /* 4. Subtle bottom grabber hinting unobstructed upward swipe back to HOME */
    lv_obj_t *bar = lv_obj_create(parent);
    lv_obj_set_size(bar, 48, 5);
    lv_obj_align(bar, LV_ALIGN_BOTTOM_MID, 0, -28);
    lv_obj_set_style_radius(bar, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(bar, th->separator, 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
}

/* ================= LAUNCHER (MD3E 4-Quadrant Edge-Hugging Rounded Sectors) ================= */

extern const lv_img_dsc_t launcher_mask_tl_dsc;
extern const lv_img_dsc_t launcher_mask_tr_dsc;
extern const lv_img_dsc_t launcher_mask_bl_dsc;
extern const lv_img_dsc_t launcher_mask_br_dsc;

typedef struct {
    const char *name;
    const char *symbol;
    app_ui_page_t page;
    const char *param;
    lv_color_t fill;
    lv_color_t press_fill;
    lv_color_t fg;
    int16_t base_x;
    int16_t base_y;
    int8_t press_dx;
    int8_t press_dy;
} launcher_entry_t;

static void on_launcher_press_fx(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t *obj = lv_event_get_target(e);
    const launcher_entry_t *en = (const launcher_entry_t *)lv_event_get_user_data(e);
    if (!obj || !en) return;
    if (code == LV_EVENT_PRESSED) {
        lv_obj_set_pos(obj, (lv_coord_t)(en->base_x + en->press_dx),
                            (lv_coord_t)(en->base_y + en->press_dy));
        bsp_haptic_play_async(HAP_SELECTION);
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        lv_obj_set_pos(obj, en->base_x, en->base_y);
    }
}

static void on_launcher_clicked(lv_event_t *e)
{
    const launcher_entry_t *en = (const launcher_entry_t *)lv_event_get_user_data(e);
    bsp_audio_play_tick_async();
    app_ui_nav_go(en->page, en->param);
}

/* Small, fixed vector icons use local coordinates so their optical center is
 * independent of the Font Awesome glyph baseline. */
static lv_obj_t *icon_shape(lv_obj_t *parent, int x, int y, int w, int h,
                            int radius, lv_color_t color, bool outline)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_set_pos(o, x, y); lv_obj_set_size(o, w, h);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_set_style_bg_opa(o, outline ? LV_OPA_TRANSP : LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(o, color, 0);
    lv_obj_set_style_border_width(o, outline ? 3 : 0, 0);
    lv_obj_set_style_border_color(o, color, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static void launcher_vector_icon(lv_obj_t *parent, int kind, lv_color_t fg, int ox, int oy)
{
    lv_obj_t *canvas = icon_shape(parent, 0, 0, 52, 52, 0, fg, false);
    lv_obj_set_style_bg_opa(canvas, LV_OPA_TRANSP, 0);
    lv_obj_align(canvas, LV_ALIGN_CENTER, ox, oy);
    if (kind == 1) { /* Fidget Dial (concentric crown + precision index pip) */
        icon_shape(canvas, 5, 5, 42, 42, LV_RADIUS_CIRCLE, fg, true);
        icon_shape(canvas, 18, 18, 16, 16, LV_RADIUS_CIRCLE, fg, true);
        icon_shape(canvas, 23, 10, 6, 6, LV_RADIUS_CIRCLE, fg, false);
    } else if (kind == 2) { /* Wooden Fish (teardrop body + mouth slit + mallet pip) */
        icon_shape(canvas, 6, 16, 40, 28, 14, fg, true);
        icon_shape(canvas, 19, 28, 20, 4, 2, fg, false);
        icon_shape(canvas, 31, 6, 8, 8, LV_RADIUS_CIRCLE, fg, false);
    } else { /* Ivory Die (3-pip diagonal) */
        icon_shape(canvas, 5, 5, 42, 42, 10, fg, true);
        icon_shape(canvas, 14, 14, 6, 6, LV_RADIUS_CIRCLE, fg, false);
        icon_shape(canvas, 23, 23, 6, 6, LV_RADIUS_CIRCLE, fg, false);
        icon_shape(canvas, 32, 32, 6, 6, LV_RADIUS_CIRCLE, fg, false);
    }
}

static void build_launcher(lv_obj_t *parent)
{
    bool dark = app_ui_is_dark();
    const app_ui_theme_t *th = app_ui_theme_get(dark);

    /* Subtle top grabber hinting downward swipe back to HOME */
    lv_obj_t *bar = lv_obj_create(parent);
    lv_obj_set_size(bar, 48, 5);
    lv_obj_align(bar, LV_ALIGN_TOP_MID, 0, 18);
    lv_obj_set_style_radius(bar, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(bar, th->separator, 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    /* 4 symmetrical MD3E edge-hugging rounded sector wedges (4x4 AA ALPHA_8BIT masks):
     * TL: 棘轮 (Mist Lavender) | TR: 木鱼 (Warm Apricot)
     * BL: 骰子 (Soft Sage)     | BR: 设置 (Elevated Warm Charcoal) */
    static const lv_img_dsc_t *masks[4] = {
        &launcher_mask_tl_dsc, &launcher_mask_tr_dsc,
        &launcher_mask_bl_dsc, &launcher_mask_br_dsc,
    };
    static const int16_t wx[4] = {  36, 238,  36, 238 };
    static const int16_t wy[4] = {  36,  36, 238, 238 };
    /* Shift icon+label inward toward each wedge's optical centroid */
    static const int8_t cox[4] = {  18, -18,  18, -18 };
    static const int8_t coy[4] = {  16,  16, -16, -16 };
    static const int8_t pdx[4] = {   3,  -3,   3,  -3 };
    static const int8_t pdy[4] = {   3,   3,  -3,  -3 };

    static launcher_entry_t entries[4];
    entries[0] = (launcher_entry_t){
        "棘轮", "", APP_UI_PAGE_STUB, "棘轮",
        lv_color_hex(0xCFC2F2), lv_color_hex(0xB3A2E0), lv_color_hex(0x2D2246),
        wx[0], wy[0], pdx[0], pdy[0]
    };
    entries[1] = (launcher_entry_t){
        "木鱼", "", APP_UI_PAGE_STUB, "木鱼",
        lv_color_hex(0xF8CE95), lv_color_hex(0xE0B173), lv_color_hex(0x462C0E),
        wx[1], wy[1], pdx[1], pdy[1]
    };
    entries[2] = (launcher_entry_t){
        "骰子", "", APP_UI_PAGE_STUB, "骰子",
        lv_color_hex(0xCBE3A6), lv_color_hex(0xAFCA86), lv_color_hex(0x233418),
        wx[2], wy[2], pdx[2], pdy[2]
    };
    entries[3] = (launcher_entry_t){
        "设置", LV_SYMBOL_SETTINGS, APP_UI_PAGE_SETTINGS, NULL,
        dark ? lv_color_hex(0x2E2F38) : lv_color_hex(0xDCDDE4),
        dark ? lv_color_hex(0x424452) : lv_color_hex(0xC6C8D2),
        dark ? lv_color_hex(0xE6E5EC) : lv_color_hex(0x1E2028),
        wx[3], wy[3], pdx[3], pdy[3]
    };

    for (int i = 0; i < 4; i++) {
        launcher_entry_t *en = &entries[i];
        lv_obj_t *w = lv_img_create(parent);
        lv_img_set_src(w, masks[i]);
        lv_obj_set_pos(w, en->base_x, en->base_y);
        lv_obj_set_style_img_recolor(w, en->fill, 0);
        lv_obj_set_style_img_recolor(w, en->press_fill, LV_STATE_PRESSED);
        lv_obj_set_style_img_recolor_opa(w, LV_OPA_COVER, 0);
        lv_obj_add_flag(w, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_clear_flag(w, LV_OBJ_FLAG_SCROLLABLE);

        if (i < 3) {
            launcher_vector_icon(w, i + 1, en->fg, cox[i], coy[i] - 18);
        } else {
            lv_obj_t *ic = lv_label_create(w);
            lv_label_set_text(ic, en->symbol);
            lv_obj_set_style_text_font(ic, &lv_font_montserrat_48, 0);
            lv_obj_set_style_text_color(ic, en->fg, 0);
            lv_obj_align(ic, LV_ALIGN_CENTER, cox[i], coy[i] - 18);
            lv_obj_clear_flag(ic, LV_OBJ_FLAG_CLICKABLE);
        }

        lv_obj_t *lbl = lv_label_create(w);
        lv_label_set_text(lbl, en->name);
        lv_obj_set_style_text_font(lbl, UI_FONT_CN_BODY, 0);
        lv_obj_set_style_text_color(lbl, en->fg, 0);
        lv_obj_align(lbl, LV_ALIGN_CENTER, cox[i], coy[i] + 24);
        lv_obj_clear_flag(lbl, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_add_event_cb(w, on_launcher_press_fx, LV_EVENT_PRESSED, en);
        lv_obj_add_event_cb(w, on_launcher_press_fx, LV_EVENT_RELEASED, en);
        lv_obj_add_event_cb(w, on_launcher_press_fx, LV_EVENT_PRESS_LOST, en);
        lv_obj_add_event_cb(w, on_launcher_clicked, LV_EVENT_CLICKED, en);
    }
}

/* V6 home swipe-left overview using chord-constrained info rows and real state. */
static void glance_focus(lv_event_t *e) { (void)e; app_ui_nav_go(APP_UI_PAGE_FOCUS, NULL); }
static void glance_wallet(lv_event_t *e) { (void)e; app_ui_nav_go(APP_UI_PAGE_WALLET, NULL); }
static void glance_wifi(lv_event_t *e) { (void)e; app_ui_nav_go(APP_UI_PAGE_WIFI, NULL); }
static void build_glance(lv_obj_t *parent)
{
    page_header(parent, "今日概览");
    lv_obj_t *row = info_row_create(parent, 94, "专注",
                                    app_ui_focus_is_running() ? "计时进行中" : "开始专注",
                                    false, NULL);
    lv_obj_add_event_cb(row, glance_focus, LV_EVENT_CLICKED, NULL);

    bsp_nfc_status_t st = {0};
    bsp_nfc_get_status(&st);
    const char *card_title = st.mode == BSP_NFC_MODE_CARD2 ? "门禁卡 2" :
                             st.mode == BSP_NFC_MODE_CARD1 ? "门禁卡 1" :
                             st.mode == BSP_NFC_MODE_CE    ? "碰一碰分享" : "卡包";
    const char *card_sub = (st.mode == BSP_NFC_MODE_CARD1 || st.mode == BSP_NFC_MODE_CARD2)
                           ? "使用中"
                           : (st.mode == BSP_NFC_MODE_CE ? "已开启" : nfc_mode_name(st.mode));
    row = info_row_create(parent, 182, card_title, card_sub, false, NULL);
    lv_obj_add_event_cb(row, glance_wallet, LV_EVENT_CLICKED, NULL);

    bsp_wifi_time_status_t wt = {0};
    bsp_wifi_time_get_status(&wt);
    row = info_row_create(parent, 270,
                          wt.has_saved_ssid ? wt.ssid : "Wi-Fi",
                          wt.status_msg,
                          wt.state == BSP_WIFI_STATE_CONNECTED, NULL);
    lv_obj_add_event_cb(row, glance_wifi, LV_EVENT_CLICKED, NULL);
}

static void menu_stub(lv_event_t *e)
{
    const char *name = lv_event_get_user_data(e);
    app_ui_nav_go(APP_UI_PAGE_STUB, name);
}
static void menu_item(lv_obj_t *parent, const char *name, int x, int y, int w, int h,
                      lv_color_t bg, lv_color_t fg)
{
    lv_obj_t *b = tile_btn_create(parent, x, y, w, h, bg, fg, name, NULL, NULL, NULL);
    lv_obj_add_event_cb(b, menu_stub, LV_EVENT_CLICKED, (void *)name);
}
static void build_tools(lv_obj_t *parent)
{
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    page_header(parent, "工具");
    menu_item(parent, "创意旋钮", 85, 105, 296, 78, th->blue, th->on_blue);
    menu_item(parent, "动态令牌", 48, 194, 181, 89, th->surface, th->label);
    menu_item(parent, "NFC 工具", 237, 194, 181, 89, th->surface, th->label);
}
static void build_toys(lv_obj_t *parent)
{
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    page_header(parent, "玩具");
    menu_item(parent, "电子宠物", 88, 101, 290, 76, th->pink, th->on_pink);
#if TACTORB_SHOW_WIP
    menu_item(parent, "棘轮", 48, 187, 181, 84, th->surface, th->label);
    menu_item(parent, "木鱼", 237, 187, 181, 84, th->surface, th->label);
    menu_item(parent, "骰子", 60, 281, 166, 78, th->surface, th->label);
    menu_item(parent, "迷宫", 240, 281, 166, 78, th->surface, th->label);
#else
    menu_item(parent, "木鱼", 48, 187, 181, 92, th->surface, th->label);
    menu_item(parent, "骰子", 237, 187, 181, 92, th->surface, th->label);
#endif
}

/* ================= WALLET (implemented in app_ui_wallet.c) ================= */

/* ================= AI (Apple Siri Halo Wake + 40FPS Soft Orb Companion) ================= */

/* Physical BOOT key on 1.43C sits between 6 and 9 o'clock, close to 6 (~6:45 -> 112 deg).
 * LVGL arc angles: 0=3 o'clock, 90=6 o'clock, 180=9 o'clock, 270=12 o'clock (CW). */
#define AI_WAKE_BOOT_ANGLE_DEG     112
#define AI_WAKE_BOOT_ORIGIN_X      146  /* 233 + 233*cos(112 deg) */
#define AI_WAKE_BOOT_ORIGIN_Y      449  /* 233 + 233*sin(112 deg) */
#define AI_WAKE_DEF_ANGLE_DEG      90
#define AI_WAKE_DEF_ORIGIN_X       233
#define AI_WAKE_DEF_ORIGIN_Y       458
#define AI_ORB_CX                  233
#define AI_ORB_CY                  199  /* LV_ALIGN_CENTER, y_ofs = -34 */
#define AI_ANIM_PERIOD_MS          25   /* 40 FPS silky fluid motion (active only on AI page) */

static bool s_ai_page_open = false;
static app_ui_ai_wake_src_t s_ai_pending_wake = APP_UI_AI_WAKE_DEFAULT;
static app_ui_ai_wake_src_t s_ai_wake_src = APP_UI_AI_WAKE_DEFAULT;

static lv_timer_t *s_ai_anim_timer = NULL;
static lv_obj_t *s_ai_iris = NULL;
static lv_obj_t *s_ai_rim_cw = NULL;
static lv_obj_t *s_ai_rim_ccw = NULL;
static lv_obj_t *s_ai_ripple[2] = {0};
static lv_obj_t *s_ai_state_lbl = NULL;
static lv_obj_t *s_ai_notice_lbl = NULL;
static lv_obj_t *s_ai_hint_lbl = NULL;
static lv_obj_t *s_ai_code_lbl = NULL;
static lv_obj_t *s_ai_halo = NULL;
static lv_obj_t *s_ai_orb = NULL;
static lv_obj_t *s_ai_bars[5] = {0};
static lv_obj_t *s_ai_eye_l = NULL;
static lv_obj_t *s_ai_eye_r = NULL;
static lv_obj_t *s_ai_mouth = NULL;

static bsp_ai_state_t s_ai_last_state = BSP_AI_STATE_IDLE;
static bsp_ai_emotion_t s_ai_last_emo = BSP_AI_EMO_NEUTRAL;
static uint32_t s_ai_last_text_seq = 0;

/* Real-time wake & morph kinematics */
static uint32_t s_ai_wake_t0_ms = 0;
static bool s_ai_backdrop_done = false;
static uint32_t s_ai_ripple_t0_ms = 0;
static bool s_ai_ripple_active = false;
static int16_t s_ai_ripple_ox = 233;
static int16_t s_ai_ripple_oy = 233;
static int16_t s_ai_ripple_max_sz = 456;
static float s_ai_smooth_amp = 0.0f;
static float s_ai_orb_w = 128.0f;
static float s_ai_orb_h = 128.0f;
static float s_ai_orb_r = 64.0f;
static uint16_t s_ai_rim_rot = 0;
static uint32_t s_ai_next_blink_ms = 0;
static uint32_t s_ai_blink_t0_ms = 0;
static bool s_ai_rim_last_full = false;
static uint8_t s_ai_rim_last_w = 0;
static lv_opa_t s_ai_rim_last_opa = 0;
static uint32_t s_ai_rim_last_col = 0xFFFFFFFFU;

void app_ui_pages_ai_set_wake_src(app_ui_ai_wake_src_t src)
{
    s_ai_pending_wake = src;
}

void app_ui_pages_ai_pulse_back_tap(void)
{
    if (!s_ai_page_open || !s_ai_ripple[0]) return;
    s_ai_ripple_ox = 233;
    s_ai_ripple_oy = 233;
    s_ai_ripple_max_sz = 448;
    s_ai_ripple_t0_ms = lv_tick_get();
    s_ai_ripple_active = true;
}

static void ai_y_cb(void *var, int32_t v)
{
    lv_obj_set_y((lv_obj_t *)var, (lv_coord_t)v);
}

static void ai_text_opa_cb(void *var, int32_t v)
{
    lv_obj_set_style_text_opa((lv_obj_t *)var, (lv_opa_t)v, 0);
}

static void on_ai_orb_clicked(lv_event_t *e)
{
    (void)e;
    app_ui_notify_activity();
    bsp_haptic_play_async(HAP_SELECTION);
    bsp_ai_toggle_listen();
}

static lv_color_t ai_accent_color(const app_ui_theme_t *th, bsp_ai_state_t st, bsp_ai_emotion_t emo)
{
    switch (st) {
    case BSP_AI_STATE_CONNECTING: return th->accent;
    case BSP_AI_STATE_LISTENING:  return th->green;
    case BSP_AI_STATE_THINKING:   return th->blue;
    case BSP_AI_STATE_ACTIVATING: return th->yellow;
    case BSP_AI_STATE_ERROR:      return th->error;
    case BSP_AI_STATE_SPEAKING:
        switch (emo) {
        case BSP_AI_EMO_HAPPY:
        case BSP_AI_EMO_LOVING:    return th->yellow;
        case BSP_AI_EMO_SURPRISED: return th->accent;
        case BSP_AI_EMO_THINKING:  return th->blue;
        case BSP_AI_EMO_SAD:
        case BSP_AI_EMO_ANGRY:     return th->error;
        default:                   return th->pink;
        }
    default:
        return th->pink;
    }
}

static lv_color_t ai_ink_color(const app_ui_theme_t *th, bsp_ai_state_t st, bsp_ai_emotion_t emo)
{
    switch (st) {
    case BSP_AI_STATE_CONNECTING: return th->on_accent;
    case BSP_AI_STATE_LISTENING:  return th->on_green;
    case BSP_AI_STATE_THINKING:   return th->on_blue;
    case BSP_AI_STATE_ACTIVATING: return th->on_yellow;
    case BSP_AI_STATE_ERROR:      return th->on_error;
    case BSP_AI_STATE_SPEAKING:
        switch (emo) {
        case BSP_AI_EMO_HAPPY:
        case BSP_AI_EMO_LOVING:    return th->on_yellow;
        case BSP_AI_EMO_SURPRISED: return th->on_accent;
        case BSP_AI_EMO_THINKING:  return th->on_blue;
        case BSP_AI_EMO_SAD:
        case BSP_AI_EMO_ANGRY:     return th->on_error;
        default:                   return th->on_pink;
        }
    default:
        return th->on_pink;
    }
}

static const char *ai_state_title(bsp_ai_state_t st)
{
    switch (st) {
    case BSP_AI_STATE_CONNECTING: return "连接中…";
    case BSP_AI_STATE_ACTIVATING: return "设备绑定";
    case BSP_AI_STATE_READY:      return "TactOrb 待命";
    case BSP_AI_STATE_LISTENING:  return "正在聆听";
    case BSP_AI_STATE_THINKING:   return "思考中…";
    case BSP_AI_STATE_SPEAKING:   return "TactOrb 回答中";
    case BSP_AI_STATE_ERROR:      return "暂未连接";
    default:                      return "TactOrb 助手";
    }
}

static lv_obj_t *ai_create_rim_arc(lv_obj_t *parent, lv_color_t col)
{
    lv_obj_t *arc = lv_arc_create(parent);
    lv_obj_set_size(arc, 462, 462);
    lv_obj_set_pos(arc, 2, 2);
    lv_arc_set_bg_angles(arc, 0, 360);
    lv_arc_set_angles(arc, 0, 0);
    lv_obj_set_style_bg_opa(arc, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(arc, 0, 0);
    lv_obj_set_style_pad_all(arc, 0, 0);
    lv_obj_set_style_arc_opa(arc, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_arc_width(arc, 0, LV_PART_MAIN);
    lv_obj_set_style_arc_color(arc, col, LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(arc, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(arc, 9, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(arc, true, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(arc, LV_OPA_TRANSP, LV_PART_KNOB);
    lv_obj_set_style_pad_all(arc, 0, LV_PART_KNOB);
    lv_obj_clear_flag(arc, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    return arc;
}

static void ai_update_ripples(uint32_t now, lv_color_t col0, lv_color_t col1)
{
    if (!s_ai_ripple_active) return;
    uint32_t el = now - s_ai_ripple_t0_ms;
    bool any_live = false;
    static const uint32_t delays[2] = { 0, 52 };
    const uint32_t dur = 260;

    for (int i = 0; i < 2; i++) {
        lv_obj_t *r = s_ai_ripple[i];
        if (!r) continue;
        if (el < delays[i]) {
            lv_obj_add_flag(r, LV_OBJ_FLAG_HIDDEN);
            any_live = true;
            continue;
        }
        uint32_t dt = el - delays[i];
        if (dt >= dur) {
            lv_obj_add_flag(r, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        any_live = true;
        float u = (float)dt / (float)dur;
        float inv = 1.0f - u;
        float ease = 1.0f - inv * inv * inv; /* cubic ease-out */
        int sz = 24 + (int)((float)(s_ai_ripple_max_sz - 24) * ease);
        int opa = (int)(240.0f * inv * inv);
        int bw = (u < 0.35f) ? 5 : ((u < 0.70f) ? 4 : 3);
        lv_obj_clear_flag(r, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_size(r, (lv_coord_t)sz, (lv_coord_t)sz);
        lv_obj_set_pos(r, (lv_coord_t)(s_ai_ripple_ox - sz / 2),
                          (lv_coord_t)(s_ai_ripple_oy - sz / 2));
        lv_obj_set_style_border_width(r, (lv_coord_t)bw, 0);
        lv_obj_set_style_border_color(r, i == 0 ? col0 : col1, 0);
        lv_obj_set_style_border_opa(r, (lv_opa_t)opa, 0);
    }

    if (!any_live) {
        s_ai_ripple_active = false;
    }
}

static void ai_anim_step(void)
{
    if (!s_ai_page_open || !s_ai_orb || !s_ai_bars[0]) return;
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    bsp_ai_status_t st = {0};
    bsp_ai_get_status(&st);

    uint32_t now = lv_tick_get();
    uint32_t wake_el = now - s_ai_wake_t0_ms;

    /* 1. State / emotion transitions: recolor orb, halo, ink & fire tactile listening cue */
    bool state_changed = (st.state != s_ai_last_state);
    bool emo_changed   = (st.emotion != s_ai_last_emo);
    if (state_changed || emo_changed) {
        bsp_ai_state_t prev_st = s_ai_last_state;
        s_ai_last_state = st.state;
        s_ai_last_emo = st.emotion;

        lv_color_t col = ai_accent_color(th, st.state, st.emotion);
        lv_color_t ink = ai_ink_color(th, st.state, st.emotion);
        lv_obj_set_style_bg_color(s_ai_orb, col, 0);
        if (s_ai_halo) {
            lv_obj_set_style_bg_color(s_ai_halo, col, 0);
            lv_obj_set_style_border_color(s_ai_halo, col, 0);
        }
        if (s_ai_state_lbl) {
            lv_label_set_text(s_ai_state_lbl, ai_state_title(st.state));
            lv_obj_set_style_text_color(s_ai_state_lbl, col, 0);
        }
        for (int i = 0; i < 5; i++) {
            if (s_ai_bars[i]) lv_obj_set_style_bg_color(s_ai_bars[i], ink, 0);
        }
        if (s_ai_eye_l) lv_obj_set_style_bg_color(s_ai_eye_l, ink, 0);
        if (s_ai_eye_r) lv_obj_set_style_bg_color(s_ai_eye_r, ink, 0);
        if (s_ai_mouth) lv_obj_set_style_bg_color(s_ai_mouth, ink, 0);
        if (s_ai_code_lbl) lv_obj_set_style_text_color(s_ai_code_lbl, ink, 0);

        /* Show bottom hint only when idle/connecting/error; keep conversation spacious */
        if (s_ai_hint_lbl) {
            bool show_hint = (st.state == BSP_AI_STATE_READY ||
                              st.state == BSP_AI_STATE_ERROR ||
                              st.state == BSP_AI_STATE_CONNECTING);
            if (show_hint) lv_obj_clear_flag(s_ai_hint_lbl, LV_OBJ_FLAG_HIDDEN);
            else           lv_obj_add_flag(s_ai_hint_lbl, LV_OBJ_FLAG_HIDDEN);
        }

        /* Subtle blind-operable haptic cue when channel opens and mic begins listening */
        if (state_changed && st.state == BSP_AI_STATE_LISTENING &&
            prev_st != (bsp_ai_state_t)(-1) && wake_el >= 180) {
            bsp_haptic_play_async(HAP_TAP);
        }

        /* Force rim color refresh on next steady-state pass */
        s_ai_rim_last_col = 0xFFFFFFFFU;
    }

    /* 2. Subtitle update with soft upward float & fade-in */
    if (s_ai_notice_lbl && st.text_seq != s_ai_last_text_seq) {
        s_ai_last_text_seq = st.text_seq;
        lv_label_set_text(s_ai_notice_lbl, st.subtitle[0] ? st.subtitle : "轻点光球开始说话");
        if (wake_el >= 220) {
            lv_anim_del(s_ai_notice_lbl, ai_y_cb);
            lv_anim_del(s_ai_notice_lbl, ai_text_opa_cb);
            lv_anim_t ay;
            lv_anim_init(&ay);
            lv_anim_set_var(&ay, s_ai_notice_lbl);
            lv_anim_set_exec_cb(&ay, ai_y_cb);
            lv_anim_set_values(&ay, 320, 310);
            lv_anim_set_time(&ay, 160);
            lv_anim_set_path_cb(&ay, lv_anim_path_ease_out);
            lv_anim_start(&ay);

            lv_anim_t ao;
            lv_anim_init(&ao);
            lv_anim_set_var(&ao, s_ai_notice_lbl);
            lv_anim_set_exec_cb(&ao, ai_text_opa_cb);
            lv_anim_set_values(&ao, 60, 255);
            lv_anim_set_time(&ao, 160);
            lv_anim_set_path_cb(&ao, lv_anim_path_ease_out);
            lv_anim_start(&ao);
        }
    }

    /* 3. Fast-attack / slow-release audio envelope smoothing (eliminates 10Hz jitter!) */
    bool live_audio = (st.state == BSP_AI_STATE_LISTENING || st.state == BSP_AI_STATE_SPEAKING);
    float raw_amp = live_audio ? (float)st.audio_level : 0.0f;
    float alpha = (raw_amp > s_ai_smooth_amp) ? 0.50f : 0.16f;
    s_ai_smooth_amp += (raw_amp - s_ai_smooth_amp) * alpha;
    if (s_ai_smooth_amp < 0.5f) s_ai_smooth_amp = 0.0f;
    int amp = (int)s_ai_smooth_amp;

    /* 4. Opaque circular iris wipe over live watch face (0..235ms) -> pure AMOLED 60FPS! */
    if (!s_ai_backdrop_done) {
        const uint32_t iris_delay = (s_ai_wake_src == APP_UI_AI_WAKE_BACK_TAP) ? 25 : 40;
        const uint32_t iris_dur = 195;
        if (wake_el >= iris_delay + iris_dur) {
            s_ai_backdrop_done = true;
            if (s_ai_iris) lv_obj_add_flag(s_ai_iris, LV_OBJ_FLAG_HIDDEN);
            app_ui_ai_backdrop_settled();
        } else if (s_ai_iris && wake_el >= iris_delay) {
            float u = (float)(wake_el - iris_delay) / (float)iris_dur;
            float inv = 1.0f - u;
            float ease = 1.0f - inv * inv * inv;
            int sx = (s_ai_wake_src == APP_UI_AI_WAKE_BOOT) ? AI_WAKE_BOOT_ORIGIN_X
                   : ((s_ai_wake_src == APP_UI_AI_WAKE_DEFAULT) ? AI_WAKE_DEF_ORIGIN_X : 233);
            int sy = (s_ai_wake_src == APP_UI_AI_WAKE_BOOT) ? AI_WAKE_BOOT_ORIGIN_Y
                   : ((s_ai_wake_src == APP_UI_AI_WAKE_DEFAULT) ? AI_WAKE_DEF_ORIGIN_Y : 233);
            int cx = sx + (int)((float)(233 - sx) * ease);
            int cy = sy + (int)((float)(233 - sy) * ease);
            int sz = 32 + (int)((476.0f - 32.0f) * ease);
            lv_obj_clear_flag(s_ai_iris, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_size(s_ai_iris, (lv_coord_t)sz, (lv_coord_t)sz);
            lv_obj_set_pos(s_ai_iris, (lv_coord_t)(cx - sz / 2), (lv_coord_t)(cy - sz / 2));
        }
    }

    /* 5. Origin shockwave ripples (wake eruption or in-AI back-tap pulse) */
    ai_update_ripples(now, th->accent, th->pink);

    /* 6. Dual-arm Apple Siri bezel edge halo:
     *    - Wake phase (0..260ms): dual pastel arcs erupt from BOOT(112 deg) or poles (back-tap)
     *    - Steady-state (>260ms): state-driven bezel ring / orbiting arcs / mic-reactive breath */
    lv_color_t state_col = ai_accent_color(th, st.state, st.emotion);
    if (wake_el < 260 && s_ai_rim_cw && s_ai_rim_ccw) {
        const uint32_t rim_delay = (s_ai_wake_src == APP_UI_AI_WAKE_BACK_TAP) ? 55 : 0;
        const uint32_t rim_dur   = (s_ai_wake_src == APP_UI_AI_WAKE_BACK_TAP) ? 205 : 250;
        if (wake_el < rim_delay) {
            lv_obj_add_flag(s_ai_rim_cw, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_ai_rim_ccw, LV_OBJ_FLAG_HIDDEN);
        } else {
            float u = (float)(wake_el - rim_delay) / (float)rim_dur;
            if (u > 1.0f) u = 1.0f;
            float inv = 1.0f - u;
            float ease = 1.0f - inv * inv * inv;
            uint16_t span = (uint16_t)(6.0f + 178.0f * ease); /* meets seamlessly at opposite edge */
            uint8_t rw = (uint8_t)(11.0f - 5.0f * u);         /* bold 11px arrival -> sleek 6px */

            lv_obj_clear_flag(s_ai_rim_cw, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(s_ai_rim_ccw, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_arc_width(s_ai_rim_cw, rw, LV_PART_INDICATOR);
            lv_obj_set_style_arc_width(s_ai_rim_ccw, rw, LV_PART_INDICATOR);
            lv_obj_set_style_arc_opa(s_ai_rim_cw, LV_OPA_COVER, LV_PART_INDICATOR);
            lv_obj_set_style_arc_opa(s_ai_rim_ccw, LV_OPA_COVER, LV_PART_INDICATOR);
            lv_obj_set_style_arc_color(s_ai_rim_cw, th->accent, LV_PART_INDICATOR);
            lv_obj_set_style_arc_color(s_ai_rim_ccw,
                s_ai_wake_src == APP_UI_AI_WAKE_BOOT ? th->blue : th->pink, LV_PART_INDICATOR);

            if (s_ai_wake_src == APP_UI_AI_WAKE_BACK_TAP) {
                /* Symmetrical dual poles wrap the rim as center shockwave arrives */
                lv_arc_set_rotation(s_ai_rim_cw, 90);
                lv_arc_set_angles(s_ai_rim_cw, 0, span);
                lv_arc_set_rotation(s_ai_rim_ccw, 270);
                lv_arc_set_angles(s_ai_rim_ccw, 0, span);
            } else {
                /* True Siri eruption: both arms race CW & CCW from BOOT (112 deg) / bottom (90 deg) */
                uint16_t orig = (s_ai_wake_src == APP_UI_AI_WAKE_BOOT)
                                ? AI_WAKE_BOOT_ANGLE_DEG : AI_WAKE_DEF_ANGLE_DEG;
                lv_arc_set_rotation(s_ai_rim_cw, orig);
                lv_arc_set_angles(s_ai_rim_cw, 0, span);
                lv_arc_set_rotation(s_ai_rim_ccw, orig);
                lv_arc_set_angles(s_ai_rim_ccw, (uint16_t)(360 - span), 360);
            }
            s_ai_rim_last_full = false;
            s_ai_rim_last_col = 0xFFFFFFFFU;
        }
    } else if (s_ai_rim_cw && s_ai_rim_ccw) {
        if (st.state == BSP_AI_STATE_CONNECTING || st.state == BSP_AI_STATE_THINKING) {
            uint16_t step = (st.state == BSP_AI_STATE_THINKING) ? 5 : 6;
            s_ai_rim_rot = (uint16_t)((s_ai_rim_rot + step) % 360);
            uint16_t a_len = (st.state == BSP_AI_STATE_THINKING) ? 74 : 96;
            uint16_t b_len = (st.state == BSP_AI_STATE_THINKING) ? 74 : 38;
            lv_obj_clear_flag(s_ai_rim_cw, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(s_ai_rim_ccw, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_arc_color(s_ai_rim_cw, state_col, LV_PART_INDICATOR);
            lv_obj_set_style_arc_color(s_ai_rim_ccw,
                st.state == BSP_AI_STATE_THINKING ? th->accent : th->blue, LV_PART_INDICATOR);
            lv_obj_set_style_arc_width(s_ai_rim_cw, 6, LV_PART_INDICATOR);
            lv_obj_set_style_arc_width(s_ai_rim_ccw, st.state == BSP_AI_STATE_THINKING ? 6 : 4, LV_PART_INDICATOR);
            lv_obj_set_style_arc_opa(s_ai_rim_cw, 230, LV_PART_INDICATOR);
            lv_obj_set_style_arc_opa(s_ai_rim_ccw, st.state == BSP_AI_STATE_THINKING ? 185 : 120, LV_PART_INDICATOR);
            lv_arc_set_rotation(s_ai_rim_cw, s_ai_rim_rot);
            lv_arc_set_angles(s_ai_rim_cw, 0, a_len);
            lv_arc_set_rotation(s_ai_rim_ccw, (uint16_t)((s_ai_rim_rot + 180) % 360));
            lv_arc_set_angles(s_ai_rim_ccw, 0, b_len);
            s_ai_rim_last_full = false;
            s_ai_rim_last_col = 0xFFFFFFFFU;
        } else {
            uint8_t rw = 4;
            lv_opa_t ropa = 160;
            if (st.state == BSP_AI_STATE_LISTENING || st.state == BSP_AI_STATE_SPEAKING) {
                rw = (uint8_t)(4 + (amp * 6) / 100);
                ropa = (lv_opa_t)(145 + (amp * 110) / 100);
            } else if (st.state == BSP_AI_STATE_READY) {
                rw = 3;
                ropa = 50;
            } else {
                rw = 5;
                ropa = 195;
            }
            uint32_t col_u32 = lv_color_to32(state_col);
            lv_obj_add_flag(s_ai_rim_ccw, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(s_ai_rim_cw, LV_OBJ_FLAG_HIDDEN);
            if (!s_ai_rim_last_full) {
                lv_arc_set_rotation(s_ai_rim_cw, 0);
                lv_arc_set_angles(s_ai_rim_cw, 0, 360);
                s_ai_rim_last_full = true;
            }
            if (col_u32 != s_ai_rim_last_col) {
                lv_obj_set_style_arc_color(s_ai_rim_cw, state_col, LV_PART_INDICATOR);
                s_ai_rim_last_col = col_u32;
            }
            if (rw != s_ai_rim_last_w) {
                lv_obj_set_style_arc_width(s_ai_rim_cw, rw, LV_PART_INDICATOR);
                s_ai_rim_last_w = rw;
            }
            if (ropa != s_ai_rim_last_opa) {
                lv_obj_set_style_arc_opa(s_ai_rim_cw, ropa, LV_PART_INDICATOR);
                s_ai_rim_last_opa = ropa;
            }
        }
    }

    /* 7. Fade in top/bottom text cleanly after wake iris opens (160..320ms) */
    if (wake_el <= 330) {
        lv_opa_t topa = 0;
        if (wake_el >= 160) {
            uint32_t td = wake_el - 160;
            topa = (td >= 160) ? LV_OPA_COVER : (lv_opa_t)((td * 255U) / 160U);
        }
        if (s_ai_state_lbl) lv_obj_set_style_text_opa(s_ai_state_lbl, topa, 0);
        if (s_ai_notice_lbl) lv_obj_set_style_text_opa(s_ai_notice_lbl, topa, 0);
        if (s_ai_hint_lbl) lv_obj_set_style_text_opa(s_ai_hint_lbl, topa, 0);
    }

    /* 8. Soft Orb Shape Morphing (40FPS smooth exponential morph + wake spring pop-in) */
    float phase = (float)now * 0.0055f;
    float tgt_w = 128.0f, tgt_h = 128.0f, tgt_r = 64.0f;
    switch (st.state) {
    case BSP_AI_STATE_CONNECTING:
        tgt_w = 108.0f; tgt_h = 108.0f; tgt_r = 36.0f; /* soft squircle */
        break;
    case BSP_AI_STATE_LISTENING:
        tgt_w = 152.0f + (float)amp * 0.14f;
        tgt_h = 116.0f + (float)amp * 0.10f;
        tgt_r = tgt_h * 0.5f;                          /* organic breathing capsule */
        break;
    case BSP_AI_STATE_THINKING:
        tgt_w = 116.0f + sinf(phase * 1.6f) * 4.0f;
        tgt_h = 116.0f - sinf(phase * 1.6f) * 4.0f;
        tgt_r = 38.0f;                                 /* playful pulsing squircle */
        break;
    case BSP_AI_STATE_SPEAKING: {
        float pulse = (float)amp * 0.14f + sinf(phase * 1.4f) * 2.5f;
        tgt_w = 136.0f + pulse;
        tgt_h = 136.0f + pulse;
        tgt_r = tgt_h * 0.5f;                          /* lively full orb */
        break;
    }
    case BSP_AI_STATE_ACTIVATING:
    case BSP_AI_STATE_ERROR:
        tgt_w = 134.0f; tgt_h = 134.0f; tgt_r = 67.0f;
        break;
    default: { /* READY */
        float idle_b = sinf(phase * 0.65f) * 3.0f;
        tgt_w = 128.0f + idle_b;
        tgt_h = 128.0f + idle_b;
        tgt_r = tgt_h * 0.5f;
        break;
    }
    }

    s_ai_orb_w += (tgt_w - s_ai_orb_w) * 0.22f;
    s_ai_orb_h += (tgt_h - s_ai_orb_h) * 0.22f;
    s_ai_orb_r += (tgt_r - s_ai_orb_r) * 0.22f;

    float wake_scale = 1.0f;
    int orb_cx = AI_ORB_CX;
    int orb_cy = AI_ORB_CY;
    if (wake_el < 85) {
        lv_obj_add_flag(s_ai_orb, LV_OBJ_FLAG_HIDDEN);
        if (s_ai_halo) lv_obj_add_flag(s_ai_halo, LV_OBJ_FLAG_HIDDEN);
        return;
    } else {
        lv_obj_clear_flag(s_ai_orb, LV_OBJ_FLAG_HIDDEN);
        if (s_ai_halo) lv_obj_clear_flag(s_ai_halo, LV_OBJ_FLAG_HIDDEN);
        if (wake_el < 340) {
            float u = (float)(wake_el - 85) / 255.0f;
            float inv = 1.0f - u;
            float ease = 1.0f - inv * inv * inv;
            /* Gentle spring overshoot (~1.08x peak) */
            wake_scale = 0.24f + 0.76f * ease + 0.14f * sinf(u * 3.14159f) * inv;
            int start_cx = (s_ai_wake_src == APP_UI_AI_WAKE_BOOT) ? 202 : AI_ORB_CX;
            int start_cy = (s_ai_wake_src == APP_UI_AI_WAKE_BOOT) ? 260
                         : ((s_ai_wake_src == APP_UI_AI_WAKE_DEFAULT) ? 248 : 216);
            orb_cx = start_cx + (int)((float)(AI_ORB_CX - start_cx) * ease);
            orb_cy = start_cy + (int)((float)(AI_ORB_CY - start_cy) * ease);
        }
    }

    int cur_w = (int)(s_ai_orb_w * wake_scale);
    int cur_h = (int)(s_ai_orb_h * wake_scale);
    int cur_r = (int)(s_ai_orb_r * wake_scale);
    if (cur_w < 24) cur_w = 24;
    if (cur_h < 24) cur_h = 24;
    if (cur_r > cur_h / 2) cur_r = cur_h / 2;

    lv_obj_set_size(s_ai_orb, (lv_coord_t)cur_w, (lv_coord_t)cur_h);
    lv_obj_set_pos(s_ai_orb, (lv_coord_t)(orb_cx - cur_w / 2), (lv_coord_t)(orb_cy - cur_h / 2));
    lv_obj_set_style_radius(s_ai_orb, (lv_coord_t)cur_r, 0);

    if (s_ai_halo) {
        int breath = (int)(sinf(phase) * (st.state == BSP_AI_STATE_THINKING ? 12.0f : 6.0f));
        int extra = 44 + breath + (amp * 34) / 100;
        int hw = cur_w + (int)((float)extra * wake_scale);
        int hh = cur_h + (int)((float)extra * wake_scale);
        int hr = cur_r + (int)((float)(extra / 2) * wake_scale);
        if (hw > 246) hw = 246;
        if (hh > 236) hh = 236;
        lv_obj_set_size(s_ai_halo, (lv_coord_t)hw, (lv_coord_t)hh);
        lv_obj_set_pos(s_ai_halo, (lv_coord_t)(orb_cx - hw / 2), (lv_coord_t)(orb_cy - hh / 2));
        lv_obj_set_style_radius(s_ai_halo, (lv_coord_t)hr, 0);
    }

    /* 9. Inner Orb Expression:
     *    - ACTIVATING: 6-digit bind code
     *    - LISTENING / CONNECTING / ERROR: 5 organic acoustic capsule droplets
     *    - READY / THINKING / SPEAKING: minimalist Soft Orb geometric eyes + reactive mouth */
    bool show_code = (st.state == BSP_AI_STATE_ACTIVATING && st.activation_code[0]);
    bool show_bars = !show_code && (st.state == BSP_AI_STATE_LISTENING ||
                                    st.state == BSP_AI_STATE_CONNECTING ||
                                    st.state == BSP_AI_STATE_ERROR);
    bool show_face = !show_code && !show_bars && (wake_el >= 150);

    if (s_ai_code_lbl) {
        if (show_code) {
            lv_label_set_text(s_ai_code_lbl, st.activation_code);
            lv_obj_clear_flag(s_ai_code_lbl, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_ai_code_lbl, LV_OBJ_FLAG_HIDDEN);
        }
    }

    if (show_bars && wake_el >= 140) {
        int spacing = (cur_w - 44) / 4;
        if (spacing < 14) spacing = 14;
        if (spacing > 22) spacing = 22;
        int start_x = (cur_w - (4 * spacing + 10)) / 2;
        for (int i = 0; i < 5; i++) {
            lv_obj_t *bar = s_ai_bars[i];
            if (!bar) continue;
            lv_obj_clear_flag(bar, LV_OBJ_FLAG_HIDDEN);
            int h = 10;
            if (st.state == BSP_AI_STATE_CONNECTING) {
                float wv = (sinf(phase * 1.9f - (float)i * 0.85f) + 1.0f) * 0.5f;
                h = 10 + (int)(wv * 16.0f);
            } else if (st.state == BSP_AI_STATE_LISTENING) {
                static const float weight[5] = { 0.42f, 0.78f, 1.00f, 0.78f, 0.42f };
                float wv = (sinf(phase * 1.5f + (float)i * 1.05f) + 1.0f) * 0.5f;
                float voice = (float)amp * 0.48f * weight[i];
                float idle_ripple = (amp > 4) ? (wv * 10.0f * weight[i]) : (wv * 4.0f * weight[i]);
                h = 10 + (int)(voice + idle_ripple);
            }
            if (h < 10) h = 10;
            if (h > cur_h - 32) h = cur_h - 32;
            if (h < 10) h = 10;
            lv_obj_set_size(bar, 10, (lv_coord_t)h);
            lv_obj_set_pos(bar, (lv_coord_t)(start_x + i * spacing), (lv_coord_t)((cur_h - h) / 2));
        }
    } else {
        for (int i = 0; i < 5; i++) {
            if (s_ai_bars[i]) lv_obj_add_flag(s_ai_bars[i], LV_OBJ_FLAG_HIDDEN);
        }
    }

    if (show_face && s_ai_eye_l && s_ai_eye_r && s_ai_mouth) {
        lv_obj_clear_flag(s_ai_eye_l, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(s_ai_eye_r, LV_OBJ_FLAG_HIDDEN);

        /* Natural autonomous blink every 2.8..4.6s */
        float blink_mul = 1.0f;
        if (st.state != BSP_AI_STATE_THINKING &&
            st.emotion != BSP_AI_EMO_HAPPY && st.emotion != BSP_AI_EMO_LOVING) {
            if ((int32_t)(now - s_ai_next_blink_ms) >= 0) {
                s_ai_blink_t0_ms = now;
                s_ai_next_blink_ms = now + 2900U + ((now * 37U) % 1800U);
            }
            uint32_t bel = now - s_ai_blink_t0_ms;
            if (bel < 130U) {
                float bu = (float)bel / 130.0f;
                float close = sinf(bu * 3.14159f);
                blink_mul = 1.0f - 0.85f * close;
            }
        }

        int ew_l = 14, eh_l = 22, ew_r = 14, eh_r = 22;
        int dx = 0, dy = -6;
        int gap = 22;

        if (st.state == BSP_AI_STATE_THINKING) {
            /* Curious asymmetric look-up glance */
            ew_l = 15; eh_l = 11;
            ew_r = 15; eh_r = 19;
            dx = (int)(sinf(phase * 0.9f) * 8.0f) + 5;
            dy = -10;
        } else {
            switch (st.emotion) {
            case BSP_AI_EMO_HAPPY:
            case BSP_AI_EMO_LOVING:
                ew_l = ew_r = 22;
                eh_l = eh_r = 10;
                dy = -10 + (int)(sinf(phase * 2.2f) * 2.0f);
                gap = 24;
                break;
            case BSP_AI_EMO_SURPRISED:
                ew_l = ew_r = 20;
                eh_l = eh_r = 20;
                dy = -8;
                gap = 24;
                break;
            case BSP_AI_EMO_THINKING:
                ew_l = 15; eh_l = 11;
                ew_r = 15; eh_r = 19;
                dx = 6; dy = -9;
                break;
            case BSP_AI_EMO_SAD:
                ew_l = ew_r = 18;
                eh_l = eh_r = 12;
                dy = -2;
                break;
            case BSP_AI_EMO_ANGRY:
                ew_l = ew_r = 18;
                eh_l = eh_r = 9;
                dy = -6;
                break;
            default: /* NEUTRAL */
                ew_l = ew_r = 14;
                eh_l = eh_r = 22;
                dy = -7;
                break;
            }
        }

        eh_l = (int)((float)eh_l * blink_mul);
        eh_r = (int)((float)eh_r * blink_mul);
        if (eh_l < 3) eh_l = 3;
        if (eh_r < 3) eh_r = 3;

        int fcx = cur_w / 2 + dx;
        int fcy = cur_h / 2 + dy;
        lv_obj_set_size(s_ai_eye_l, (lv_coord_t)ew_l, (lv_coord_t)eh_l);
        lv_obj_set_pos(s_ai_eye_l, (lv_coord_t)(fcx - gap - ew_l / 2), (lv_coord_t)(fcy - eh_l / 2));
        lv_obj_set_style_radius(s_ai_eye_l, (lv_coord_t)(eh_l < ew_l ? eh_l / 2 : ew_l / 2), 0);

        lv_obj_set_size(s_ai_eye_r, (lv_coord_t)ew_r, (lv_coord_t)eh_r);
        lv_obj_set_pos(s_ai_eye_r, (lv_coord_t)(fcx + gap - ew_r / 2), (lv_coord_t)(fcy - eh_r / 2));
        lv_obj_set_style_radius(s_ai_eye_r, (lv_coord_t)(eh_r < ew_r ? eh_r / 2 : ew_r / 2), 0);

        if (st.state == BSP_AI_STATE_SPEAKING) {
            int mw = 14 + (amp * 22) / 100;
            int mh = 5 + (amp * 15) / 100;
            lv_obj_clear_flag(s_ai_mouth, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_size(s_ai_mouth, (lv_coord_t)mw, (lv_coord_t)mh);
            lv_obj_set_pos(s_ai_mouth, (lv_coord_t)(cur_w / 2 - mw / 2), (lv_coord_t)(cur_h / 2 + 19 - mh / 2));
            lv_obj_set_style_radius(s_ai_mouth, (lv_coord_t)(mh / 2), 0);
        } else if (st.state == BSP_AI_STATE_READY) {
            lv_obj_clear_flag(s_ai_mouth, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_size(s_ai_mouth, 16, 4);
            lv_obj_set_pos(s_ai_mouth, (lv_coord_t)(cur_w / 2 - 8), (lv_coord_t)(cur_h / 2 + 18));
            lv_obj_set_style_radius(s_ai_mouth, 2, 0);
        } else {
            lv_obj_add_flag(s_ai_mouth, LV_OBJ_FLAG_HIDDEN);
        }
    } else {
        if (s_ai_eye_l) lv_obj_add_flag(s_ai_eye_l, LV_OBJ_FLAG_HIDDEN);
        if (s_ai_eye_r) lv_obj_add_flag(s_ai_eye_r, LV_OBJ_FLAG_HIDDEN);
        if (s_ai_mouth) lv_obj_add_flag(s_ai_mouth, LV_OBJ_FLAG_HIDDEN);
    }
}

static void ai_anim_timer_cb(lv_timer_t *t)
{
    (void)t;
    ai_anim_step();
}

static void tick_ai(void)
{
    /* Dedicated 40FPS s_ai_anim_timer drives all AI kinematics; keep fallback safe. */
    if (!s_ai_anim_timer) ai_anim_step();
}

static void build_ai(lv_obj_t *parent)
{
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    s_ai_page_open = true;
    s_ai_wake_src = s_ai_pending_wake;
    s_ai_pending_wake = APP_UI_AI_WAKE_DEFAULT; /* Consume once */

    s_ai_last_state = (bsp_ai_state_t)(-1);
    s_ai_last_emo = BSP_AI_EMO_NEUTRAL;
    s_ai_last_text_seq = 0xFFFFFFFFU;
    s_ai_wake_t0_ms = lv_tick_get();
    s_ai_backdrop_done = false;
    s_ai_smooth_amp = 0.0f;
    s_ai_orb_w = 108.0f;
    s_ai_orb_h = 108.0f;
    s_ai_orb_r = 36.0f;
    s_ai_rim_rot = (s_ai_wake_src == APP_UI_AI_WAKE_BOOT) ? AI_WAKE_BOOT_ANGLE_DEG : 270;
    s_ai_rim_last_full = false;
    s_ai_rim_last_w = 0;
    s_ai_rim_last_opa = 0;
    s_ai_rim_last_col = 0xFFFFFFFFU;
    s_ai_next_blink_ms = s_ai_wake_t0_ms + 2400U;
    s_ai_blink_t0_ms = 0;

    /* Configure initial wake shockwave origin */
    if (s_ai_wake_src == APP_UI_AI_WAKE_BOOT) {
        s_ai_ripple_ox = AI_WAKE_BOOT_ORIGIN_X;
        s_ai_ripple_oy = AI_WAKE_BOOT_ORIGIN_Y;
        s_ai_ripple_max_sz = 280;
    } else if (s_ai_wake_src == APP_UI_AI_WAKE_BACK_TAP) {
        s_ai_ripple_ox = 233;
        s_ai_ripple_oy = 233;
        s_ai_ripple_max_sz = 456;
    } else {
        s_ai_ripple_ox = AI_WAKE_DEF_ORIGIN_X;
        s_ai_ripple_oy = AI_WAKE_DEF_ORIGIN_Y;
        s_ai_ripple_max_sz = 250;
    }
    s_ai_ripple_t0_ms = s_ai_wake_t0_ms;
    s_ai_ripple_active = true;

    /* 1. Opaque circular AMOLED backdrop iris (expands from wake origin -> zero alpha blend!) */
    s_ai_iris = lv_obj_create(parent);
    lv_obj_set_size(s_ai_iris, 32, 32);
    lv_obj_set_pos(s_ai_iris, (lv_coord_t)(s_ai_ripple_ox - 16), (lv_coord_t)(s_ai_ripple_oy - 16));
    lv_obj_set_style_radius(s_ai_iris, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_ai_iris, th->bg, 0);
    lv_obj_set_style_bg_opa(s_ai_iris, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_ai_iris, 0, 0);
    lv_obj_set_style_shadow_width(s_ai_iris, 0, 0);
    lv_obj_add_flag(s_ai_iris, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_ai_iris, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    /* 2. Top state title */
    s_ai_state_lbl = lv_label_create(parent);
    lv_label_set_text(s_ai_state_lbl, "连接中…");
    lv_obj_set_width(s_ai_state_lbl, 240);
    lv_obj_set_style_text_font(s_ai_state_lbl, UI_FONT_CN_BODY, 0);
    lv_obj_set_style_text_color(s_ai_state_lbl, th->accent, 0);
    lv_obj_set_style_text_opa(s_ai_state_lbl, 0, 0);
    lv_obj_set_style_text_align(s_ai_state_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_ai_state_lbl, LV_ALIGN_TOP_MID, 0, 42);
    lv_obj_clear_flag(s_ai_state_lbl, LV_OBJ_FLAG_CLICKABLE);

    /* 3. Concentric breathing halo behind orb */
    s_ai_halo = lv_obj_create(parent);
    lv_obj_set_size(s_ai_halo, 152, 152);
    lv_obj_set_pos(s_ai_halo, AI_ORB_CX - 76, AI_ORB_CY - 76);
    lv_obj_set_style_radius(s_ai_halo, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_ai_halo, th->accent, 0);
    lv_obj_set_style_bg_opa(s_ai_halo, LV_OPA_20, 0);
    lv_obj_set_style_border_width(s_ai_halo, 2, 0);
    lv_obj_set_style_border_color(s_ai_halo, th->accent, 0);
    lv_obj_set_style_border_opa(s_ai_halo, LV_OPA_50, 0);
    lv_obj_set_style_shadow_width(s_ai_halo, 0, 0);
    lv_obj_add_flag(s_ai_halo, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_ai_halo, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    /* 4. Interactive morphing Soft Orb (tap to listen / finish / barge-in / retry) */
    s_ai_orb = lv_btn_create(parent);
    lv_obj_set_size(s_ai_orb, 108, 108);
    lv_obj_set_pos(s_ai_orb, AI_ORB_CX - 54, AI_ORB_CY - 54);
    lv_obj_set_style_radius(s_ai_orb, 36, 0);
    lv_obj_set_style_bg_color(s_ai_orb, th->accent, 0);
    lv_obj_set_style_bg_opa(s_ai_orb, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_ai_orb, 0, 0);
    lv_obj_set_style_shadow_width(s_ai_orb, 0, 0);
    lv_obj_set_style_pad_all(s_ai_orb, 0, 0);
    lv_obj_add_flag(s_ai_orb, LV_OBJ_FLAG_EVENT_BUBBLE | LV_OBJ_FLAG_HIDDEN);
    orb_press_fx(s_ai_orb, 48);
    orb_no_tap(s_ai_orb);
    lv_obj_add_event_cb(s_ai_orb, on_ai_orb_clicked, LV_EVENT_CLICKED, NULL);

    /* 5 organic capsule droplets (LISTENING / CONNECTING / ERROR) */
    for (int i = 0; i < 5; i++) {
        lv_obj_t *bar = lv_obj_create(s_ai_orb);
        lv_obj_set_size(bar, 10, 10);
        lv_obj_set_style_radius(bar, 5, 0);
        lv_obj_set_style_bg_color(bar, th->on_accent, 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(bar, 0, 0);
        lv_obj_add_flag(bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(bar, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        s_ai_bars[i] = bar;
    }

    /* Minimalist Soft Orb geometric face (READY / THINKING / SPEAKING + 7 emotions) */
    s_ai_eye_l = lv_obj_create(s_ai_orb);
    lv_obj_set_size(s_ai_eye_l, 14, 22);
    lv_obj_set_style_radius(s_ai_eye_l, 7, 0);
    lv_obj_set_style_bg_color(s_ai_eye_l, th->on_pink, 0);
    lv_obj_set_style_bg_opa(s_ai_eye_l, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_ai_eye_l, 0, 0);
    lv_obj_add_flag(s_ai_eye_l, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_ai_eye_l, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    s_ai_eye_r = lv_obj_create(s_ai_orb);
    lv_obj_set_size(s_ai_eye_r, 14, 22);
    lv_obj_set_style_radius(s_ai_eye_r, 7, 0);
    lv_obj_set_style_bg_color(s_ai_eye_r, th->on_pink, 0);
    lv_obj_set_style_bg_opa(s_ai_eye_r, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_ai_eye_r, 0, 0);
    lv_obj_add_flag(s_ai_eye_r, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_ai_eye_r, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    s_ai_mouth = lv_obj_create(s_ai_orb);
    lv_obj_set_size(s_ai_mouth, 16, 4);
    lv_obj_set_style_radius(s_ai_mouth, 2, 0);
    lv_obj_set_style_bg_color(s_ai_mouth, th->on_pink, 0);
    lv_obj_set_style_bg_opa(s_ai_mouth, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_ai_mouth, 0, 0);
    lv_obj_add_flag(s_ai_mouth, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_ai_mouth, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    /* Hidden 6-digit activation code label inside orb */
    s_ai_code_lbl = lv_label_create(s_ai_orb);
    lv_label_set_text(s_ai_code_lbl, "");
    lv_obj_set_style_text_font(s_ai_code_lbl, UI_FONT_AUX, 0);
    lv_obj_set_style_text_color(s_ai_code_lbl, th->on_yellow, 0);
    lv_obj_center(s_ai_code_lbl);
    lv_obj_add_flag(s_ai_code_lbl, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_ai_code_lbl, LV_OBJ_FLAG_CLICKABLE);

    /* 5. Live Chinese subtitle area (3 lines spacious when hint auto-hides) */
    s_ai_notice_lbl = lv_label_create(parent);
    lv_label_set_text(s_ai_notice_lbl, "正在连接 TactOrb…");
    lv_obj_set_size(s_ai_notice_lbl, 336, 94);
    lv_label_set_long_mode(s_ai_notice_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(s_ai_notice_lbl, UI_FONT_CN_BODY, 0);
    lv_obj_set_style_text_color(s_ai_notice_lbl, th->label, 0);
    lv_obj_set_style_text_opa(s_ai_notice_lbl, 0, 0);
    lv_obj_set_style_text_align(s_ai_notice_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_line_space(s_ai_notice_lbl, 6, 0);
    lv_obj_align(s_ai_notice_lbl, LV_ALIGN_TOP_MID, 0, 310);
    lv_obj_clear_flag(s_ai_notice_lbl, LV_OBJ_FLAG_CLICKABLE);

    s_ai_hint_lbl = lv_label_create(parent);
    lv_label_set_text(s_ai_hint_lbl, "轻点光球或双击背部 · 下滑退出");
    lv_obj_set_style_text_font(s_ai_hint_lbl, UI_FONT_CN_CAPTION, 0);
    lv_obj_set_style_text_color(s_ai_hint_lbl, th->muted, 0);
    lv_obj_set_style_text_opa(s_ai_hint_lbl, 0, 0);
    lv_obj_align(s_ai_hint_lbl, LV_ALIGN_TOP_MID, 0, 396);
    lv_obj_clear_flag(s_ai_hint_lbl, LV_OBJ_FLAG_CLICKABLE);

    /* 6. Dual edge-hugging Siri bezel arcs (CW & CCW racing arms + live state bezel) */
    s_ai_rim_cw  = ai_create_rim_arc(parent, th->accent);
    s_ai_rim_ccw = ai_create_rim_arc(parent, th->blue);

    /* 7. Two staggered border-only shockwave ripples on top */
    for (int i = 0; i < 2; i++) {
        lv_obj_t *r = lv_obj_create(parent);
        lv_obj_set_size(r, 24, 24);
        lv_obj_set_pos(r, (lv_coord_t)(s_ai_ripple_ox - 12), (lv_coord_t)(s_ai_ripple_oy - 12));
        lv_obj_set_style_radius(r, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(r, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(r, 5, 0);
        lv_obj_set_style_border_color(r, i == 0 ? th->accent : th->pink, 0);
        lv_obj_set_style_border_opa(r, 240, 0);
        lv_obj_set_style_shadow_width(r, 0, 0);
        lv_obj_add_flag(r, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(r, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        s_ai_ripple[i] = r;
    }

    bsp_ai_enter();
    s_ai_anim_timer = lv_timer_create(ai_anim_timer_cb, AI_ANIM_PERIOD_MS, NULL);
    ai_anim_step();
}

/* ================= SETTINGS (V6 chord-constrained layout) ================= */



static void on_settings_display_clicked(lv_event_t *e)
{
    (void)e;
    app_ui_nav_go(APP_UI_PAGE_EDIT, NULL);
}

static void on_settings_conn_clicked(lv_event_t *e)
{
    (void)e;
    app_ui_nav_go(APP_UI_PAGE_QUICK, NULL);
}

static void on_settings_haptics_clicked(lv_event_t *e)
{
    (void)e;
    if (bsp_haptic_is_ready()) app_ui_nav_go(APP_UI_PAGE_STUB, "触觉反馈");
    else app_ui_nav_go(APP_UI_PAGE_DIAG, "lra");
}

static void on_settings_about_clicked(lv_event_t *e)
{
    (void)e;
    app_ui_nav_go(APP_UI_PAGE_STUB, "关于设备");
}

static lv_obj_t *s_haptic_detail;

static const char *haptic_preset_name(uint8_t gain)
{
    if (gain <= 48) return "轻柔";
    if (gain <= 74) return "标准";
    return "强劲";
}

static void tick_haptic_detail(void)
{
    if (!s_haptic_detail) return;
    bsp_haptic_status_t hs;
    bsp_haptic_get_status(&hs);
    char buf[48];
    if (hs.checking) snprintf(buf, sizeof(buf), "检测中");
    else if (!hs.ready || hs.fault_locked) snprintf(buf, sizeof(buf), "已停用 · 轻点排查");
    else snprintf(buf, sizeof(buf), "%s · Taptic 引擎", haptic_preset_name(hs.gain_pct));
    if (strcmp(lv_label_get_text(s_haptic_detail), buf)) lv_label_set_text(s_haptic_detail, buf);
}

static void on_settings_aura_demo_clicked(lv_event_t *e)
{
    (void)e;
    app_ui_start_aura_demo();
}

static void build_settings(lv_obj_t *parent)
{
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    page_header(parent, "设置");

    lv_obj_t *disp = info_row_create(parent, 94, "表盘编辑", FACE_NAMES[s_face], false, NULL);
    lv_obj_add_event_cb(disp, on_settings_display_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *conn = info_row_create(parent, 182, "控制中心", "Wi-Fi · 声音 · 亮度", false, NULL);
    lv_obj_add_event_cb(conn, on_settings_conn_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *hap = info_row_create(parent, 270, "触觉反馈", "", false, &s_haptic_detail);
    tick_haptic_detail();
    lv_obj_add_event_cb(hap, on_settings_haptics_clicked, LV_EVENT_CLICKED, NULL);

    /* Balanced twin bottom pills within 466px chord (x=103..363 at y=358..418) */
    lv_obj_t *aura = tile_btn_create(parent, 105, 358, 124, 60,
                                     th->accent, th->on_accent, "光晕预览", NULL, NULL, NULL);
    lv_obj_add_event_cb(aura, on_settings_aura_demo_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *about = tile_btn_create(parent, 237, 358, 124, 60,
                                      th->surface, th->muted, "关于设备", NULL, NULL, NULL);
    lv_obj_add_event_cb(about, on_settings_about_clicked, LV_EVENT_CLICKED, NULL);
}

/* ---- Settings -> Haptic Presets & About (5-tap hidden Diagnostics) ---- */
static lv_obj_t *s_hap_preset_btns[3] = { NULL, NULL, NULL };
static lv_obj_t *s_hap_preset_lbls[3] = { NULL, NULL, NULL };
static uint8_t s_about_taps = 0;
static lv_obj_t *s_about_hint = NULL;

static void refresh_haptic_preset_ui(void)
{
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    bsp_haptic_status_t hs = {0};
    bsp_haptic_get_status(&hs);
    int active = (hs.gain_pct <= 48) ? 0 : (hs.gain_pct <= 74) ? 1 : 2;
    for (int i = 0; i < 3; i++) {
        if (!s_hap_preset_btns[i]) continue;
        bool on = (i == active);
        lv_obj_set_style_bg_color(s_hap_preset_btns[i], on ? th->yellow : th->surface, 0);
        if (s_hap_preset_lbls[i]) {
            lv_obj_set_style_text_color(s_hap_preset_lbls[i], on ? th->on_yellow : th->label, 0);
        }
    }
}

static void on_hap_preset_clicked(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    app_ui_pages_haptic_set_preset(idx);
}

void app_ui_pages_haptic_set_preset(int preset_idx)
{
    static const uint8_t s_gains[3] = { 42, 64, 88 };
    if (preset_idx < 0) preset_idx = 0;
    if (preset_idx > 2) preset_idx = 2;
    bsp_haptic_set_gain(s_gains[preset_idx]);
    refresh_haptic_preset_ui();
    bsp_haptic_play_async(BSP_HAPTIC_CLICK);
    bsp_audio_play_tick_async();
}

static void on_haptic_test_success(lv_event_t *e)
{
    (void)e;
    bsp_haptic_play_async(HAP_SUCCESS);
    bsp_audio_play_success_async();
}
static void on_haptic_test_thump(lv_event_t *e)   { (void)e; bsp_haptic_play_async(BSP_HAPTIC_THUMP); }

static void on_about_ver_clicked(lv_event_t *e)
{
    (void)e;
    s_about_taps++;
    if (s_about_taps >= 5) {
        s_about_taps = 0;
        bsp_haptic_play_async(HAP_SUCCESS);
        app_ui_nav_go(APP_UI_PAGE_DIAG, NULL);
        return;
    }
    if (s_about_hint && s_about_taps >= 2) {
        lv_label_set_text_fmt(s_about_hint, "再点 %u 次进入硬件诊断", (unsigned)(5 - s_about_taps));
    }
}

/* ---- Decompression Toys: Wooden Fish, Ivory Pip Die, Companion Pet ---- */
#define WOOD_BURST_MAX 16

typedef struct {
    lv_obj_t *img;
    bool active;
    float x, y;
    float vx, vy;
    float ang;       /* LVGL tenths of a degree (-280..+280) */
    float ang_vel;
    float zoom_from;
    float zoom_to;
    uint16_t age_ms;
    uint16_t life_ms;
} wood_burst_t;

static lv_obj_t *s_toy_value = NULL;
static lv_obj_t *s_wood_ring = NULL;
static lv_obj_t *s_wood_body = NULL;
static lv_obj_t *s_wood_mallet = NULL;
static uint8_t *s_wood_merit_buf = NULL;
static lv_img_dsc_t s_wood_merit_dsc = {0};
static EXT_RAM_BSS_ATTR wood_burst_t s_wood_burst[WOOD_BURST_MAX];
static lv_timer_t *s_wood_burst_timer = NULL;
static lv_timer_t *s_wood_auto_timer = NULL;
static int s_wood_auto_remain = 0;
static uint8_t s_wood_lane_idx = 0;
static uint32_t s_wood_last_tap_ms = 0;
static uint16_t s_wood_combo = 0;
static lv_obj_t *s_pet_eye_l = NULL;
static lv_obj_t *s_pet_eye_r = NULL;
static lv_obj_t *s_pet_cheek_l = NULL;
static lv_obj_t *s_pet_cheek_r = NULL;
static unsigned s_wood_count = 0;
static uint32_t s_pet_purr_until_ms = 0;
static uint32_t s_pet_next_purr_ms = 0;
static uint32_t s_pet_next_blink_ms = 0;
static bool s_pet_blinking = false;

static void anim_bopa_cb(void *var, int32_t v)      { lv_obj_set_style_border_opa((lv_obj_t *)var, (lv_opa_t)v, 0); }
static void anim_y_toy_cb(void *var, int32_t v)     { lv_obj_set_y((lv_obj_t *)var, (lv_coord_t)v); }
static void anim_img_angle_cb(void *var, int32_t v) { lv_img_set_angle((lv_obj_t *)var, (int16_t)v); }
static void anim_img_zoom_cb(void *var, int32_t v)  { lv_img_set_zoom((lv_obj_t *)var, (uint16_t)v); }
static void anim_ring_sz_cb(void *var, int32_t v)
{
    lv_obj_t *o = (lv_obj_t *)var;
    lv_obj_set_size(o, (lv_coord_t)v, (lv_coord_t)v);
    lv_obj_set_pos(o, (lv_coord_t)(226 - v / 2), (lv_coord_t)(256 - v / 2));
}

/* 60 FPS multi-stream diagonal "功德+1" fountain physics (inspired by Doge wooden-fish burst) */
static void wood_burst_timer_cb(lv_timer_t *t)
{
    (void)t;
    const float dt = 0.016f;
    const int hw = (int)s_wood_merit_dsc.header.w / 2;
    const int hh = (int)s_wood_merit_dsc.header.h / 2;
    int alive = 0;

    for (int i = 0; i < WOOD_BURST_MAX; i++) {
        wood_burst_t *p = &s_wood_burst[i];
        if (!p->active || !p->img) continue;

        p->age_ms += 16;
        if (p->age_ms >= p->life_ms) {
            p->active = false;
            lv_obj_add_flag(p->img, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        alive++;

        /* Energetic initial fan burst -> smooth air drag -> buoyant incense-like float */
        p->x += p->vx * dt;
        p->y += p->vy * dt;
        p->vx *= 0.946f;
        p->vy = p->vy * 0.952f - 2.6f;
        p->ang += p->ang_vel * dt;

        float u = (float)p->age_ms / (float)p->life_ms;

        /* Pop out small at strike dome -> rapidly bloom to crisp full size */
        float su = u < 0.34f ? (u / 0.34f) : 1.0f;
        float se = 1.0f - (1.0f - su) * (1.0f - su);
        uint16_t zoom = (uint16_t)(p->zoom_from + (p->zoom_to - p->zoom_from) * se);

        /* Crisp pop-in (0..8%) -> vivid mid-flight -> silky quadratic fade-out (56..100%) */
        lv_opa_t opa;
        if (u < 0.08f) {
            opa = (lv_opa_t)(u * (255.0f / 0.08f));
        } else if (u < 0.56f) {
            opa = LV_OPA_COVER;
        } else {
            float fu = (u - 0.56f) / 0.44f;
            float inv = 1.0f - fu;
            opa = (lv_opa_t)(255.0f * inv * inv);
        }

        lv_obj_set_pos(p->img, (lv_coord_t)((int)lroundf(p->x) - hw),
                       (lv_coord_t)((int)lroundf(p->y) - hh));
        lv_img_set_zoom(p->img, zoom);
        lv_img_set_angle(p->img, (int16_t)lroundf(p->ang));
        lv_obj_set_style_img_opa(p->img, opa, 0);
    }

    if (alive == 0 && s_wood_burst_timer) {
        lv_timer_pause(s_wood_burst_timer);
    }
}

static void wood_spawn_merit_particle(bool is_spark)
{
    if (!s_wood_merit_buf || s_wood_merit_dsc.header.w == 0) return;

    /* Alternate wide fan lanes so rapid taps spray left/center/right without stacking */
    static const float s_fan_deg[6] = { -46.0f, 34.0f, -20.0f, 52.0f, -58.0f, 16.0f };
    static const uint32_t s_tint_hex[3] = { 0xF7C488, 0xFFF3DC, 0xF2A65A };

    /* Prefer an inactive slot; if all 16 are active, recycle the oldest (most faded) */
    int idx = -1;
    float best_prog = -1.0f;
    int oldest_idx = 0;
    for (int k = 0; k < WOOD_BURST_MAX; k++) {
        if (!s_wood_burst[k].active) {
            idx = k;
            break;
        }
        float prog = (float)s_wood_burst[k].age_ms / (float)(s_wood_burst[k].life_ms ? s_wood_burst[k].life_ms : 1);
        if (prog > best_prog) {
            best_prog = prog;
            oldest_idx = k;
        }
    }
    if (idx < 0) idx = oldest_idx;

    wood_burst_t *p = &s_wood_burst[idx];
    if (!p->img) return;

    uint32_t rng = esp_random();
    float base_deg = s_fan_deg[s_wood_lane_idx % 6];
    s_wood_lane_idx++;
    float jitter = (float)((int)(rng & 0x1FU) - 16) * 0.65f;
    float deg = base_deg + jitter;
    if (is_spark) {
        deg = (deg >= 0.0f) ? (deg + 16.0f) : (deg - 16.0f);
    }
    if (deg < -64.0f) deg = -64.0f;
    if (deg >  64.0f) deg =  64.0f;
    float rad = deg * 0.01745329f;

    float spd = is_spark
                ? (225.0f + (float)((rng >> 5) & 0x3FU))
                : (205.0f + (float)((rng >> 5) & 0x7FU) * 0.85f);

    p->x = 218.0f + sinf(rad) * 26.0f + (float)((int)((rng >> 12) & 0x0FU) - 8);
    p->y = 166.0f + (float)((int)((rng >> 16) & 0x07U) - 4);
    p->vx = sinf(rad) * spd;
    p->vy = -cosf(rad) * spd;

    /* Tilt follows diagonal spray direction (-28..+28 deg) with gentle mid-air sway */
    float tilt = deg * 4.8f + (float)((int)((rng >> 20) & 0x0FU) - 8) * 3.0f;
    if (tilt < -290.0f) tilt = -290.0f;
    if (tilt >  290.0f) tilt =  290.0f;
    p->ang = tilt;
    p->ang_vel = (deg >= 0.0f ? 28.0f : -28.0f);

    /* Start compact at strike dome and bloom up like the Doge fountain */
    p->zoom_from = is_spark ? 96.0f : 116.0f;
    p->zoom_to   = is_spark ? (168.0f + (float)((rng >> 24) & 0x1FU))
                            : (224.0f + (float)((rng >> 24) & 0x3FU) * 0.9f);
    p->age_ms = 0;
    p->life_ms = is_spark ? 560 : (uint16_t)(680 + ((rng >> 10) & 0x0FU) * 10);
    p->active = true;

    lv_color_t tint = lv_color_hex(s_tint_hex[(idx + (rng & 1U)) % 3]);
    lv_obj_set_style_img_recolor(p->img, tint, 0);
    lv_obj_set_pos(p->img, (lv_coord_t)((int)lroundf(p->x) - (int)s_wood_merit_dsc.header.w / 2),
                   (lv_coord_t)((int)lroundf(p->y) - (int)s_wood_merit_dsc.header.h / 2));
    lv_img_set_zoom(p->img, (uint16_t)p->zoom_from);
    lv_img_set_angle(p->img, (int16_t)lroundf(p->ang));
    lv_obj_set_style_img_opa(p->img, LV_OPA_40, 0);
    lv_obj_clear_flag(p->img, LV_OBJ_FLAG_HIDDEN);

    if (s_wood_burst_timer) lv_timer_resume(s_wood_burst_timer);
}

static void pet_set_mood(bool happy, bool blink)
{
    if (!s_pet_eye_l || !s_pet_eye_r) return;
    if (happy) {
        lv_obj_set_size(s_pet_eye_l, 26, 8);
        lv_obj_set_size(s_pet_eye_r, 26, 8);
        lv_obj_set_pos(s_pet_eye_l, 52, 82);
        lv_obj_set_pos(s_pet_eye_r, 122, 82);
        if (s_pet_cheek_l) lv_obj_set_style_bg_opa(s_pet_cheek_l, LV_OPA_80, 0);
        if (s_pet_cheek_r) lv_obj_set_style_bg_opa(s_pet_cheek_r, LV_OPA_80, 0);
    } else if (blink) {
        lv_obj_set_size(s_pet_eye_l, 22, 4);
        lv_obj_set_size(s_pet_eye_r, 22, 4);
        lv_obj_set_pos(s_pet_eye_l, 54, 84);
        lv_obj_set_pos(s_pet_eye_r, 124, 84);
    } else {
        lv_obj_set_size(s_pet_eye_l, 20, 28);
        lv_obj_set_size(s_pet_eye_r, 20, 28);
        lv_obj_set_pos(s_pet_eye_l, 55, 72);
        lv_obj_set_pos(s_pet_eye_r, 125, 72);
        if (s_pet_cheek_l) lv_obj_set_style_bg_opa(s_pet_cheek_l, LV_OPA_30, 0);
        if (s_pet_cheek_r) lv_obj_set_style_bg_opa(s_pet_cheek_r, LV_OPA_30, 0);
    }
}

static void wood_mallet_rebound_cb(lv_anim_t *a)
{
    lv_obj_t *m = (lv_obj_t *)a->var;
    if (!m || m != s_wood_mallet) return;
    lv_anim_t rb;
    lv_anim_init(&rb);
    lv_anim_set_var(&rb, m);
    lv_anim_set_exec_cb(&rb, anim_img_angle_cb);
    lv_anim_set_values(&rb, -195, 0);
    lv_anim_set_time(&rb, 135);
    lv_anim_set_path_cb(&rb, lv_anim_path_ease_out);
    lv_anim_start(&rb);
}

static void wood_body_rebound_cb(lv_anim_t *a)
{
    lv_obj_t *b = (lv_obj_t *)a->var;
    if (!b || b != s_wood_body) return;
    lv_anim_t rz;
    lv_anim_init(&rz);
    lv_anim_set_var(&rz, b);
    lv_anim_set_exec_cb(&rz, anim_img_zoom_cb);
    lv_anim_set_values(&rz, lv_img_get_zoom(b), 256);
    lv_anim_set_time(&rz, 125);
    lv_anim_set_path_cb(&rz, lv_anim_path_ease_out);
    lv_anim_start(&rz);

    lv_anim_t ry;
    lv_anim_init(&ry);
    lv_anim_set_var(&ry, b);
    lv_anim_set_exec_cb(&ry, anim_y_toy_cb);
    lv_anim_set_values(&ry, lv_obj_get_y(b), 168);
    lv_anim_set_time(&ry, 125);
    lv_anim_set_path_cb(&ry, lv_anim_path_ease_out);
    lv_anim_start(&ry);
}

static void woodfish_do_knock(void)
{
    uint32_t now_ms = lv_tick_get();
    if (s_wood_last_tap_ms > 0 && (uint32_t)(now_ms - s_wood_last_tap_ms) < 340) {
        if (s_wood_combo < 999) s_wood_combo++;
    } else {
        s_wood_combo = 1;
    }
    s_wood_last_tap_ms = now_ms;
    bool rapid = (s_wood_combo >= 2);
    uint32_t hit_ms = rapid ? 28 : 48;

    ++s_wood_count;
    if (s_toy_value) {
        char buf[32];
        snprintf(buf, sizeof(buf), "功德 +%u", s_wood_count);
        lv_label_set_text(s_toy_value, buf);
    }
    if (s_wood_mallet) {
        /* Continuous strike from current angle (no mid-air teleport), always rebounds to 0 */
        lv_anim_del(s_wood_mallet, NULL);
        int32_t cur_ang = lv_img_get_angle(s_wood_mallet);
        if (cur_ang > 1800) cur_ang -= 3600;
        int32_t start_ang = (cur_ang < -115) ? -75 : cur_ang;
        lv_anim_t ma;
        lv_anim_init(&ma);
        lv_anim_set_var(&ma, s_wood_mallet);
        lv_anim_set_exec_cb(&ma, anim_img_angle_cb);
        lv_anim_set_values(&ma, start_ang, -195);
        lv_anim_set_time(&ma, hit_ms);
        lv_anim_set_path_cb(&ma, lv_anim_path_ease_out);
        lv_anim_set_ready_cb(&ma, wood_mallet_rebound_cb);
        lv_anim_start(&ma);
    }
    if (s_wood_body) {
        /* Smooth recoil from current zoom/y -> always rebounds cleanly to (256, 168) */
        lv_anim_del(s_wood_body, NULL);
        lv_anim_t bz;
        lv_anim_init(&bz);
        lv_anim_set_var(&bz, s_wood_body);
        lv_anim_set_exec_cb(&bz, anim_img_zoom_cb);
        lv_anim_set_values(&bz, lv_img_get_zoom(s_wood_body), rapid ? 240 : 244);
        lv_anim_set_time(&bz, hit_ms);
        lv_anim_set_path_cb(&bz, lv_anim_path_ease_out);
        lv_anim_set_ready_cb(&bz, wood_body_rebound_cb);
        lv_anim_start(&bz);

        lv_anim_t by;
        lv_anim_init(&by);
        lv_anim_set_var(&by, s_wood_body);
        lv_anim_set_exec_cb(&by, anim_y_toy_cb);
        lv_anim_set_values(&by, lv_obj_get_y(s_wood_body), rapid ? 175 : 174);
        lv_anim_set_time(&by, hit_ms);
        lv_anim_set_path_cb(&by, lv_anim_path_ease_out);
        lv_anim_start(&by);
    }
    if (s_wood_ring) {
        lv_anim_del(s_wood_ring, NULL);
        lv_obj_clear_flag(s_wood_ring, LV_OBJ_FLAG_HIDDEN);
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, s_wood_ring);
        lv_anim_set_exec_cb(&a, anim_ring_sz_cb);
        lv_anim_set_values(&a, 190, 290);
        lv_anim_set_time(&a, 340);
        lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
        lv_anim_start(&a);

        lv_anim_t b;
        lv_anim_init(&b);
        lv_anim_set_var(&b, s_wood_ring);
        lv_anim_set_exec_cb(&b, anim_bopa_cb);
        lv_anim_set_values(&b, 180, 0);
        lv_anim_set_time(&b, 340);
        lv_anim_start(&b);
    }

    /* Multi-stream diagonal "功德+1" fountain spray (adds side spark on rapid连敲!) */
    wood_spawn_merit_particle(false);
    if (s_wood_combo >= 3 && (s_wood_combo & 1U) == 1U) {
        wood_spawn_merit_particle(true);
    }

    bsp_haptic_play_async(BSP_HAPTIC_CLICK);
    bsp_audio_play_woodfish_async();
}

static void wood_auto_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_wood_body || s_wood_auto_remain <= 0) {
        s_wood_auto_remain = 0;
        if (s_wood_auto_timer) {
            lv_timer_del(s_wood_auto_timer);
            s_wood_auto_timer = NULL;
        }
        return;
    }
    woodfish_do_knock();
    s_wood_auto_remain--;
    if (s_wood_auto_remain <= 0 && s_wood_auto_timer) {
        lv_timer_del(s_wood_auto_timer);
        s_wood_auto_timer = NULL;
    }
}

void app_ui_pages_woodfish_knock(int count)
{
    if (count < 1) count = 1;
    if (count > 10) count = 10;
    if (!s_wood_body) return;

    lv_obj_t *parent = lv_obj_get_parent(s_wood_body);
    bool sliding_in = (parent != NULL && lv_obj_get_x(parent) != 0);

    int rest = count;
    if (!sliding_in) {
        /* Already visible on screen: fire the first knock immediately */
        woodfish_do_knock();
        rest = count - 1;
    }
    if (rest <= 0) return;

    s_wood_auto_remain += rest;
    if (s_wood_auto_remain > 12) s_wood_auto_remain = 12;
    if (!s_wood_auto_timer) {
        s_wood_auto_timer = lv_timer_create(wood_auto_timer_cb, 210, NULL);
    }
}

unsigned app_ui_pages_woodfish_get_count(void)
{
    return s_wood_count;
}

void app_ui_pages_pet_stroke(void)
{
    uint32_t now = lv_tick_get();
    if (s_toy_value) lv_label_set_text(s_toy_value, "呼噜中 · 好舒服");
    s_pet_purr_until_ms = now + 1800;
    s_pet_next_purr_ms = now + 200;
    pet_set_mood(true, false);
    bsp_haptic_play_async(BSP_HAPTIC_TICK);
}

static void toy_clicked(lv_event_t *e)
{
    const char *kind = lv_event_get_user_data(e);
    if (strcmp(kind, "木鱼") == 0) {
        /* Reserve left edge for right-swipe back without accidental knock */
        lv_indev_t *indev = lv_indev_get_act();
        if (indev) {
            lv_point_t p;
            lv_indev_get_point(indev, &p);
            if (p.x < 96) return;
        }
        woodfish_do_knock();
    } else {
        app_ui_pages_pet_stroke();
    }
}

/* ---- Signature 360-degree Precision Mechanical Fidget Dial ("棘轮") ---- */
typedef struct {
    const char *name;
    int teeth;
    bsp_haptic_effect_t haptic;
    bool heavy_audio;
} fidget_mode_t;

static const fidget_mode_t s_fidget_modes[3] = {
    { "相机光圈", 24, BSP_HAPTIC_CLICK, false },
    { "瑞士表冠", 60, BSP_HAPTIC_TICK,  false },
    { "机械重锁", 12, BSP_HAPTIC_THUMP, true  },
};

static uint8_t s_dial_mode = 0;
static float s_dial_angle = 0.0f;
static float s_dial_vel = 0.0f;      /* deg / sec */
static int s_dial_last_notch = 0;
static bool s_dial_dragging = false;
static float s_dial_prev_touch_deg = 0.0f;
static uint32_t s_dial_prev_ms = 0;
static lv_timer_t *s_dial_timer = NULL;
static lv_obj_t *s_dial_pip = NULL;
static lv_obj_t *s_dial_arc = NULL;
static lv_obj_t *s_dial_hub = NULL;
static lv_obj_t *s_dial_num_lbl = NULL;
static lv_obj_t *s_dial_mode_lbl = NULL;
static EXT_RAM_BSS_ATTR lv_obj_t *s_dial_ticks[36];
static EXT_RAM_BSS_ATTR lv_point_t s_dial_tick_pts[36][2];

static lv_color_t fidget_mode_color(uint8_t m)
{
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    if (m == 1) return th->pink;   /* Mist Lavender */
    if (m == 2) return th->green;  /* Pistachio Sage */
    return th->accent;             /* Apricot Macaron */
}

static void fidget_dial_render(void)
{
    const fidget_mode_t *md = &s_fidget_modes[s_dial_mode];
    lv_color_t col = fidget_mode_color(s_dial_mode);

    float norm = fmodf(s_dial_angle, 360.0f);
    if (norm < 0.0f) norm += 360.0f;

    float rad = (norm - 90.0f) * 0.0174532925f;
    if (s_dial_pip) {
        int px = (int)lroundf(233.0f + 174.0f * cosf(rad)) - 9;
        int py = (int)lroundf(233.0f + 174.0f * sinf(rad)) - 9;
        lv_obj_set_pos(s_dial_pip, (lv_coord_t)px, (lv_coord_t)py);
        lv_obj_set_style_bg_color(s_dial_pip, col, 0);
    }
    if (s_dial_arc) {
        int deg = (int)lroundf(norm);
        lv_arc_set_rotation(s_dial_arc, (uint16_t)((deg + 240) % 360));
        lv_obj_set_style_arc_color(s_dial_arc, col, LV_PART_INDICATOR);
    }
    if (s_dial_hub) {
        lv_obj_set_style_border_color(s_dial_hub, col, 0);
    }
    int idx = ((int)floorf(norm * (float)md->teeth / 360.0f)) % md->teeth;
    if (idx < 0) idx += md->teeth;
    if (s_dial_num_lbl) {
        char buf[8];
        snprintf(buf, sizeof(buf), "%02d", idx);
        if (strcmp(lv_label_get_text(s_dial_num_lbl), buf) != 0) {
            lv_label_set_text(s_dial_num_lbl, buf);
        }
    }
    if (s_dial_mode_lbl) {
        lv_obj_set_style_text_color(s_dial_mode_lbl, col, 0);
    }
}

static void fidget_check_notch(void)
{
    const fidget_mode_t *md = &s_fidget_modes[s_dial_mode];
    float step = 360.0f / (float)md->teeth;
    int notch = (int)floorf(s_dial_angle / step);
    if (notch != s_dial_last_notch) {
        s_dial_last_notch = notch;
        bsp_haptic_play_async(md->haptic);
        if (md->heavy_audio) bsp_audio_play_bound_async();
        else bsp_audio_play_tick_async();
    }
}

static void fidget_phys_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_dial_pip || s_dial_dragging) return;

    const fidget_mode_t *md = &s_fidget_modes[s_dial_mode];
    float step = 360.0f / (float)md->teeth;

    if (fabsf(s_dial_vel) > 14.0f) {
        s_dial_angle += s_dial_vel * 0.016f;
        s_dial_vel *= 0.91f;
        fidget_check_notch();
        fidget_dial_render();
    } else {
        /* Magnetic detent snap to nearest tooth center */
        s_dial_vel = 0.0f;
        float target = (floorf(s_dial_angle / step) + 0.5f) * step;
        float err = target - s_dial_angle;
        if (fabsf(err) > 0.25f) {
            s_dial_angle += err * 0.28f;
            fidget_dial_render();
        } else {
            /* Settled in magnetic detent: pause 60Hz physics timer until next spin */
            s_dial_angle = target;
            if (s_dial_timer) lv_timer_pause(s_dial_timer);
        }
    }
}

static void on_fidget_touch(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_get_act();
    if (!indev) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);

    float dx = (float)p.x - 233.0f;
    float dy = (float)p.y - 233.0f;
    float r = hypotf(dx, dy);

    if (code == LV_EVENT_PRESSED) {
        if (r < 78.0f || p.x < 48) {
            s_dial_dragging = false;
            return;
        }
        s_dial_dragging = true;
        s_dial_vel = 0.0f;
        s_dial_prev_touch_deg = atan2f(dy, dx) * 57.2957795f;
        s_dial_prev_ms = lv_tick_get();
    } else if (code == LV_EVENT_PRESSING && s_dial_dragging) {
        if (r < 32.0f) return;
        float deg = atan2f(dy, dx) * 57.2957795f;
        float delta = deg - s_dial_prev_touch_deg;
        if (delta > 180.0f)  delta -= 360.0f;
        if (delta < -180.0f) delta += 360.0f;
        s_dial_prev_touch_deg = deg;

        uint32_t now = lv_tick_get();
        uint32_t dt = now - s_dial_prev_ms;
        s_dial_prev_ms = now;
        if (dt > 0 && dt < 120) {
            float inst_v = delta * 1000.0f / (float)dt;
            s_dial_vel = s_dial_vel * 0.55f + inst_v * 0.45f;
            if (s_dial_vel > 900.0f)  s_dial_vel = 900.0f;
            if (s_dial_vel < -900.0f) s_dial_vel = -900.0f;
        }
        s_dial_angle += delta;
        fidget_check_notch();
        fidget_dial_render();
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_dial_dragging = false;
        if (s_dial_timer) lv_timer_resume(s_dial_timer);
    }
}

static void on_fidget_mode_clicked(lv_event_t *e)
{
    (void)e;
    s_dial_mode = (uint8_t)((s_dial_mode + 1) % 3);
    s_dial_vel = 0.0f;
    const fidget_mode_t *md = &s_fidget_modes[s_dial_mode];
    float step = 360.0f / (float)md->teeth;
    s_dial_last_notch = (int)floorf(s_dial_angle / step);
    if (s_dial_mode_lbl) {
        lv_label_set_text(s_dial_mode_lbl, md->name);
    }
    bsp_haptic_play_async(HAP_CONFIRM);
    bsp_audio_play_press_async();
    fidget_dial_render();
}

void app_ui_pages_ratchet_spin(int mode, int dir)
{
    if (mode >= 0 && mode <= 2) {
        s_dial_mode = (uint8_t)mode;
        const fidget_mode_t *md = &s_fidget_modes[s_dial_mode];
        float step = 360.0f / (float)md->teeth;
        s_dial_last_notch = (int)floorf(s_dial_angle / step);
        if (s_dial_mode_lbl) {
            lv_label_set_text(s_dial_mode_lbl, md->name);
        }
    }
    if (s_dial_pip) {
        s_dial_dragging = false;
        s_dial_vel = (dir < 0) ? -540.0f : 540.0f;
        if (s_dial_timer) lv_timer_resume(s_dial_timer);
        fidget_dial_render();
    }
}

static bool build_fidget_dial(lv_obj_t *parent)
{
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    const fidget_mode_t *md = &s_fidget_modes[s_dial_mode];
    s_dial_vel = 0.0f;
    s_dial_dragging = false;
    s_dial_last_notch = (int)floorf(s_dial_angle / (360.0f / (float)md->teeth));

    /* 1. 36 crisp outer precision dial ticks */
    for (int i = 0; i < 36; i++) {
        bool major = (i % 3 == 0);
        float a = (float)i * 6.28318530718f / 36.0f;
        float r_out = 224.0f;
        float r_in  = r_out - (major ? 18.0f : 9.0f);
        s_dial_tick_pts[i][0].x = (lv_coord_t)lroundf(233.0f + r_out * sinf(a));
        s_dial_tick_pts[i][0].y = (lv_coord_t)lroundf(233.0f - r_out * cosf(a));
        s_dial_tick_pts[i][1].x = (lv_coord_t)lroundf(233.0f + r_in  * sinf(a));
        s_dial_tick_pts[i][1].y = (lv_coord_t)lroundf(233.0f - r_in  * cosf(a));
        s_dial_ticks[i] = lv_line_create(parent);
        lv_line_set_points(s_dial_ticks[i], s_dial_tick_pts[i], 2);
        lv_obj_set_style_line_color(s_dial_ticks[i],
                                    lv_color_hex(major ? 0x52525A : 0x28282E), 0);
        lv_obj_set_style_line_width(s_dial_ticks[i], major ? 3 : 2, 0);
        lv_obj_set_style_line_rounded(s_dial_ticks[i], true, 0);
        lv_obj_clear_flag(s_dial_ticks[i], LV_OBJ_FLAG_CLICKABLE);
    }

    /* 2. Active subtle sweep arc following rotation */
    s_dial_arc = lv_arc_create(parent);
    lv_obj_set_size(s_dial_arc, 368, 368);
    lv_obj_center(s_dial_arc);
    lv_arc_set_bg_angles(s_dial_arc, 0, 60);
    lv_arc_set_range(s_dial_arc, 0, 100);
    lv_arc_set_value(s_dial_arc, 100);
    lv_obj_set_style_arc_opa(s_dial_arc, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_dial_arc, 4, LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(s_dial_arc, LV_OPA_50, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_dial_arc, true, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_dial_arc, LV_OPA_TRANSP, LV_PART_KNOB);
    lv_obj_set_style_bg_opa(s_dial_arc, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_dial_arc, 0, 0);
    lv_obj_clear_flag(s_dial_arc, LV_OBJ_FLAG_CLICKABLE);

    /* 3. Glowing orbiting index bead */
    s_dial_pip = lv_obj_create(parent);
    lv_obj_set_size(s_dial_pip, 18, 18);
    lv_obj_set_style_radius(s_dial_pip, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_dial_pip, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_dial_pip, 0, 0);
    lv_obj_clear_flag(s_dial_pip, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    /* 4. Full-screen rotary touch capture ring */
    lv_obj_t *ring_hit = lv_obj_create(parent);
    lv_obj_remove_style_all(ring_hit);
    lv_obj_set_size(ring_hit, 466, 466);
    lv_obj_set_pos(ring_hit, 0, 0);
    lv_obj_add_flag(ring_hit, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_clear_flag(ring_hit, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(ring_hit, on_fidget_touch, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(ring_hit, on_fidget_touch, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(ring_hit, on_fidget_touch, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(ring_hit, on_fidget_touch, LV_EVENT_PRESS_LOST, NULL);

    /* 5. Center ceramic hub: live 48px notch index + tap to cycle 3 gear feels */
    s_dial_hub = lv_btn_create(parent);
    lv_obj_set_size(s_dial_hub, 158, 158);
    lv_obj_center(s_dial_hub);
    lv_obj_set_style_radius(s_dial_hub, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_dial_hub, th->surface, 0);
    lv_obj_set_style_bg_opa(s_dial_hub, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_dial_hub, 2, 0);
    lv_obj_set_style_border_opa(s_dial_hub, LV_OPA_70, 0);
    lv_obj_set_style_shadow_width(s_dial_hub, 0, 0);
    lv_obj_set_style_pad_all(s_dial_hub, 0, 0);
    lv_obj_add_flag(s_dial_hub, LV_OBJ_FLAG_EVENT_BUBBLE);
    orb_press_fx(s_dial_hub, 66);
    orb_no_tap(s_dial_hub);
    lv_obj_add_event_cb(s_dial_hub, on_fidget_mode_clicked, LV_EVENT_CLICKED, NULL);

    s_dial_num_lbl = lv_label_create(s_dial_hub);
    lv_label_set_text(s_dial_num_lbl, "00");
    lv_obj_set_style_text_font(s_dial_num_lbl, UI_FONT_TIME, 0);
    lv_obj_set_style_text_color(s_dial_num_lbl, th->label, 0);
    lv_obj_align(s_dial_num_lbl, LV_ALIGN_CENTER, 0, -14);

    s_dial_mode_lbl = lv_label_create(s_dial_hub);
    lv_label_set_text(s_dial_mode_lbl, md->name);
    lv_obj_set_style_text_font(s_dial_mode_lbl, UI_FONT_CN_CAPTION, 0);
    lv_obj_align(s_dial_mode_lbl, LV_ALIGN_CENTER, 0, 30);

    fidget_dial_render();
    s_dial_timer = lv_timer_create(fidget_phys_timer_cb, 16, NULL);
    return true;
}

static bool build_toy(lv_obj_t *parent, const char *name)
{
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    if (name && strcmp(name, "触觉反馈") == 0) {
        page_header(parent, "触觉反馈");
        static const char *s_names[3] = { "轻柔", "标准", "强劲" };
        for (int i = 0; i < 3; i++) {
            lv_obj_t *lbl = NULL;
            lv_obj_t *b = tile_btn_create(parent, 55 + i * 122, 134, 112, 86,
                                          th->surface, th->label, s_names[i], NULL, &lbl, NULL);
            orb_no_tap(b);
            lv_obj_add_event_cb(b, on_hap_preset_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);
            s_hap_preset_btns[i] = b;
            s_hap_preset_lbls[i] = lbl;
        }
        refresh_haptic_preset_ui();

        lv_obj_t *t1 = tile_btn_create(parent, 55, 246, 172, 74, th->surface, th->label,
                                       "成功节奏", NULL, NULL, NULL);
        orb_no_tap(t1);
        lv_obj_add_event_cb(t1, on_haptic_test_success, LV_EVENT_CLICKED, NULL);

        lv_obj_t *t2 = tile_btn_create(parent, 239, 246, 172, 74, th->surface, th->label,
                                       "低频重击", NULL, NULL, NULL);
        orb_no_tap(t2);
        lv_obj_add_event_cb(t2, on_haptic_test_thump, LV_EVENT_CLICKED, NULL);

        lv_obj_t *tip = lv_label_create(parent);
        lv_label_set_text(tip, "点选档位即刻试震");
        lv_obj_set_width(tip, 320);
        lv_obj_set_pos(tip, 73, 344);
        lv_obj_set_style_text_font(tip, UI_FONT_CN_CAPTION, 0);
        lv_obj_set_style_text_color(tip, th->muted, 0);
        lv_obj_set_style_text_align(tip, LV_TEXT_ALIGN_CENTER, 0);
        return true;
    }

    if (name && strcmp(name, "关于设备") == 0) {
        s_about_taps = 0;
        page_header(parent, "关于设备");

        lv_obj_t *title = lv_label_create(parent);
        lv_label_set_text(title, "TactOrb");
        lv_obj_set_width(title, 300);
        lv_obj_set_pos(title, 83, 114);
        lv_obj_set_style_text_font(title, UI_FONT_TITLE, 0);
        lv_obj_set_style_text_color(title, th->label, 0);
        lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);

        lv_obj_t *sub = lv_label_create(parent);
        lv_label_set_text(sub, "1.43C AMOLED · Taptic OS");
        lv_obj_set_width(sub, 340);
        lv_obj_set_pos(sub, 63, 156);
        lv_obj_set_style_text_font(sub, UI_FONT_CN_CAPTION, 0);
        lv_obj_set_style_text_color(sub, th->muted, 0);
        lv_obj_set_style_text_align(sub, LV_TEXT_ALIGN_CENTER, 0);

        lv_obj_t *author = lv_label_create(parent);
        lv_label_set_text(author, "作者：Reach");
        lv_obj_set_width(author, 300);
        lv_obj_set_pos(author, 83, 186);
        lv_obj_set_style_text_font(author, UI_FONT_CN_CAPTION, 0);
        lv_obj_set_style_text_color(author, th->accent, 0);
        lv_obj_set_style_text_align(author, LV_TEXT_ALIGN_CENTER, 0);

        lv_obj_t *ver = tile_btn_create(parent, 103, 228, 260, 64,
                                        th->surface, th->label, "版本 1.0.0", NULL, NULL, NULL);
        lv_obj_add_event_cb(ver, on_about_ver_clicked, LV_EVENT_CLICKED, NULL);

        s_about_hint = lv_label_create(parent);
        lv_label_set_text(s_about_hint, "ESP32-S3 · 9R LRA · NFC");
        lv_obj_set_width(s_about_hint, 340);
        lv_obj_set_pos(s_about_hint, 63, 316);
        lv_obj_set_style_text_font(s_about_hint, UI_FONT_CN_CAPTION, 0);
        lv_obj_set_style_text_color(s_about_hint, th->muted, 0);
        lv_obj_set_style_text_align(s_about_hint, LV_TEXT_ALIGN_CENTER, 0);
        return true;
    }

    /* Signature TactOrb Circular Native Object: 360-degree Precision Fidget Dial */
    if (name && strcmp(name, "棘轮") == 0) {
        return build_fidget_dial(parent);
    }

    if (!name || (strcmp(name, "骰子") && strcmp(name, "木鱼") && strcmp(name, "电子宠物"))) return false;

    if (strcmp(name, "木鱼") == 0) {
        /* 1. Expanding warm amber sound ripple behind the wooden fish */
        s_wood_ring = lv_obj_create(parent);
        lv_obj_set_size(s_wood_ring, 190, 190);
        lv_obj_set_pos(s_wood_ring, 131, 149);
        lv_obj_set_style_radius(s_wood_ring, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(s_wood_ring, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(s_wood_ring, 3, 0);
        lv_obj_set_style_border_color(s_wood_ring, th->accent, 0);
        lv_obj_set_style_border_opa(s_wood_ring, 0, 0);
        lv_obj_clear_flag(s_wood_ring, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        /* 2. High-res realistic wooden fish sprite (236x178, anti-aliased RGBA) */
        s_wood_body = lv_img_create(parent);
        lv_img_set_src(s_wood_body, &s_woodfish_img_dsc);
        lv_obj_set_pos(s_wood_body, 112, 168);
        lv_img_set_pivot(s_wood_body, 118, 96);
        lv_obj_clear_flag(s_wood_body, LV_OBJ_FLAG_CLICKABLE);

        /* 3. Separate wooden mallet sprite pivoting around its right handle end */
        s_wood_mallet = lv_img_create(parent);
        lv_img_set_src(s_wood_mallet, &s_mallet_img_dsc);
        lv_obj_set_pos(s_wood_mallet, 218, 108);
        lv_img_set_pivot(s_wood_mallet, 170, 106);
        lv_obj_clear_flag(s_wood_mallet, LV_OBJ_FLAG_CLICKABLE);

        /* 4. Large comfortable transparent tap zone covering wooden fish & mallet */
        lv_obj_t *hit = lv_obj_create(parent);
        lv_obj_remove_style_all(hit);
        lv_obj_set_size(hit, 310, 260);
        lv_obj_set_pos(hit, 78, 102);
        lv_obj_add_flag(hit, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_clear_flag(hit, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(hit, toy_clicked, LV_EVENT_PRESSED, (void *)name);

        /* 5. Shared anti-aliased "功德+1" alpha sprite + 16-slot diagonal fountain pool */
        memset(s_wood_burst, 0, sizeof(s_wood_burst));
        s_wood_lane_idx = 0;
        s_wood_last_tap_ms = 0;
        s_wood_combo = 0;

        lv_obj_t *tmp_lbl = lv_label_create(parent);
        lv_obj_set_pos(tmp_lbl, 0, 0);
        lv_obj_set_style_bg_opa(tmp_lbl, LV_OPA_TRANSP, 0);
        lv_obj_set_style_pad_all(tmp_lbl, 4, 0);
        lv_obj_set_style_text_font(tmp_lbl, UI_FONT_CN_BODY, 0);
        lv_obj_set_style_text_color(tmp_lbl, lv_color_white(), 0);
        lv_label_set_text(tmp_lbl, "功德+1");
        lv_obj_update_layout(tmp_lbl);

        uint32_t need = lv_snapshot_buf_size_needed(tmp_lbl, LV_IMG_CF_TRUE_COLOR_ALPHA);
        if (s_wood_merit_buf) {
            heap_caps_free(s_wood_merit_buf);
            s_wood_merit_buf = NULL;
        }
        if (need > 0) {
            s_wood_merit_buf = (uint8_t *)heap_caps_malloc(need, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (s_wood_merit_buf) {
                if (lv_snapshot_take_to_buf(tmp_lbl, LV_IMG_CF_TRUE_COLOR_ALPHA,
                                            &s_wood_merit_dsc, s_wood_merit_buf, need) != LV_RES_OK) {
                    heap_caps_free(s_wood_merit_buf);
                    s_wood_merit_buf = NULL;
                    memset(&s_wood_merit_dsc, 0, sizeof(s_wood_merit_dsc));
                }
            }
        }
        lv_obj_del(tmp_lbl);

        if (s_wood_merit_buf && s_wood_merit_dsc.header.w > 0) {
            lv_coord_t piv_x = (lv_coord_t)(s_wood_merit_dsc.header.w / 2);
            lv_coord_t piv_y = (lv_coord_t)(s_wood_merit_dsc.header.h / 2);
            for (int i = 0; i < WOOD_BURST_MAX; i++) {
                lv_obj_t *img = lv_img_create(parent);
                lv_img_set_src(img, &s_wood_merit_dsc);
                lv_img_set_pivot(img, piv_x, piv_y);
                lv_img_set_antialias(img, true);
                lv_obj_set_style_img_recolor_opa(img, LV_OPA_COVER, 0);
                lv_obj_add_flag(img, LV_OBJ_FLAG_HIDDEN);
                lv_obj_clear_flag(img, LV_OBJ_FLAG_CLICKABLE);
                s_wood_burst[i].img = img;
            }
            s_wood_burst_timer = lv_timer_create(wood_burst_timer_cb, 16, NULL);
            if (s_wood_burst_timer) lv_timer_pause(s_wood_burst_timer);
        }

        s_toy_value = lv_label_create(parent);
        lv_label_set_text_fmt(s_toy_value, "功德 +%u", s_wood_count);
        lv_obj_set_style_text_font(s_toy_value, UI_FONT_CN_BODY, 0);
        lv_obj_set_style_text_color(s_toy_value, th->accent, 0);
        lv_obj_align(s_toy_value, LV_ALIGN_TOP_MID, 0, 366);
    } else if (strcmp(name, "骰子") == 0) {
        dice3d_build(parent);
    } else {
        /* Expressive Soft Orb Companion Pet with blinking eyes & rosy cheeks */
        lv_obj_t *pet = lv_btn_create(parent);
        lv_obj_set_size(pet, 200, 200);
        lv_obj_set_pos(pet, 133, 122);
        lv_obj_set_style_radius(pet, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(pet, th->surface, 0);
        lv_obj_set_style_border_width(pet, 2, 0);
        lv_obj_set_style_border_color(pet, th->accent, 0);
        lv_obj_set_style_border_opa(pet, LV_OPA_70, 0);
        lv_obj_set_style_shadow_width(pet, 0, 0);
        lv_obj_set_style_pad_all(pet, 0, 0);
        lv_obj_add_flag(pet, LV_OBJ_FLAG_EVENT_BUBBLE);
        orb_press_fx(pet, 88);
        orb_no_tap(pet);
        lv_obj_add_event_cb(pet, toy_clicked, LV_EVENT_CLICKED, (void *)name);

        s_pet_eye_l = lv_obj_create(pet);
        lv_obj_set_style_radius(s_pet_eye_l, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(s_pet_eye_l, th->accent, 0);
        lv_obj_set_style_bg_opa(s_pet_eye_l, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(s_pet_eye_l, 0, 0);
        lv_obj_clear_flag(s_pet_eye_l, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        s_pet_eye_r = lv_obj_create(pet);
        lv_obj_set_style_radius(s_pet_eye_r, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(s_pet_eye_r, th->accent, 0);
        lv_obj_set_style_bg_opa(s_pet_eye_r, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(s_pet_eye_r, 0, 0);
        lv_obj_clear_flag(s_pet_eye_r, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        s_pet_cheek_l = lv_obj_create(pet);
        lv_obj_set_size(s_pet_cheek_l, 22, 10);
        lv_obj_set_pos(s_pet_cheek_l, 32, 112);
        lv_obj_set_style_radius(s_pet_cheek_l, 5, 0);
        lv_obj_set_style_bg_color(s_pet_cheek_l, th->pink, 0);
        lv_obj_set_style_border_width(s_pet_cheek_l, 0, 0);
        lv_obj_clear_flag(s_pet_cheek_l, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        s_pet_cheek_r = lv_obj_create(pet);
        lv_obj_set_size(s_pet_cheek_r, 22, 10);
        lv_obj_set_pos(s_pet_cheek_r, 146, 112);
        lv_obj_set_style_radius(s_pet_cheek_r, 5, 0);
        lv_obj_set_style_bg_color(s_pet_cheek_r, th->pink, 0);
        lv_obj_set_style_border_width(s_pet_cheek_r, 0, 0);
        lv_obj_clear_flag(s_pet_cheek_r, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *mouth = lv_obj_create(pet);
        lv_obj_set_size(mouth, 18, 6);
        lv_obj_set_pos(mouth, 91, 120);
        lv_obj_set_style_radius(mouth, 3, 0);
        lv_obj_set_style_bg_color(mouth, th->accent, 0);
        lv_obj_set_style_bg_opa(mouth, LV_OPA_70, 0);
        lv_obj_set_style_border_width(mouth, 0, 0);
        lv_obj_clear_flag(mouth, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        pet_set_mood(false, false);
        s_pet_next_blink_ms = lv_tick_get() + 2800;
        s_pet_blinking = false;

        s_toy_value = lv_label_create(parent);
        lv_label_set_text(s_toy_value, "摸摸我");
        lv_obj_set_style_text_font(s_toy_value, UI_FONT_CN_BODY, 0);
        lv_obj_set_style_text_color(s_toy_value, th->muted, 0);
        lv_obj_align(s_toy_value, LV_ALIGN_TOP_MID, 0, 356);
    }
    return true;
}

static void build_stub(lv_obj_t *parent, const char *param)
{
    if (build_toy(parent, param)) return;
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    page_header(parent, param ? param : "功能");

    lv_obj_t *t = lv_label_create(parent);
    lv_label_set_text(t, "界面入口");
    lv_obj_set_style_text_font(t, &tactorb_cn24, 0);
    lv_obj_set_style_text_color(t, th->label, 0);
    lv_obj_align(t, LV_ALIGN_CENTER, 0, -24);

    lv_obj_t *s = lv_label_create(parent);
    lv_label_set_text(s, "实机服务待接入");
    lv_obj_set_style_text_font(s, &tactorb_cn24, 0);
    lv_obj_set_style_text_color(s, th->muted, 0);
    lv_obj_align(s, LV_ALIGN_CENTER, 0, 18);
}

/* ================= WIFI & SNTP PROVISIONING ================= */

static lv_obj_t *s_wifi_root = NULL;
static bsp_wifi_state_t s_wifi_last_state = BSP_WIFI_STATE_UNCONFIGURED;
static uint32_t s_wifi_last_sync_seq = 0;
static uint8_t s_wifi_last_saved_cnt = 0;
static char s_wifi_last_ssid[33] = {0};
static uint8_t s_wifi_qr_mode = 0; /* 0 = WIFI: join SoftAP QR, 1 = http://192.168.4.1 QR */

/* Static 1-bit indexed image buffer in PSRAM for razor-sharp 176x176 QR code (zero heap fragmentation) */
#define WIFI_QR_PX 176
static EXT_RAM_BSS_ATTR uint8_t s_wifi_qr_buf[LV_IMG_BUF_SIZE_INDEXED_1BIT(WIFI_QR_PX, WIFI_QR_PX)];
static lv_img_dsc_t s_wifi_qr_dsc = {
    .header.always_zero = 0,
    .header.w = WIFI_QR_PX,
    .header.h = WIFI_QR_PX,
    .header.cf = LV_IMG_CF_INDEXED_1BIT,
    .data_size = sizeof(s_wifi_qr_buf),
    .data = s_wifi_qr_buf,
};

static bool wifi_render_qr(const char *text)
{
    uint8_t tmp[qrcodegen_BUFFER_LEN_FOR_VERSION(6)];
    uint8_t qr[qrcodegen_BUFFER_LEN_FOR_VERSION(6)];
    if (!qrcodegen_encodeText(text, tmp, qr, qrcodegen_Ecc_MEDIUM,
                              1, 6, qrcodegen_Mask_AUTO, true)) {
        return false;
    }
    int qsz = qrcodegen_getSize(qr);
    /* Palette: index 0 = pure white (#FFFFFF), index 1 = pure black (#000000) */
    lv_color32_t *pal = (lv_color32_t *)s_wifi_qr_buf;
    pal[0].full = 0xFFFFFFFFU;
    pal[1].full = 0xFF000000U;

    uint8_t *pixels = s_wifi_qr_buf + 8;
    const int stride = (WIFI_QR_PX + 7) / 8;
    memset(pixels, 0, (size_t)(stride * WIFI_QR_PX)); /* all white */

    /* Integer module scale with >= 2-module quiet zone inside image (+ white card border) */
    int scale = WIFI_QR_PX / (qsz + 4);
    if (scale < 2) scale = 2;
    int draw_px = qsz * scale;
    int off = (WIFI_QR_PX - draw_px) / 2;

    for (int my = 0; my < qsz; my++) {
        for (int mx = 0; mx < qsz; mx++) {
            if (!qrcodegen_getModule(qr, mx, my)) continue;
            int y0 = off + my * scale;
            int x0 = off + mx * scale;
            for (int dy = 0; dy < scale; dy++) {
                uint8_t *row = pixels + (y0 + dy) * stride;
                for (int dx = 0; dx < scale; dx++) {
                    int px = x0 + dx;
                    row[px >> 3] |= (uint8_t)(0x80U >> (px & 7));
                }
            }
        }
    }
    return true;
}

static void build_wifi_content(void);

static void on_wifi_portal_start(lv_event_t *e)
{
    (void)e;
    s_wifi_qr_mode = 0;
    bsp_haptic_play_async(HAP_CONFIRM);
    bsp_wifi_time_start_portal();
    build_wifi_content();
}

static void on_wifi_portal_stop(lv_event_t *e)
{
    (void)e;
    bsp_haptic_play_async(HAP_CONFIRM);
    bsp_wifi_time_stop_portal();
    build_wifi_content();
}

static void on_wifi_qr_toggle(lv_event_t *e)
{
    (void)e;
    s_wifi_qr_mode ^= 1U;
    bsp_haptic_play_async(HAP_SELECTION);
    bsp_audio_play_tick_async();
    build_wifi_content();
}

static void on_wifi_switch_saved(lv_event_t *e)
{
    (void)e;
    size_t cnt = bsp_wifi_time_get_saved_count();
    if (cnt < 2) return;
    bsp_wifi_time_status_t wt = {0};
    bsp_wifi_time_get_status(&wt);
    size_t cur = 0;
    char tmp[33];
    for (size_t i = 0; i < cnt; i++) {
        if (bsp_wifi_time_get_saved_ssid(i, tmp, sizeof(tmp)) && strcmp(tmp, wt.ssid) == 0) {
            cur = i;
            break;
        }
    }
    size_t next = (cur + 1) % cnt;
    bsp_haptic_play_async(HAP_SELECTION);
    bsp_audio_play_tick_async();
    bsp_wifi_time_connect_saved(next);
    build_wifi_content();
}

static void on_wifi_forget(lv_event_t *e)
{
    (void)e;
    bsp_wifi_time_forget();
    build_wifi_content();
}

static void build_wifi_content(void)
{
    if (!s_wifi_root) return;
    lv_obj_clean(s_wifi_root);

    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    bsp_wifi_time_status_t wt = {0};
    bsp_wifi_time_get_status(&wt);
    s_wifi_last_state = wt.state;
    s_wifi_last_sync_seq = wt.sync_seq;
    s_wifi_last_saved_cnt = wt.saved_count;
    snprintf(s_wifi_last_ssid, sizeof(s_wifi_last_ssid), "%s", wt.ssid);

    page_header(s_wifi_root, wt.state == BSP_WIFI_STATE_PORTAL ? "扫码配网" : "Wi-Fi");

    if (wt.state == BSP_WIFI_STATE_PORTAL) {
        const char *payload = (s_wifi_qr_mode == 0)
            ? "WIFI:T:nopass;S:TactOrb-Setup;;"
            : "http://192.168.4.1";

        /* Pure white rounded card for instant iPhone/Android camera recognition */
        lv_obj_t *card = lv_btn_create(s_wifi_root);
        lv_obj_set_size(card, 192, 192);
        lv_obj_set_pos(card, 137, 84);
        lv_obj_set_style_radius(card, 20, 0);
        lv_obj_set_style_bg_color(card, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(card, 0, 0);
        lv_obj_set_style_shadow_width(card, 0, 0);
        lv_obj_set_style_pad_all(card, 0, 0);
        lv_obj_add_flag(card, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_add_event_cb(card, on_wifi_qr_toggle, LV_EVENT_CLICKED, NULL);

        if (wifi_render_qr(payload)) {
            lv_obj_t *img = lv_img_create(card);
            lv_img_set_src(img, &s_wifi_qr_dsc);
            lv_obj_center(img);
        }

        lv_obj_t *step = lv_label_create(s_wifi_root);
        lv_label_set_text(step, s_wifi_qr_mode == 0
                          ? "1. 扫码加入 TactOrb-Setup"
                          : "2. 扫码打开 192.168.4.1");
        lv_obj_set_width(step, 360);
        lv_obj_set_pos(step, 53, 286);
        lv_obj_set_style_text_font(step, UI_FONT_CN_CAPTION, 0);
        lv_obj_set_style_text_color(step, th->blue, 0);
        lv_obj_set_style_text_align(step, LV_TEXT_ALIGN_CENTER, 0);

        lv_obj_t *tip = lv_label_create(s_wifi_root);
        lv_label_set_text(tip, s_wifi_qr_mode == 0
                          ? "未弹窗？点二维码切网址码"
                          : "点二维码切回热点码");
        lv_obj_set_width(tip, 340);
        lv_obj_set_pos(tip, 63, 316);
        lv_obj_set_style_text_font(tip, UI_FONT_CN_CAPTION, 0);
        lv_obj_set_style_text_color(tip, th->muted, 0);
        lv_obj_set_style_text_align(tip, LV_TEXT_ALIGN_CENTER, 0);

        lv_obj_t *stop = edge_btn_create(s_wifi_root, "关闭热点", th->surface, th->label, NULL);
        orb_no_tap(stop);
        lv_obj_add_event_cb(stop, on_wifi_portal_stop, LV_EVENT_CLICKED, NULL);
    } else {
        lv_obj_t *ssid = lv_label_create(s_wifi_root);
        lv_label_set_text(ssid, wt.has_saved_ssid ? wt.ssid : "未配置网络");
        lv_obj_set_size(ssid, 340, UI_FONT_CN_BODY->line_height);
        lv_label_set_long_mode(ssid, LV_LABEL_LONG_DOT);
        lv_obj_set_pos(ssid, 63, 102);
        lv_obj_set_style_text_font(ssid, UI_FONT_CN_BODY, 0);
        lv_obj_set_style_text_color(ssid, th->label, 0);
        lv_obj_set_style_text_align(ssid, LV_TEXT_ALIGN_CENTER, 0);

        lv_obj_t *st_lbl = lv_label_create(s_wifi_root);
        char sbuf[88];
        if (wt.state == BSP_WIFI_STATE_CONNECTED && wt.ip_str[0]) {
            snprintf(sbuf, sizeof(sbuf), "%s · %s", wt.status_msg, wt.ip_str);
        } else if (wt.saved_count > 0) {
            snprintf(sbuf, sizeof(sbuf), "%s · 已记住 %u 个", wt.status_msg, (unsigned)wt.saved_count);
        } else {
            snprintf(sbuf, sizeof(sbuf), "%s", wt.status_msg);
        }
        lv_label_set_text(st_lbl, sbuf);
        lv_obj_set_width(st_lbl, 360);
        lv_obj_set_pos(st_lbl, 53, 142);
        lv_obj_set_style_text_font(st_lbl, UI_FONT_CN_CAPTION, 0);
        lv_obj_set_style_text_color(st_lbl,
            wt.state == BSP_WIFI_STATE_CONNECTED ? th->green : th->muted, 0);
        lv_obj_set_style_text_align(st_lbl, LV_TEXT_ALIGN_CENTER, 0);

        lv_obj_t *prov = tile_btn_create(s_wifi_root, 53, 192, 360, 68,
                                         th->blue, th->on_blue,
                                         "扫码配网", NULL, NULL, NULL);
        orb_no_tap(prov);
        lv_obj_add_event_cb(prov, on_wifi_portal_start, LV_EVENT_CLICKED, NULL);

        if (wt.saved_count > 1) {
            char sw_lbl[48];
            snprintf(sw_lbl, sizeof(sw_lbl), "切换已存 Wi-Fi (%u)", (unsigned)wt.saved_count);
            lv_obj_t *sw = tile_btn_create(s_wifi_root, 63, 272, 340, 58,
                                           th->surface, th->label,
                                           sw_lbl, NULL, NULL, NULL);
            orb_no_tap(sw);
            lv_obj_add_event_cb(sw, on_wifi_switch_saved, LV_EVENT_CLICKED, NULL);
        }

        if (wt.has_saved_ssid) {
            int fy = (wt.saved_count > 1) ? 342 : 286;
            lv_obj_t *fgt = tile_btn_create(s_wifi_root, 103, fy, 260, 56,
                                            th->surface, th->pink,
                                            "忽略当前网络", NULL, NULL, NULL);
            lv_obj_add_event_cb(fgt, on_wifi_forget, LV_EVENT_CLICKED, NULL);
        }
    }
}

static void build_wifi(lv_obj_t *parent)
{
    s_wifi_root = parent;
    build_wifi_content();
}

static void tick_wifi(void)
{
    if (!s_wifi_root) return;
    bsp_wifi_time_status_t wt = {0};
    bsp_wifi_time_get_status(&wt);
    if (wt.state != s_wifi_last_state || wt.sync_seq != s_wifi_last_sync_seq ||
        wt.saved_count != s_wifi_last_saved_cnt || strcmp(wt.ssid, s_wifi_last_ssid) != 0) {
        build_wifi_content();
    }
}

/* ================= MAGNETIC DOCK MODE (StandBy x Braun Desktop Object) ================= */

static lv_obj_t *s_dock_root = NULL;
static lv_obj_t *s_dock_time_lbl = NULL;
static lv_obj_t *s_dock_bat_lbl = NULL;
static lv_obj_t *s_dock_arc = NULL;
static lv_obj_t *s_dock_eye_l = NULL;
static lv_obj_t *s_dock_eye_r = NULL;
static bool s_dock_smile = false;
static uint32_t s_dock_last_bat_ms = 0;
static uint32_t s_dock_next_blink_ms = 0;
static bool s_dock_arc_swept = false;

static void build_dock_content(void);
static void tick_dock(void);

static void dock_arc_val_cb(void *var, int32_t v)
{
    if (!var || (lv_obj_t *)var != s_dock_arc) return;
    lv_arc_set_value((lv_obj_t *)var, (int16_t)LV_CLAMP(0, v, 100));
}

static void dock_arc_breathe_cb(void *var, int32_t v)
{
    if (!var || (lv_obj_t *)var != s_dock_arc) return;
    lv_opa_t opa = (lv_opa_t)LV_CLAMP(110, v, 255);
    lv_obj_set_style_arc_opa(s_dock_arc, opa, LV_PART_INDICATOR);
    if (s_dock_bat_lbl) {
        lv_opa_t lbl_opa = (lv_opa_t)(165 + ((int)(opa - 110) * 90) / 145);
        lv_obj_set_style_text_opa(s_dock_bat_lbl, lbl_opa, 0);
    }
}

static void dock_eye_blink_cb(void *var, int32_t h)
{
    (void)var;
    if (!s_dock_eye_l || !s_dock_eye_r) return;
    lv_coord_t hh = (lv_coord_t)LV_CLAMP(6, h, 68);
    lv_coord_t y = (lv_coord_t)(220 - hh / 2);
    lv_coord_t rad = (hh < 26) ? (hh / 2) : 13;
    lv_obj_set_height(s_dock_eye_l, hh);
    lv_obj_set_y(s_dock_eye_l, y);
    lv_obj_set_style_radius(s_dock_eye_l, rad, 0);
    lv_obj_set_height(s_dock_eye_r, hh);
    lv_obj_set_y(s_dock_eye_r, y);
    lv_obj_set_style_radius(s_dock_eye_r, rad, 0);
}

static void dock_eye_glow_cb(void *var, int32_t v)
{
    (void)var;
    if (!s_dock_eye_l || !s_dock_eye_r) return;
    lv_opa_t opa = (lv_opa_t)LV_CLAMP(170, v, 255);
    lv_obj_set_style_bg_opa(s_dock_eye_l, opa, 0);
    lv_obj_set_style_bg_opa(s_dock_eye_r, opa, 0);
}

static void dock_fade_text_cb(void *var, int32_t v)
{
    if (!var) return;
    lv_obj_set_style_text_opa((lv_obj_t *)var, (lv_opa_t)LV_CLAMP(0, v, 255), 0);
}

static void dock_stop_anims(void)
{
    if (s_dock_arc) lv_anim_del(s_dock_arc, NULL);
    if (s_dock_eye_l) lv_anim_del(s_dock_eye_l, NULL);
    if (s_dock_eye_r) lv_anim_del(s_dock_eye_r, NULL);
    if (s_dock_time_lbl) lv_anim_del(s_dock_time_lbl, NULL);
    if (s_dock_bat_lbl) lv_anim_del(s_dock_bat_lbl, NULL);
}

static void on_dock_ai_clicked(lv_event_t *e)
{
    (void)e;
    bsp_haptic_play_async(HAP_SELECTION);
    app_ui_nav_go(APP_UI_PAGE_AI, NULL);
}

static void on_dock_toggle_mode(lv_event_t *e)
{
    (void)e;
    s_dock_smile = !s_dock_smile;
    bsp_haptic_play_async(HAP_SELECTION);
    bsp_audio_play_tick_async();
    build_dock_content();
    tick_dock();
}

static void build_dock_content(void)
{
    if (!s_dock_root) return;
    dock_stop_anims();
    lv_obj_clean(s_dock_root);
    s_dock_time_lbl = NULL;
    s_dock_bat_lbl = NULL;
    s_dock_arc = NULL;
    s_dock_eye_l = NULL;
    s_dock_eye_r = NULL;
    s_dock_last_bat_ms = 0;
    s_dock_arc_swept = false;
    s_dock_next_blink_ms = lv_tick_get() + 1800 + (esp_random() % 1600);

    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());

    /* Ultra-thin outer Pistachio Sage charging progress ring */
    s_dock_arc = lv_arc_create(s_dock_root);
    lv_obj_set_size(s_dock_arc, 456, 456);
    lv_obj_center(s_dock_arc);
    lv_arc_set_rotation(s_dock_arc, 270);
    lv_arc_set_bg_angles(s_dock_arc, 0, 360);
    lv_arc_set_range(s_dock_arc, 0, 100);
    lv_arc_set_value(s_dock_arc, 0);
    lv_obj_set_style_arc_width(s_dock_arc, 4, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_dock_arc, th->surface, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_dock_arc, 5, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_dock_arc, th->green, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_dock_arc, true, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_dock_arc, LV_OPA_TRANSP, LV_PART_KNOB);
    lv_obj_set_style_bg_opa(s_dock_arc, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_dock_arc, 0, 0);
    lv_obj_clear_flag(s_dock_arc, LV_OBJ_FLAG_CLICKABLE);

    /* Continuous subtle breathing pulse on the outer charging ring */
    lv_anim_t a_br;
    lv_anim_init(&a_br);
    lv_anim_set_var(&a_br, s_dock_arc);
    lv_anim_set_exec_cb(&a_br, dock_arc_breathe_cb);
    lv_anim_set_values(&a_br, 255, 130);
    lv_anim_set_time(&a_br, 1500);
    lv_anim_set_playback_time(&a_br, 1500);
    lv_anim_set_repeat_count(&a_br, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_path_cb(&a_br, lv_anim_path_ease_in_out);
    lv_anim_start(&a_br);

    if (s_dock_smile) {
        /* Minimalist OLED Glowing Companion Eyes (with gentle glow + natural blinking) */
        s_dock_eye_l = lv_obj_create(s_dock_root);
        lv_obj_set_size(s_dock_eye_l, 26, 68);
        lv_obj_set_pos(s_dock_eye_l, 152, 186);
        lv_obj_set_style_radius(s_dock_eye_l, 13, 0);
        lv_obj_set_style_bg_color(s_dock_eye_l, th->accent, 0);
        lv_obj_set_style_bg_opa(s_dock_eye_l, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(s_dock_eye_l, 0, 0);
        lv_obj_clear_flag(s_dock_eye_l, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        s_dock_eye_r = lv_obj_create(s_dock_root);
        lv_obj_set_size(s_dock_eye_r, 26, 68);
        lv_obj_set_pos(s_dock_eye_r, 288, 186);
        lv_obj_set_style_radius(s_dock_eye_r, 13, 0);
        lv_obj_set_style_bg_color(s_dock_eye_r, th->accent, 0);
        lv_obj_set_style_bg_opa(s_dock_eye_r, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(s_dock_eye_r, 0, 0);
        lv_obj_clear_flag(s_dock_eye_r, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        /* Eyes open smoothly on entry */
        lv_anim_t a_open;
        lv_anim_init(&a_open);
        lv_anim_set_var(&a_open, s_dock_eye_l);
        lv_anim_set_exec_cb(&a_open, dock_eye_blink_cb);
        lv_anim_set_values(&a_open, 8, 68);
        lv_anim_set_time(&a_open, 240);
        lv_anim_set_path_cb(&a_open, lv_anim_path_overshoot);
        lv_anim_start(&a_open);

        /* Soft warm breathing glow on companion eyes */
        lv_anim_t a_glow;
        lv_anim_init(&a_glow);
        lv_anim_set_var(&a_glow, s_dock_eye_r);
        lv_anim_set_exec_cb(&a_glow, dock_eye_glow_cb);
        lv_anim_set_values(&a_glow, 255, 185);
        lv_anim_set_time(&a_glow, 1800);
        lv_anim_set_playback_time(&a_glow, 1800);
        lv_anim_set_repeat_count(&a_glow, LV_ANIM_REPEAT_INFINITE);
        lv_anim_set_path_cb(&a_glow, lv_anim_path_ease_in_out);
        lv_anim_start(&a_glow);

        s_dock_bat_lbl = lv_label_create(s_dock_root);
        lv_label_set_text(s_dock_bat_lbl, "充电中");
        lv_obj_set_width(s_dock_bat_lbl, 240);
        lv_obj_set_pos(s_dock_bat_lbl, 113, 356);
        lv_obj_set_style_text_font(s_dock_bat_lbl, UI_FONT_CN_CAPTION, 0);
        lv_obj_set_style_text_color(s_dock_bat_lbl, th->green, 0);
        lv_obj_set_style_text_align(s_dock_bat_lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_clear_flag(s_dock_bat_lbl, LV_OBJ_FLAG_CLICKABLE);
    } else {
        /* StandBy x Braun Desktop Clock: pure centered numerals + subtle charging pill */
        s_dock_time_lbl = lv_label_create(s_dock_root);
        lv_label_set_text(s_dock_time_lbl, "--:--");
        lv_obj_set_size(s_dock_time_lbl, 400, 128);
        lv_obj_align(s_dock_time_lbl, LV_ALIGN_CENTER, 0, -14);
        lv_obj_set_style_text_font(s_dock_time_lbl, UI_FONT_DISPLAY_116, 0);
        lv_obj_set_style_text_color(s_dock_time_lbl, th->label, 0);
        lv_obj_set_style_text_align(s_dock_time_lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_opa(s_dock_time_lbl, LV_OPA_TRANSP, 0);
        lv_obj_clear_flag(s_dock_time_lbl, LV_OBJ_FLAG_CLICKABLE);

        lv_anim_t a_fade;
        lv_anim_init(&a_fade);
        lv_anim_set_var(&a_fade, s_dock_time_lbl);
        lv_anim_set_exec_cb(&a_fade, dock_fade_text_cb);
        lv_anim_set_values(&a_fade, 0, 255);
        lv_anim_set_time(&a_fade, 260);
        lv_anim_set_path_cb(&a_fade, lv_anim_path_ease_out);
        lv_anim_start(&a_fade);

        s_dock_bat_lbl = lv_label_create(s_dock_root);
        lv_label_set_text(s_dock_bat_lbl, "充电中");
        lv_obj_set_width(s_dock_bat_lbl, 280);
        lv_obj_set_pos(s_dock_bat_lbl, 93, 316);
        lv_obj_set_style_text_font(s_dock_bat_lbl, UI_FONT_CN_CAPTION, 0);
        lv_obj_set_style_text_color(s_dock_bat_lbl, th->green, 0);
        lv_obj_set_style_text_align(s_dock_bat_lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_clear_flag(s_dock_bat_lbl, LV_OBJ_FLAG_CLICKABLE);
    }

    /* Full-screen effortless tap toggles Clock <-> Companion Eyes */
    lv_obj_t *hit = lv_obj_create(s_dock_root);
    lv_obj_remove_style_all(hit);
    lv_obj_set_size(hit, 466, 466);
    lv_obj_set_pos(hit, 0, 0);
    lv_obj_add_flag(hit, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_clear_flag(hit, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(hit, on_dock_toggle_mode, LV_EVENT_CLICKED, NULL);

    /* Subtle bottom TactOrb desktop companion voice pill (sits above full-screen toggle) */
    lv_obj_t *ai_pill = lv_btn_create(s_dock_root);
    lv_obj_set_size(ai_pill, 148, 42);
    lv_obj_align(ai_pill, LV_ALIGN_BOTTOM_MID, 0, -34);
    lv_obj_set_style_radius(ai_pill, 21, 0);
    lv_obj_set_style_bg_color(ai_pill, th->surface, 0);
    lv_obj_set_style_bg_opa(ai_pill, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(ai_pill, 1, 0);
    lv_obj_set_style_border_color(ai_pill, th->pink, 0);
    lv_obj_set_style_border_opa(ai_pill, LV_OPA_60, 0);
    lv_obj_set_style_shadow_width(ai_pill, 0, 0);
    lv_obj_set_style_pad_all(ai_pill, 0, 0);
    orb_press_fx(ai_pill, 16);
    lv_obj_add_event_cb(ai_pill, on_dock_ai_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *ai_dot = lv_obj_create(ai_pill);
    lv_obj_set_size(ai_dot, 8, 8);
    lv_obj_align(ai_dot, LV_ALIGN_LEFT_MID, 18, 0);
    lv_obj_set_style_radius(ai_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(ai_dot, th->pink, 0);
    lv_obj_set_style_border_width(ai_dot, 0, 0);
    lv_obj_clear_flag(ai_dot, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *ai_lbl = lv_label_create(ai_pill);
    lv_label_set_text(ai_lbl, "TactOrb");
    lv_obj_set_style_text_font(ai_lbl, UI_FONT_CN_CAPTION, 0);
    lv_obj_set_style_text_color(ai_lbl, th->pink, 0);
    lv_obj_align(ai_lbl, LV_ALIGN_CENTER, 8, 0);
    lv_obj_clear_flag(ai_lbl, LV_OBJ_FLAG_CLICKABLE);
}

static void tick_dock(void)
{
    if (!s_dock_root) return;
    if (s_dock_time_lbl) {
        time_t now = time(NULL);
        struct tm tmv;
        localtime_r(&now, &tmv);
        char buf[16];
        if (time_is_valid()) {
            snprintf(buf, sizeof(buf), "%02d:%02d", tmv.tm_hour, tmv.tm_min);
        } else {
            snprintf(buf, sizeof(buf), "--:--");
        }
        if (strcmp(lv_label_get_text(s_dock_time_lbl), buf) != 0) {
            lv_label_set_text(s_dock_time_lbl, buf);
        }
    }
    uint32_t ms = lv_tick_get();
    /* Natural periodic blink for companion eyes */
    if (s_dock_smile && s_dock_eye_l && s_dock_eye_r &&
        s_dock_next_blink_ms && (int32_t)(ms - s_dock_next_blink_ms) >= 0) {
        s_dock_next_blink_ms = ms + 2800 + (esp_random() % 2200);
        lv_anim_del(s_dock_eye_l, dock_eye_blink_cb);
        lv_anim_t a_blink;
        lv_anim_init(&a_blink);
        lv_anim_set_var(&a_blink, s_dock_eye_l);
        lv_anim_set_exec_cb(&a_blink, dock_eye_blink_cb);
        lv_anim_set_values(&a_blink, 68, 6);
        lv_anim_set_time(&a_blink, 100);
        lv_anim_set_playback_time(&a_blink, 140);
        lv_anim_set_playback_delay(&a_blink, 30);
        lv_anim_set_path_cb(&a_blink, lv_anim_path_ease_in_out);
        lv_anim_start(&a_blink);
    }
    if (ms - s_dock_last_bat_ms >= 5000 || s_dock_last_bat_ms == 0) {
        s_dock_last_bat_ms = ms ? ms : 1;
        char buf[32];
        uint8_t pct = 0;
        bool charging = false;
        face_bat_text(buf, sizeof(buf), &pct, &charging);
        if (s_dock_arc) {
            int16_t cur = lv_arc_get_value(s_dock_arc);
            if (!s_dock_arc_swept || cur != (int16_t)pct) {
                uint32_t dur = s_dock_arc_swept ? 350U : 680U;
                s_dock_arc_swept = true;
                lv_anim_del(s_dock_arc, dock_arc_val_cb);
                lv_anim_t a_val;
                lv_anim_init(&a_val);
                lv_anim_set_var(&a_val, s_dock_arc);
                lv_anim_set_exec_cb(&a_val, dock_arc_val_cb);
                lv_anim_set_values(&a_val, cur, (int32_t)pct);
                lv_anim_set_time(&a_val, dur);
                lv_anim_set_path_cb(&a_val, lv_anim_path_ease_out);
                lv_anim_start(&a_val);
            }
        }
        if (s_dock_bat_lbl && strcmp(lv_label_get_text(s_dock_bat_lbl), buf) != 0) {
            lv_label_set_text(s_dock_bat_lbl, buf);
        }
    }
}

static void build_dock(lv_obj_t *parent)
{
    s_dock_root = parent;
    s_dock_smile = false;
    build_dock_content();
    tick_dock();
}

/* ================= public API ================= */

void app_ui_pages_build(app_ui_page_t page, lv_obj_t *parent, const char *param)
{
    ensure_trans_init();
    switch (page) {
        case APP_UI_PAGE_HOME:     build_home(parent); break;
        case APP_UI_PAGE_GLANCE:   build_glance(parent); break;
        case APP_UI_PAGE_TOOLS:    build_tools(parent); break;
        case APP_UI_PAGE_TOYS:     build_toys(parent); break;
        case APP_UI_PAGE_FOCUS:    app_ui_focus_build(parent); break;
        case APP_UI_PAGE_WIFI:     build_wifi(parent); break;
        case APP_UI_PAGE_DOCK:     build_dock(parent); break;
        case APP_UI_PAGE_EDIT:     build_edit(parent); break;
        case APP_UI_PAGE_QUICK:    build_quick(parent); break;
        case APP_UI_PAGE_LAUNCHER: build_launcher(parent); break;
        case APP_UI_PAGE_WALLET:   app_ui_wallet_build(parent); break;
        case APP_UI_PAGE_AI:       build_ai(parent); break;
        case APP_UI_PAGE_SETTINGS: build_settings(parent); break;
        case APP_UI_PAGE_STUB:     build_stub(parent, param); break;
        case APP_UI_PAGE_DIAG:     break; /* handled by the router */
    }
}

void app_ui_pages_tick(app_ui_page_t page)
{
    if (page == APP_UI_PAGE_STUB) {
        uint32_t now = lv_tick_get();
        /* Companion pet purring & natural eye blink */
        if (s_pet_purr_until_ms && s_toy_value) {
            if ((int32_t)(now - s_pet_purr_until_ms) >= 0) {
                s_pet_purr_until_ms = 0;
                s_pet_next_purr_ms = 0;
                pet_set_mood(false, false);
                lv_label_set_text(s_toy_value, "摸摸我");
            } else if (s_pet_next_purr_ms && (int32_t)(now - s_pet_next_purr_ms) >= 0) {
                s_pet_next_purr_ms = now + 200;
                bsp_haptic_play_async(BSP_HAPTIC_TICK);
            }
        } else if (s_pet_eye_l && s_pet_next_blink_ms && (int32_t)(now - s_pet_next_blink_ms) >= 0) {
            if (!s_pet_blinking) {
                s_pet_blinking = true;
                pet_set_mood(false, true);
                s_pet_next_blink_ms = now + 150;
            } else {
                s_pet_blinking = false;
                pet_set_mood(false, false);
                s_pet_next_blink_ms = now + 2600 + (esp_random() % 1800);
            }
        }
    }
    switch (page) {
        case APP_UI_PAGE_HOME:     tick_home(); break;
        case APP_UI_PAGE_SETTINGS: tick_haptic_detail(); break;
        case APP_UI_PAGE_EDIT:     tick_edit(); break;
        case APP_UI_PAGE_QUICK:    tick_quick(); break;
        case APP_UI_PAGE_WIFI:     tick_wifi(); break;
        case APP_UI_PAGE_DOCK:     tick_dock(); break;
        case APP_UI_PAGE_AI:       tick_ai(); break;
        case APP_UI_PAGE_WALLET:   app_ui_wallet_tick(); break;
        default: break;
    }
}

static void aod_colon_breathe_cb(void *var, int32_t v)
{
    (void)var;
    face_ctx_t *ctx = &s_home_ctx;
    if (!s_home_is_ambient || !ctx->dot1 || !ctx->dot2) return;
    int lv = LV_CLAMP(0, (int)v, 255);
    /* Pure bg_opa breathing on black OLED (zero software shadow blur overhead in AOD) */
    lv_opa_t core_opa = (lv_opa_t)(28 + (lv * 227) / 255);
    lv_obj_set_style_bg_opa(ctx->dot1, core_opa, 0);
    lv_obj_set_style_bg_opa(ctx->dot2, core_opa, 0);
}

void app_ui_pages_set_ambient(bool ambient)
{
    s_home_is_ambient = ambient;
    tick_home_focus_pill();
    face_ctx_t *ctx = &s_home_ctx;
    lv_opa_t digit_opa = ambient ? LV_OPA_80 : LV_OPA_COVER;
    if (ctx->hour_lbl) lv_obj_set_style_text_opa(ctx->hour_lbl, digit_opa, 0);
    if (ctx->min_lbl)  lv_obj_set_style_text_opa(ctx->min_lbl,  digit_opa, 0);
    if (ctx->hour_hand) lv_obj_set_style_line_opa(ctx->hour_hand, digit_opa, 0);
    if (ctx->min_hand)  lv_obj_set_style_line_opa(ctx->min_hand,  digit_opa, 0);

    if (ctx->dot1 && ctx->dot2) {
        lv_anim_del(ctx->dot1, aod_colon_breathe_cb);
        lv_obj_set_style_shadow_width(ctx->dot1, 0, 0);
        lv_obj_set_style_shadow_width(ctx->dot2, 0, 0);
        lv_obj_set_style_shadow_opa(ctx->dot1, LV_OPA_TRANSP, 0);
        lv_obj_set_style_shadow_opa(ctx->dot2, LV_OPA_TRANSP, 0);
        if (ambient) {
            aod_colon_breathe_cb(ctx->dot1, 255);

            lv_anim_t a;
            lv_anim_init(&a);
            lv_anim_set_var(&a, ctx->dot1);
            lv_anim_set_exec_cb(&a, aod_colon_breathe_cb);
            lv_anim_set_values(&a, 255, 0);
            lv_anim_set_time(&a, 1350);
            lv_anim_set_playback_time(&a, 1350);
            lv_anim_set_playback_delay(&a, 120);
            lv_anim_set_repeat_delay(&a, 120);
            lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
            lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
            lv_anim_start(&a);
        } else {
            lv_obj_set_style_bg_opa(ctx->dot1, LV_OPA_COVER, 0);
            lv_obj_set_style_bg_opa(ctx->dot2, LV_OPA_COVER, 0);
        }
    }

    for (int i = 0; i < 60; i++) {
        if (!ctx->ticks[i]) continue;
        if (ambient) lv_obj_add_flag(ctx->ticks[i], LV_OBJ_FLAG_HIDDEN);
        else         lv_obj_clear_flag(ctx->ticks[i], LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_t *aux[] = { ctx->bat_arc, ctx->arc, ctx->bat_lbl, ctx->date_lbl };
    for (size_t i = 0; i < sizeof(aux) / sizeof(aux[0]); i++) {
        if (!aux[i]) continue;
        if (ambient) lv_obj_add_flag(aux[i], LV_OBJ_FLAG_HIDDEN);
        else         lv_obj_clear_flag(aux[i], LV_OBJ_FLAG_HIDDEN);
    }
}

void app_ui_pages_dice_roll_now(void)
{
    if (s_d3_canvas) {
        dice3d_toss(0.0f, 0.0f);
    }
}

void app_ui_pages_cleanup_subpage(void)
{
    if (s_ai_page_open) {
        s_ai_page_open = false;
        bsp_ai_leave();
    }
    app_ui_focus_cleanup();
    app_ui_wallet_cleanup();
    dice3d_cleanup();
    face_ctx_clear(&s_prev_ctx);
    s_edit_frame = NULL;
    s_edit_prev_cont = NULL;
    s_edit_name_lbl = NULL;
    for (int i = 0; i < 3; i++) s_edit_dots[i] = NULL;
    s_haptic_detail = NULL;
    s_quick_parent = NULL;
    s_quick_wifi_btn = NULL;
    s_quick_wifi_icon = NULL;
    s_quick_wifi_sub = NULL;
    s_quick_mute_btn = NULL;
    s_quick_mute_icon = NULL;
    s_quick_mute_sub = NULL;
    s_quick_bright_lbl = NULL;
    if (s_quick_arc) lv_anim_del(s_quick_arc, NULL);
    s_quick_arc = NULL;
    s_quick_arc_armed = false;
    s_quick_arc_locked = false;
    if (s_quick_vol_scrim) lv_anim_del(s_quick_vol_scrim, NULL);
    if (s_quick_vol_pill)  lv_anim_del(s_quick_vol_pill, NULL);
    if (s_quick_vol_fill)  lv_anim_del(s_quick_vol_fill, NULL);
    quick_vol_clear_ptrs();
    s_quick_vol_hold_pressed = false;
    s_quick_vol_hold_pre = false;
    s_quick_vol_hold_fired = false;
    s_quick_vol_hold_moved = false;
    s_wifi_root = NULL;
    dock_stop_anims();
    s_dock_root = NULL;
    s_dock_time_lbl = NULL;
    s_dock_bat_lbl = NULL;
    s_dock_arc = NULL;
    s_dock_eye_l = NULL;
    s_dock_eye_r = NULL;
    s_dock_next_blink_ms = 0;
    s_dock_arc_swept = false;
    if (s_ai_anim_timer) {
        lv_timer_del(s_ai_anim_timer);
        s_ai_anim_timer = NULL;
    }
    if (s_ai_notice_lbl) {
        lv_anim_del(s_ai_notice_lbl, NULL);
    }
    s_ai_iris = NULL;
    s_ai_rim_cw = NULL;
    s_ai_rim_ccw = NULL;
    s_ai_ripple[0] = NULL;
    s_ai_ripple[1] = NULL;
    s_ai_ripple_active = false;
    s_ai_backdrop_done = false;
    s_ai_state_lbl = NULL;
    s_ai_notice_lbl = NULL;
    s_ai_hint_lbl = NULL;
    s_ai_code_lbl = NULL;
    s_ai_halo = NULL;
    s_ai_orb = NULL;
    s_ai_eye_l = NULL;
    s_ai_eye_r = NULL;
    s_ai_mouth = NULL;
    for (int i = 0; i < 5; i++) s_ai_bars[i] = NULL;
    if (s_dial_timer) {
        lv_timer_del(s_dial_timer);
        s_dial_timer = NULL;
    }
    s_dial_dragging = false;
    s_dial_vel = 0.0f;
    s_dial_pip = NULL;
    s_dial_arc = NULL;
    s_dial_hub = NULL;
    s_dial_num_lbl = NULL;
    s_dial_mode_lbl = NULL;
    for (int i = 0; i < 36; i++) s_dial_ticks[i] = NULL;
    s_toy_value = NULL;
    if (s_wood_ring) lv_anim_del(s_wood_ring, NULL);
    if (s_wood_body) lv_anim_del(s_wood_body, NULL);
    if (s_wood_mallet) lv_anim_del(s_wood_mallet, NULL);
    if (s_wood_auto_timer) {
        lv_timer_del(s_wood_auto_timer);
        s_wood_auto_timer = NULL;
    }
    s_wood_auto_remain = 0;
    if (s_wood_burst_timer) {
        lv_timer_del(s_wood_burst_timer);
        s_wood_burst_timer = NULL;
    }
    for (int i = 0; i < WOOD_BURST_MAX; i++) {
        /* Detach sprite reference before freeing PSRAM snapshot buffer */
        if (s_wood_burst[i].img) lv_obj_del(s_wood_burst[i].img);
        s_wood_burst[i].img = NULL;
        s_wood_burst[i].active = false;
    }
    if (s_wood_merit_buf) {
        heap_caps_free(s_wood_merit_buf);
        s_wood_merit_buf = NULL;
    }
    memset(&s_wood_merit_dsc, 0, sizeof(s_wood_merit_dsc));
    s_wood_ring = NULL;
    s_wood_body = NULL;
    s_wood_mallet = NULL;
    for (int i = 0; i < 3; i++) {
        s_hap_preset_btns[i] = NULL;
        s_hap_preset_lbls[i] = NULL;
    }
    s_about_hint = NULL;
    s_pet_eye_l = NULL;
    s_pet_eye_r = NULL;
    s_pet_cheek_l = NULL;
    s_pet_cheek_r = NULL;
    s_pet_purr_until_ms = 0;
    s_pet_next_purr_ms = 0;
    s_pet_next_blink_ms = 0;
    s_pet_blinking = false;
}

void app_ui_pages_cleanup(void)
{
    app_ui_pages_cleanup_subpage();
    face_ctx_clear(&s_home_ctx);
    s_home_focus_pill = NULL;
    s_home_focus_dot = NULL;
    s_home_focus_lbl = NULL;
    s_home_aod_focus_arc = NULL;
    s_home_aod_focus_lbl = NULL;
    s_home_is_ambient = false;
}
