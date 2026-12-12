/* TactOrb product pages. See docs/ui/SOFT_ORB_UI.md. */

#include "app_ui_pages.h"
#include "app_ui_theme.h"

#include "bsp_audio.h"
#include "bsp_display.h"
#include "bsp_haptic.h"
#include "bsp_nfc.h"
#include "bsp_power.h"
#include "bsp_wifi_time.h"

#include <stdio.h>
#include <math.h>
#include <string.h>
#include <time.h>
#include "esp_log.h"
#include "esp_random.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "lvgl.h"

static const char *TAG = "app_ui_pages";
void app_ui_focus_build(lv_obj_t *parent);
void app_ui_focus_tick(void);
void app_ui_focus_cleanup(void);
bool app_ui_focus_is_running(void);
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

static void on_back_clicked(lv_event_t *e)
{
    (void)e;
    app_ui_nav_back();
}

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

static const char *FACE_NAMES[3] = { "Orbit Type", "Soft Analog", "Orbit Split" };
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

static face_ctx_t s_home_ctx;
static face_ctx_t s_prev_ctx;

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
        if (pct_out) *pct_out = bat.percent;
        if (charging_out) *charging_out = bat.charging;
        if (bat.charging) {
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
    lv_obj_set_size(ctx->bat_lbl, 280, 30);
    lv_obj_set_pos(ctx->bat_lbl, 93, 310);
    lv_obj_set_style_text_font(ctx->bat_lbl, &tactorb_cn24, 0);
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
    lv_obj_set_style_line_color(ctx->hour_hand, th->accent, 0);
    lv_obj_set_style_line_width(ctx->hour_hand, 18, 0);
    lv_obj_set_style_line_rounded(ctx->hour_hand, true, 0);
    lv_obj_clear_flag(ctx->hour_hand, LV_OBJ_FLAG_CLICKABLE);

    ctx->hand_pts[1][0].x = 233; ctx->hand_pts[1][0].y = 233;
    ctx->hand_pts[1][1].x = 233; ctx->hand_pts[1][1].y = 106;
    ctx->min_hand = lv_line_create(parent);
    lv_line_set_points(ctx->min_hand, ctx->hand_pts[1], 2);
    lv_obj_set_style_line_color(ctx->min_hand, th->label, 0);
    lv_obj_set_style_line_width(ctx->min_hand, 10, 0);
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
    lv_obj_set_style_text_color(ctx->min_lbl, th->accent, 0);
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

static void build_home(lv_obj_t *parent)
{
    face_ensure_loaded();
    face_build(s_face, parent, &s_home_ctx);
    face_tick(&s_home_ctx, s_face);
}

static void tick_home(void)
{
    face_tick(&s_home_ctx, s_face);
}

/* ================= EDIT (face preview) ================= */
static lv_obj_t *s_edit_prev_cont = NULL;
static lv_obj_t *s_edit_name_lbl = NULL;

static void edit_rebuild_preview(void)
{
    if (!s_edit_prev_cont) return;
    lv_obj_clean(s_edit_prev_cont);
    face_build(s_preview_face, s_edit_prev_cont, &s_prev_ctx);
    face_tick(&s_prev_ctx, s_preview_face);
    if (s_edit_name_lbl) {
        lv_label_set_text(s_edit_name_lbl, FACE_NAMES[s_preview_face]);
    }
}

static void on_edit_prev_clicked(lv_event_t *e)
{
    (void)e;
    s_preview_face = (s_preview_face + 2) % 3;
    edit_rebuild_preview();
}

static void on_edit_next_clicked(lv_event_t *e)
{
    (void)e;
    s_preview_face = (s_preview_face + 1) % 3;
    edit_rebuild_preview();
}

static void on_edit_apply_clicked(lv_event_t *e)
{
    (void)e;
    s_face = s_preview_face;
    face_save();
    bsp_haptic_play_async(HAP_SUCCESS);
    app_ui_rebuild_home();
    app_ui_nav_back();
}

static void build_edit(lv_obj_t *parent)
{
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    page_header(parent, "表盘编辑");
    face_ensure_loaded();
    s_preview_face = s_face;

    s_edit_prev_cont = lv_obj_create(parent);
    lv_obj_remove_style_all(s_edit_prev_cont);
    lv_obj_set_size(s_edit_prev_cont, PREVIEW_SIZE, PREVIEW_SIZE);
    lv_obj_align(s_edit_prev_cont, LV_ALIGN_TOP_MID, 0, 85);
    lv_obj_clear_flag(s_edit_prev_cont, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    s_edit_name_lbl = lv_label_create(parent);
    lv_obj_set_style_text_font(s_edit_name_lbl, UI_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_edit_name_lbl, th->label, 0);
    lv_obj_align(s_edit_name_lbl, LV_ALIGN_TOP_MID, 0, 325);
    edit_rebuild_preview();

    for (int i = 0; i < 2; i++) {
        lv_obj_t *button = lv_btn_create(parent);
        lv_obj_set_size(button, 72, 72);
        lv_obj_set_pos(button, i ? 364 : 30, 165);
        lv_obj_set_style_radius(button, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(button, th->surface, 0);
        lv_obj_set_style_shadow_width(button, 0, 0);
        lv_obj_set_style_pad_all(button, 0, 0);
        lv_obj_add_flag(button, LV_OBJ_FLAG_EVENT_BUBBLE);
        orb_press_fx(button, 22);
        lv_obj_add_event_cb(button, i ? on_edit_next_clicked : on_edit_prev_clicked,
                            LV_EVENT_CLICKED, NULL);
        lv_obj_t *arrow = lv_label_create(button);
        lv_label_set_text(arrow, i ? LV_SYMBOL_RIGHT : LV_SYMBOL_LEFT);
        lv_obj_set_style_text_font(arrow, UI_FONT_BODY, 0);
        lv_obj_set_style_text_color(arrow, th->label, 0);
        lv_obj_center(arrow);
    }

    /* Apply (bottom edge capsule). */
    lv_obj_t *ap = edge_btn_create(parent, "应用表盘", th->accent, th->on_accent, NULL);
    lv_obj_set_size(ap, 256, 68);
    lv_obj_set_pos(ap, 105, 363);
    orb_no_tap(ap);
    lv_obj_add_event_cb(ap, on_edit_apply_clicked, LV_EVENT_CLICKED, NULL);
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
}

/* ================= QUICK (control center) ================= */

static lv_obj_t *s_quick_wifi_btn = NULL;
static lv_obj_t *s_quick_wifi_icon = NULL;
static lv_obj_t *s_quick_wifi_sub = NULL;
static lv_obj_t *s_quick_mute_btn = NULL;
static lv_obj_t *s_quick_mute_icon = NULL;
static lv_obj_t *s_quick_mute_sub = NULL;
static lv_obj_t *s_quick_bright_lbl = NULL;
static uint8_t s_quick_vol_before_mute = 75;
static int s_quick_last_br_step;
static int s_quick_last_wifi;
static int s_quick_last_mute;

/* Keep caption and glyph in one hit target. */
static lv_obj_t *action_tile(lv_obj_t *parent, int x, int y,
                             lv_color_t bg, lv_color_t fg,
                             const char *symbol, const char *caption,
                             lv_obj_t **icon_out, lv_obj_t **cap_out)
{
    lv_obj_t *cap;
    lv_obj_t *b = tile_btn_create(parent, x, y, 162, 140, bg, fg,
                                   caption, NULL, &cap, NULL);
    lv_obj_align(cap, LV_ALIGN_CENTER, 0, 29);
    if (cap_out) *cap_out = cap;
    if (symbol[0]) {
        lv_obj_t *ic = lv_label_create(b);
        lv_label_set_text(ic, symbol);
        lv_obj_set_style_text_font(ic, UI_FONT_TITLE, 0);
        lv_obj_set_style_text_color(ic, fg, 0);
        lv_obj_align(ic, LV_ALIGN_CENTER, 0, -19);
        if (icon_out) *icon_out = ic;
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
    lv_obj_set_style_radius(s_quick_wifi_btn, active ? 70 : 42, 0);
    lv_obj_set_style_text_color(s_quick_wifi_icon, active ? th->on_blue : th->label, 0);
    const char *cap = (wt.state == BSP_WIFI_STATE_PORTAL) ? "配网热点"
                    : (wt.state == BSP_WIFI_STATE_CONNECTED) ? "已连接"
                    : (wt.state == BSP_WIFI_STATE_CONNECTING) ? "连接中…"
                    : "Wi-Fi";
    if (strcmp(lv_label_get_text(s_quick_wifi_sub), cap) != 0) {
        lv_label_set_text(s_quick_wifi_sub, cap);
    }
    lv_obj_set_style_text_color(s_quick_wifi_sub, active ? th->on_blue : th->label, 0);
}

static void quick_refresh_sound(void)
{
    bsp_audio_status_t au = {0};
    bsp_audio_get_status(&au);
    bool muted = au.volume == 0;
    if (!s_quick_mute_btn || s_quick_last_mute == muted) return;
    s_quick_last_mute = muted;
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    lv_color_t fg = muted ? th->on_blue : th->label;
    lv_obj_set_style_radius(s_quick_mute_btn, muted ? 70 : 42, 0);
    lv_obj_set_style_bg_color(s_quick_mute_btn, muted ? th->blue : th->surface, 0);
    lv_label_set_text(s_quick_mute_icon, muted ? LV_SYMBOL_MUTE : LV_SYMBOL_VOLUME_MAX);
    lv_label_set_text(s_quick_mute_sub, muted ? "已静音" : "声音");
    lv_obj_set_style_text_color(s_quick_mute_icon, fg, 0);
    lv_obj_set_style_text_color(s_quick_mute_sub, fg, 0);
}

static void on_quick_mute_clicked(lv_event_t *e)
{
    (void)e;
    bsp_audio_status_t au = {0};
    bsp_audio_get_status(&au);
    if (au.volume) s_quick_vol_before_mute = au.volume;
    bsp_audio_set_volume(au.volume ? 0 : s_quick_vol_before_mute);
    quick_refresh_sound();
}

static void on_quick_brightness(lv_event_t *e)
{
    int value = lv_slider_get_value(lv_event_get_target(e));
    bsp_display_set_brightness((uint8_t)value);
    app_ui_notify_brightness((uint8_t)value);

    /* Reserve a separate detent for the lower limit, apart from 11-14%. */
    int step = value == 10 ? 1 : value / 5;
    if (step != s_quick_last_br_step) {
        s_quick_last_br_step = step;
        if (value == 10 || value == 100) {
            bsp_haptic_play_async(HAP_CONFIRM);
        } else {
            bsp_haptic_play_async(HAP_SELECTION);
        }
    }

    lv_label_set_text_fmt(s_quick_bright_lbl, "亮度  %d%%", value);
}

static void tick_quick(void)
{
    quick_refresh_wifi();
    quick_refresh_sound();
}

static void build_quick(lv_obj_t *parent)
{
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    page_header(parent, "控制中心");
    s_quick_wifi_btn = action_tile(parent, 66, 100, th->surface, th->label,
                                   LV_SYMBOL_WIFI, "Wi-Fi", &s_quick_wifi_icon, &s_quick_wifi_sub);
    s_quick_mute_btn = action_tile(parent, 238, 100, th->surface, th->label,
                                   LV_SYMBOL_VOLUME_MAX, "声音", &s_quick_mute_icon, &s_quick_mute_sub);
    lv_obj_add_event_cb(s_quick_wifi_btn, on_quick_wifi_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(s_quick_mute_btn, on_quick_mute_clicked, LV_EVENT_CLICKED, NULL);
    s_quick_last_wifi = s_quick_last_mute = -1;
    tick_quick();

    int br = bsp_display_get_brightness();
    br = LV_CLAMP(10, br, 100);
    s_quick_last_br_step = br == 10 ? 1 : br / 5;
    s_quick_bright_lbl = lv_label_create(parent);
    lv_obj_set_style_text_font(s_quick_bright_lbl, UI_FONT_CN_BODY, 0);
    lv_obj_set_style_text_color(s_quick_bright_lbl, th->label, 0);
    lv_label_set_text_fmt(s_quick_bright_lbl, "亮度  %d%%", br);
    lv_obj_align(s_quick_bright_lbl, LV_ALIGN_TOP_MID, 0, 265);

    lv_obj_t *slider = lv_slider_create(parent);
    lv_obj_remove_style_all(slider);
    lv_obj_set_pos(slider, 86, 318);
    lv_obj_set_size(slider, 294, 48);
    lv_obj_set_ext_click_area(slider, 16);
    lv_obj_add_flag(slider, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_slider_set_range(slider, 10, 100);
    lv_slider_set_value(slider, br, LV_ANIM_OFF);
    const lv_style_selector_t parts[] = { LV_PART_MAIN, LV_PART_INDICATOR, LV_PART_KNOB };
    const lv_color_t colors[] = { th->surface, th->yellow, th->label };
    for (int i = 0; i < 3; i++) {
        lv_obj_set_style_radius(slider, LV_RADIUS_CIRCLE, parts[i]);
        lv_obj_set_style_bg_opa(slider, LV_OPA_COVER, parts[i]);
        lv_obj_set_style_bg_color(slider, colors[i], parts[i]);
    }
    lv_obj_set_style_border_color(slider, th->bg, LV_PART_KNOB);
    lv_obj_set_style_border_width(slider, 4, LV_PART_KNOB);
    lv_obj_add_event_cb(slider, on_quick_brightness, LV_EVENT_VALUE_CHANGED, NULL);
}

/* ================= LAUNCHER (app center) ================= */

typedef struct {
    const char *name;
    const char *symbol;
    app_ui_page_t page;
    const char *param;
    lv_color_t fill;
    lv_color_t fg;
} launcher_entry_t;

static void on_launcher_clicked(lv_event_t *e)
{
    const launcher_entry_t *en = (const launcher_entry_t *)lv_event_get_user_data(e);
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
static void launcher_vector_icon(lv_obj_t *orb, int kind, lv_color_t fg)
{
    lv_obj_t *canvas = icon_shape(orb, 0, 0, 48, 48, 0, fg, false);
    lv_obj_set_style_bg_opa(canvas, LV_OPA_TRANSP, 0);
    lv_obj_align(canvas, LV_ALIGN_CENTER, 0, -19);
    if (kind == 1) { /* wallet */
        icon_shape(canvas, 4, 10, 40, 29, 6, fg, true);
        icon_shape(canvas, 6, 17, 36, 3, 1, fg, false);
        icon_shape(canvas, 29, 25, 10, 3, 1, fg, false);
    } else if (kind == 2) { /* clock */
        icon_shape(canvas, 5, 5, 38, 38, LV_RADIUS_CIRCLE, fg, true);
        icon_shape(canvas, 22, 12, 3, 14, 1, fg, false);
        icon_shape(canvas, 23, 23, 10, 3, 1, fg, false);
    } else { /* dice */
        icon_shape(canvas, 5, 5, 38, 38, 8, fg, true);
        icon_shape(canvas, 13, 13, 5, 5, LV_RADIUS_CIRCLE, fg, false);
        icon_shape(canvas, 22, 22, 5, 5, LV_RADIUS_CIRCLE, fg, false);
        icon_shape(canvas, 31, 31, 5, 5, LV_RADIUS_CIRCLE, fg, false);
    }
}

static void build_launcher(lv_obj_t *parent)
{
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    page_header(parent, "应用中心");

    static launcher_entry_t entries[6];
    entries[0] = (launcher_entry_t){ "卡包", "", APP_UI_PAGE_WALLET, NULL, th->green, th->on_green };
    entries[1] = (launcher_entry_t){ "专注", "", APP_UI_PAGE_FOCUS, NULL, th->accent, th->on_accent };
    entries[2] = (launcher_entry_t){ "玩具", "", APP_UI_PAGE_TOYS, NULL, th->surface, th->label };
    entries[3] = (launcher_entry_t){ "设置", LV_SYMBOL_SETTINGS, APP_UI_PAGE_SETTINGS, NULL, th->surface, th->label };
    for (int i = 0; i < 4; i++) {
        launcher_entry_t *en = &entries[i];
        lv_obj_t *b = action_tile(parent, 66 + (i % 2) * 172, 96 + (i / 2) * 150,
                                  en->fill, en->fg, en->symbol, en->name, NULL, NULL);
        if (i == 1) lv_obj_set_style_radius(b, 70, 0);
        if (i < 3) launcher_vector_icon(b, i + 1, en->fg);
        lv_obj_add_event_cb(b, on_launcher_clicked, LV_EVENT_CLICKED, en);
    }
#if TACTORB_SHOW_WIP
    entries[4] = (launcher_entry_t){ "AI", "", APP_UI_PAGE_AI, NULL, th->surface, th->label };
    entries[5] = (launcher_entry_t){ "工具", "", APP_UI_PAGE_TOOLS, NULL, th->surface, th->label };
    for (int i = 4; i < 6; i++) {
        lv_obj_t *b = tile_btn_create(parent, 140 + (i - 4) * 98, 392, 88, 52,
                                      th->surface, th->label, entries[i].name, NULL, NULL, NULL);
        lv_obj_add_event_cb(b, on_launcher_clicked, LV_EVENT_CLICKED, &entries[i]);
    }
#endif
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
                             st.mode == BSP_NFC_MODE_CARD1 ? "门禁卡 1" : "卡包";
    const char *card_sub = (st.mode == BSP_NFC_MODE_CARD1 || st.mode == BSP_NFC_MODE_CARD2)
                           ? "当前已选择" : nfc_mode_name(st.mode);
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
    lv_obj_t *usb = edge_btn_create(parent, "USB 音频", th->surface, th->label, NULL);
    lv_obj_add_event_cb(usb, menu_stub, LV_EVENT_CLICKED, (void *)"USB 音频");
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

/* ================= AI (standby shell, P0) ================= */

static lv_obj_t *s_ai_notice_lbl = NULL;

static void build_ai(lv_obj_t *parent)
{
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    lv_obj_t *sheet = lv_obj_create(parent);
    lv_obj_set_pos(sheet, 0, 220); lv_obj_set_size(sheet, 466, 260);
    lv_obj_set_style_radius(sheet, 110, 0);
    lv_obj_set_style_bg_color(sheet, lv_color_hex(0x191820), 0);
    lv_obj_set_style_bg_opa(sheet, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(sheet, 0, 0);
    lv_obj_set_style_pad_all(sheet, 0, 0);
    lv_obj_clear_flag(sheet, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *orb = lv_obj_create(parent);
    lv_obj_set_pos(orb, 180, 245); lv_obj_set_size(orb, 106, 86);
    lv_obj_set_style_radius(orb, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(orb, th->accent, 0);
    lv_obj_set_style_border_width(orb, 0, 0);
    lv_obj_clear_flag(orb, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    static const int heights[7] = {14, 20, 27, 33, 27, 20, 14};
    for (int i = 0; i < 7; i++) {
        lv_obj_t *bar = lv_obj_create(parent);
        lv_obj_set_size(bar, 8, heights[i]);
        lv_obj_set_pos(bar, 192 + i * 12, 288 - heights[i] / 2);
        lv_obj_set_style_radius(bar, 4, 0);
        lv_obj_set_style_bg_color(bar, th->on_accent, 0);
        lv_obj_set_style_border_width(bar, 0, 0);
        lv_obj_clear_flag(bar, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    }
    lv_obj_t *state = lv_label_create(parent);
    lv_label_set_text(state, "语音未连接");
    lv_obj_set_style_text_font(state, &tactorb_cn24, 0);
    lv_obj_set_style_text_color(state, th->label, 0);
    lv_obj_align(state, LV_ALIGN_TOP_MID, 0, 340);
    s_ai_notice_lbl = lv_label_create(parent);
    lv_label_set_text(s_ai_notice_lbl, "TACTORB AI · MIC OFF");
    lv_obj_set_style_text_font(s_ai_notice_lbl, &tactorb_cn24, 0);
    lv_obj_set_style_text_color(s_ai_notice_lbl, th->muted, 0);
    lv_obj_align(s_ai_notice_lbl, LV_ALIGN_TOP_MID, 0, 368);
    lv_obj_t *close = tile_btn_create(parent, 181, 400, 104, 44,
                                       th->surface, th->label, "结束", NULL, NULL, NULL);
    lv_obj_add_event_cb(close, on_back_clicked, LV_EVENT_CLICKED, NULL);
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

static void on_settings_diag_clicked(lv_event_t *e)
{
    (void)e;
    app_ui_nav_go(APP_UI_PAGE_DIAG, NULL);
}

static lv_obj_t *s_haptic_detail;

static void tick_haptic_detail(void)
{
    if (!s_haptic_detail) return;
    bsp_haptic_status_t hs;
    bsp_haptic_get_status(&hs);
    char buf[48];
    if (hs.checking) snprintf(buf, sizeof(buf), "测试中");
    else if (!hs.ready || hs.fault_locked) snprintf(buf, sizeof(buf), "已停用 · 硬件诊断");
    else if (hs.f0_valid) snprintf(buf, sizeof(buf), "F0 %uHz · 效果测试", (unsigned)hs.f0_hz);
    else snprintf(buf, sizeof(buf), "效果测试");
    if (strcmp(lv_label_get_text(s_haptic_detail), buf)) lv_label_set_text(s_haptic_detail, buf);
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

    lv_obj_t *diag = tile_btn_create(parent, 113, 358, 240, 64,
                                     th->surface, th->muted, "硬件诊断", NULL, NULL, NULL);
    lv_obj_add_event_cb(diag, on_settings_diag_clicked, LV_EVENT_CLICKED, NULL);
}

static lv_obj_t *s_toy_value = NULL;
static bool s_toy_is_dice = false;
static unsigned s_wood_count;
static uint32_t s_pet_purr_until_ms = 0;

void app_ui_pages_toy_shake(void)
{
    if (!s_toy_is_dice || !s_toy_value) return;
    char buf[8];
    snprintf(buf, sizeof(buf), "%u", (unsigned)(esp_random() % 6 + 1));
    lv_label_set_text(s_toy_value, buf);
    bsp_haptic_play_async(HAP_CONFIRM);
}

static void on_haptic_test_click(lv_event_t *e) { (void)e; bsp_haptic_play_async(BSP_HAPTIC_CLICK); }
static void on_haptic_test_tick(lv_event_t *e)  { (void)e; bsp_haptic_play_async(BSP_HAPTIC_TICK); }
static void on_haptic_test_thump(lv_event_t *e) { (void)e; bsp_haptic_play_async(BSP_HAPTIC_THUMP); }
static void on_haptic_test_success(lv_event_t *e) { (void)e; bsp_haptic_play_async(HAP_SUCCESS); }
static void on_haptic_test_error(lv_event_t *e) { (void)e; bsp_haptic_play_async(HAP_ERROR); }

static void toy_clicked(lv_event_t *e)
{
    const char *kind = lv_event_get_user_data(e);
    if (!s_toy_value) return;
    if (strcmp(kind, "骰子") == 0) {
        char buf[8]; snprintf(buf, sizeof(buf), "%u", (unsigned)(esp_random() % 6 + 1));
        lv_label_set_text(s_toy_value, buf);
        bsp_haptic_play_async(BSP_HAPTIC_CLICK);
    } else if (strcmp(kind, "木鱼") == 0) {
        char buf[32]; snprintf(buf, sizeof(buf), "计数 %u", ++s_wood_count);
        lv_label_set_text(s_toy_value, buf);
        bsp_haptic_play_async(BSP_HAPTIC_CLICK);
    } else {
        lv_label_set_text(s_toy_value, "呼噜中 · 微震");
        s_pet_purr_until_ms = lv_tick_get() + 1400;
        bsp_haptic_play_async(BSP_HAPTIC_TICK);
    }
}

static bool build_toy(lv_obj_t *parent, const char *name)
{
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    if (name && strcmp(name, "触觉反馈") == 0) {
        page_header(parent, "触觉反馈");
        lv_obj_t *b1 = tile_btn_create(parent, 61, 148, 169, 92, th->accent, th->on_accent,
                                       "确认", NULL, NULL, NULL);
        orb_no_tap(b1);
        lv_obj_add_event_cb(b1, on_haptic_test_click, LV_EVENT_CLICKED, NULL);
        lv_obj_t *b2 = tile_btn_create(parent, 236, 148, 169, 92, th->surface, th->label,
                                       "刻度", NULL, NULL, NULL);
        orb_no_tap(b2);
        lv_obj_add_event_cb(b2, on_haptic_test_tick, LV_EVENT_CLICKED, NULL);
        lv_obj_t *b3 = tile_btn_create(parent, 61, 250, 169, 72, th->surface, th->label,
                                       "成功", NULL, NULL, NULL);
        orb_no_tap(b3);
        lv_obj_add_event_cb(b3, on_haptic_test_success, LV_EVENT_CLICKED, NULL);
        lv_obj_t *b4 = tile_btn_create(parent, 236, 250, 169, 72, th->surface, th->label,
                                       "失败", NULL, NULL, NULL);
        orb_no_tap(b4);
        lv_obj_add_event_cb(b4, on_haptic_test_error, LV_EVENT_CLICKED, NULL);
        lv_obj_t *b5 = tile_btn_create(parent, 151, 334, 164, 58, th->surface, th->label,
                                       "重击", NULL, NULL, NULL);
        orb_no_tap(b5);
        lv_obj_add_event_cb(b5, on_haptic_test_thump, LV_EVENT_CLICKED, NULL);
        return true;
    }
    if (!name || (strcmp(name, "骰子") && strcmp(name, "木鱼") && strcmp(name, "电子宠物"))) return false;
    page_header(parent, name);
    lv_obj_t *button = lv_btn_create(parent);
    lv_obj_set_pos(button, 133, 128); lv_obj_set_size(button, 200, 200);
    lv_obj_set_style_radius(button, strcmp(name, "骰子") == 0 ? 52 : LV_RADIUS_CIRCLE, 0);
    lv_obj_add_flag(button, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_set_style_bg_color(button, th->pink, 0);
    lv_obj_set_style_shadow_width(button, 0, 0);
    lv_obj_add_event_cb(button, toy_clicked, LV_EVENT_CLICKED, (void *)name);
    lv_obj_t *symbol = lv_label_create(button);
    lv_label_set_text(symbol, !strcmp(name, "骰子") ? "3" : !strcmp(name, "木鱼") ? "叩" : "^ . ^");
    lv_obj_set_style_text_font(symbol, !strcmp(name, "骰子") ? UI_FONT_DISPLAY_116 : &tactorb_cn24, 0);
    lv_obj_set_style_text_color(symbol, th->on_pink, 0);
    lv_obj_center(symbol);
    s_toy_is_dice = (strcmp(name, "骰子") == 0);
    s_toy_value = s_toy_is_dice ? symbol : lv_label_create(parent);
    if (strcmp(name, "骰子")) {
        char buf[32];
        if (!strcmp(name, "木鱼")) snprintf(buf, sizeof(buf), "计数 %u", s_wood_count);
        else snprintf(buf, sizeof(buf), "摸摸我");
        lv_label_set_text(s_toy_value, buf);
        lv_obj_set_style_text_font(s_toy_value, &tactorb_cn24, 0);
        lv_obj_set_style_text_color(s_toy_value, th->muted, 0);
        lv_obj_align(s_toy_value, LV_ALIGN_TOP_MID, 0, 359);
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

static void build_wifi_content(void);

static void on_wifi_portal_start(lv_event_t *e)
{
    (void)e;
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

    page_header(s_wifi_root, wt.state == BSP_WIFI_STATE_PORTAL ? "手机配网" : "Wi-Fi");

    if (wt.state == BSP_WIFI_STATE_PORTAL) {
        lv_obj_t *l1 = lv_label_create(s_wifi_root);
        lv_label_set_text(l1, "连接 Wi-Fi 热点");
        lv_obj_set_width(l1, 320);
        lv_obj_set_pos(l1, 73, 118);
        lv_obj_set_style_text_font(l1, UI_FONT_CN_CAPTION, 0);
        lv_obj_set_style_text_color(l1, th->muted, 0);
        lv_obj_set_style_text_align(l1, LV_TEXT_ALIGN_CENTER, 0);

        lv_obj_t *ap = lv_label_create(s_wifi_root);
        lv_label_set_text(ap, "TactOrb-Setup");
        lv_obj_set_width(ap, 360);
        lv_obj_set_pos(ap, 53, 152);
        lv_obj_set_style_text_font(ap, UI_FONT_TITLE, 0);
        lv_obj_set_style_text_color(ap, th->blue, 0);
        lv_obj_set_style_text_align(ap, LV_TEXT_ALIGN_CENTER, 0);

        lv_obj_t *ip = lv_label_create(s_wifi_root);
        lv_label_set_text(ip, "自动弹窗或打开 192.168.4.1");
        lv_obj_set_width(ip, 360);
        lv_obj_set_pos(ip, 53, 212);
        lv_obj_set_style_text_font(ip, UI_FONT_CN_CAPTION, 0);
        lv_obj_set_style_text_color(ip, th->label, 0);
        lv_obj_set_style_text_align(ip, LV_TEXT_ALIGN_CENTER, 0);

        lv_obj_t *tip = lv_label_create(s_wifi_root);
        lv_label_set_text(tip, "提交后自动连接网络");
        lv_obj_set_width(tip, 320);
        lv_obj_set_pos(tip, 73, 248);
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
        lv_obj_set_pos(ssid, 63, 114);
        lv_obj_set_style_text_font(ssid, UI_FONT_CN_BODY, 0);
        lv_obj_set_style_text_color(ssid, th->label, 0);
        lv_obj_set_style_text_align(ssid, LV_TEXT_ALIGN_CENTER, 0);

        lv_obj_t *st_lbl = lv_label_create(s_wifi_root);
        char sbuf[72];
        if (wt.state == BSP_WIFI_STATE_CONNECTED && wt.ip_str[0]) {
            snprintf(sbuf, sizeof(sbuf), "%s · %s", wt.status_msg, wt.ip_str);
        } else {
            snprintf(sbuf, sizeof(sbuf), "%s", wt.status_msg);
        }
        lv_label_set_text(st_lbl, sbuf);
        lv_obj_set_width(st_lbl, 360);
        lv_obj_set_pos(st_lbl, 53, 154);
        lv_obj_set_style_text_font(st_lbl, UI_FONT_CN_CAPTION, 0);
        lv_obj_set_style_text_color(st_lbl,
            wt.state == BSP_WIFI_STATE_CONNECTED ? th->green : th->muted, 0);
        lv_obj_set_style_text_align(st_lbl, LV_TEXT_ALIGN_CENTER, 0);

        lv_obj_t *prov = tile_btn_create(s_wifi_root, 53, 214, 360, 74,
                                         th->blue, th->on_blue,
                                         "手机配网", NULL, NULL, NULL);
        orb_no_tap(prov);
        lv_obj_add_event_cb(prov, on_wifi_portal_start, LV_EVENT_CLICKED, NULL);

        if (wt.has_saved_ssid) {
            lv_obj_t *fgt = tile_btn_create(s_wifi_root, 93, 308, 280, 64,
                                            th->surface, th->pink,
                                            "忽略网络", NULL, NULL, NULL);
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
    if (wt.state != s_wifi_last_state || wt.sync_seq != s_wifi_last_sync_seq) {
        build_wifi_content();
    }
}

/* ================= MAGNETIC DOCK MODE (P7 CHRG#) ================= */

static lv_obj_t *s_dock_root = NULL;
static lv_obj_t *s_dock_time_lbl = NULL;
static lv_obj_t *s_dock_bat_lbl = NULL;
static bool s_dock_smile = false;
static uint32_t s_dock_last_bat_ms = 0;

static void build_dock_content(void);

static void on_dock_toggle_mode(lv_event_t *e)
{
    (void)e;
    s_dock_smile = !s_dock_smile;
    build_dock_content();
}

static void build_dock_content(void)
{
    if (!s_dock_root) return;
    lv_obj_clean(s_dock_root);
    s_dock_time_lbl = NULL;
    s_dock_bat_lbl = NULL;
    s_dock_last_bat_ms = 0;

    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    if (s_dock_smile) {
        lv_obj_t *hdr = lv_label_create(s_dock_root);
        lv_label_set_text(hdr, "桌面模式");
        lv_obj_set_width(hdr, 240);
        lv_obj_set_pos(hdr, 113, 52);
        lv_obj_set_style_text_font(hdr, UI_FONT_CN_BODY, 0);
        lv_obj_set_style_text_color(hdr, th->accent, 0);
        lv_obj_set_style_text_align(hdr, LV_TEXT_ALIGN_CENTER, 0);

        lv_obj_t *face = lv_btn_create(s_dock_root);
        lv_obj_set_size(face, 204, 204);
        lv_obj_set_pos(face, 131, 108);
        lv_obj_set_style_radius(face, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(face, th->accent, 0);
        lv_obj_set_style_shadow_width(face, 0, 0);
        lv_obj_set_style_border_width(face, 0, 0);
        orb_press_fx(face, LV_RADIUS_CIRCLE);
        lv_obj_add_event_cb(face, on_dock_toggle_mode, LV_EVENT_CLICKED, NULL);

        lv_obj_t *eye1 = lv_obj_create(face);
        lv_obj_set_size(eye1, 20, 44);
        lv_obj_set_pos(eye1, 54, 62);
        lv_obj_set_style_radius(eye1, 10, 0);
        lv_obj_set_style_bg_color(eye1, th->on_accent, 0);
        lv_obj_set_style_border_width(eye1, 0, 0);
        lv_obj_clear_flag(eye1, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *eye2 = lv_obj_create(face);
        lv_obj_set_size(eye2, 20, 44);
        lv_obj_set_pos(eye2, 130, 62);
        lv_obj_set_style_radius(eye2, 10, 0);
        lv_obj_set_style_bg_color(eye2, th->on_accent, 0);
        lv_obj_set_style_border_width(eye2, 0, 0);
        lv_obj_clear_flag(eye2, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *mouth = lv_arc_create(face);
        lv_obj_set_size(mouth, 72, 72);
        lv_obj_set_pos(mouth, 66, 92);
        lv_arc_set_bg_angles(mouth, 30, 150);
        lv_arc_set_value(mouth, 0);
        lv_obj_set_style_arc_width(mouth, 6, LV_PART_MAIN);
        lv_obj_set_style_arc_color(mouth, th->on_accent, LV_PART_MAIN);
        lv_obj_set_style_arc_rounded(mouth, true, LV_PART_MAIN);
        lv_obj_set_style_arc_opa(mouth, LV_OPA_TRANSP, LV_PART_INDICATOR);
        lv_obj_set_style_bg_opa(mouth, LV_OPA_TRANSP, LV_PART_KNOB);
        lv_obj_set_style_bg_opa(mouth, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(mouth, 0, 0);
        lv_obj_clear_flag(mouth, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *sw = tile_btn_create(s_dock_root, 143, 344, 180, 54,
                                       th->surface, th->label, "切换时钟", NULL, NULL, NULL);
        lv_obj_add_event_cb(sw, on_dock_toggle_mode, LV_EVENT_CLICKED, NULL);
    } else {
        lv_obj_t *hdr = lv_label_create(s_dock_root);
        lv_label_set_text(hdr, "桌面模式");
        lv_obj_set_width(hdr, 240);
        lv_obj_set_pos(hdr, 113, 64);
        lv_obj_set_style_text_font(hdr, UI_FONT_CN_BODY, 0);
        lv_obj_set_style_text_color(hdr, th->green, 0);
        lv_obj_set_style_text_align(hdr, LV_TEXT_ALIGN_CENTER, 0);

        s_dock_time_lbl = lv_label_create(s_dock_root);
        lv_label_set_text(s_dock_time_lbl, "--:--");
        lv_obj_set_size(s_dock_time_lbl, 400, 128);
        lv_obj_set_pos(s_dock_time_lbl, 33, 134);
        lv_obj_set_style_text_font(s_dock_time_lbl, UI_FONT_DISPLAY_116, 0);
        lv_obj_set_style_text_color(s_dock_time_lbl, th->label, 0);
        lv_obj_set_style_text_align(s_dock_time_lbl, LV_TEXT_ALIGN_CENTER, 0);

        s_dock_bat_lbl = lv_label_create(s_dock_root);
        lv_label_set_text(s_dock_bat_lbl, "充电中");
        lv_obj_set_width(s_dock_bat_lbl, 280);
        lv_obj_set_pos(s_dock_bat_lbl, 93, 276);
        lv_obj_set_style_text_font(s_dock_bat_lbl, UI_FONT_CN_BODY, 0);
        lv_obj_set_style_text_color(s_dock_bat_lbl, th->green, 0);
        lv_obj_set_style_text_align(s_dock_bat_lbl, LV_TEXT_ALIGN_CENTER, 0);

        lv_obj_t *sw = edge_btn_create(s_dock_root, "切换笑脸", th->green, th->on_green, NULL);
        lv_obj_add_event_cb(sw, on_dock_toggle_mode, LV_EVENT_CLICKED, NULL);
    }
}

static void tick_dock(void)
{
    if (!s_dock_root || s_dock_smile) return;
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
    if (s_dock_bat_lbl && (ms - s_dock_last_bat_ms >= 5000 || s_dock_last_bat_ms == 0)) {
        s_dock_last_bat_ms = ms ? ms : 1;
        char buf[32];
        uint8_t pct = 0;
        bool charging = false;
        face_bat_text(buf, sizeof(buf), &pct, &charging);
        if (strcmp(lv_label_get_text(s_dock_bat_lbl), buf) != 0) {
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
    /* The router ticks HOME once, then the foreground page if present. */
    if (page == APP_UI_PAGE_HOME) app_ui_focus_tick();
    if (s_pet_purr_until_ms && s_toy_value &&
        (int32_t)(lv_tick_get() - s_pet_purr_until_ms) >= 0) {
        s_pet_purr_until_ms = 0;
        lv_label_set_text(s_toy_value, "摸摸我");
    }
    switch (page) {
        case APP_UI_PAGE_HOME:     tick_home(); break;
        case APP_UI_PAGE_SETTINGS: tick_haptic_detail(); break;
        case APP_UI_PAGE_EDIT:     tick_edit(); break;
        case APP_UI_PAGE_QUICK:    tick_quick(); break;
        case APP_UI_PAGE_WIFI:     tick_wifi(); break;
        case APP_UI_PAGE_DOCK:     tick_dock(); break;
        case APP_UI_PAGE_WALLET:   app_ui_wallet_tick(); break;
        default: break;
    }
}

void app_ui_pages_set_ambient(bool ambient)
{
    face_ctx_t *ctx = &s_home_ctx;
    lv_opa_t digit_opa = ambient ? LV_OPA_50 : LV_OPA_COVER;
    if (ctx->hour_lbl) lv_obj_set_style_text_opa(ctx->hour_lbl, digit_opa, 0);
    if (ctx->min_lbl)  lv_obj_set_style_text_opa(ctx->min_lbl,  digit_opa, 0);
    if (ctx->dot1)     lv_obj_set_style_bg_opa(ctx->dot1,       digit_opa, 0);
    if (ctx->dot2)     lv_obj_set_style_bg_opa(ctx->dot2,       digit_opa, 0);
    if (ctx->hour_hand) lv_obj_set_style_line_opa(ctx->hour_hand, digit_opa, 0);
    if (ctx->min_hand)  lv_obj_set_style_line_opa(ctx->min_hand,  digit_opa, 0);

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

void app_ui_pages_cleanup_subpage(void)
{
    app_ui_focus_cleanup();
    app_ui_wallet_cleanup();
    face_ctx_clear(&s_prev_ctx);
    s_edit_prev_cont = NULL;
    s_edit_name_lbl = NULL;
    s_haptic_detail = NULL;
    s_quick_wifi_btn = NULL;
    s_quick_wifi_icon = NULL;
    s_quick_wifi_sub = NULL;
    s_quick_mute_btn = NULL;
    s_quick_mute_icon = NULL;
    s_quick_mute_sub = NULL;
    s_quick_bright_lbl = NULL;
    s_wifi_root = NULL;
    s_dock_root = NULL;
    s_dock_time_lbl = NULL;
    s_dock_bat_lbl = NULL;
    s_ai_notice_lbl = NULL;
    s_toy_value = NULL;
    s_toy_is_dice = false;
    s_pet_purr_until_ms = 0;
}

void app_ui_pages_cleanup(void)
{
    app_ui_pages_cleanup_subpage();
    face_ctx_clear(&s_home_ctx);
}
