/*
 * TactOrb Material 3 Expressive (B · Warm Material) x Apple Taptic Pomodoro.
 *
 * Implements the complete 466x466 Wear OS 6 Material 3 Expressive specification:
 * - Concentric r=194 (388x388) circular clip stage (x=39, y=39) producing exact
 *   top Focus arch (#493623, y=39..232), 12px gap, 75px Rest capsule (#253947,
 *   y=244..319), 12px gap, and Edge-Hugging Start button (#F5CB94, y=331..427).
 * - Continuous Shape-Morphing Transition (280ms ease-out): tapping Focus or Rest
 *   morphs the container directly into the centered 348x104 wheel selection pill
 *   (x=59, y=181, r=37) while the bottom Edge-Hugging button morphs to y=377
 *   with a crisp ✓ icon.
 * - Apple UIScrollView exact millisecond deceleration (0.9982/ms), flick
 *   acceleration, rubber-band overscroll, and center-line crossing 48kHz
 *   steel-on-ceramic acoustic + 9R LRA coupled ratchet.
 * - Full 4-State Runtime UI: Focus Running, Rest Running, Paused (with middle
 *   "结束本轮" capsule + bottom edge-hugging "▶ 继续"), and Stage Done (with
 *   organic breathing M3 Expressive blob + edge-hugging "开始休息"/"开始专注").
 */

#include "app_ui.h"
#include "app_ui_theme.h"
#include "bsp_audio.h"
#include "bsp_haptic.h"

#include "freertos/FreeRTOS.h"
#include "esp_timer.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

/* Pre-generated 4x4 supersampled ALPHA_8BIT masks (tactorb_focus_masks.c)
 * matching the exact SVG Bezier arch + edge-hugging button contours! */
LV_IMG_DECLARE(focus_mask_top_dsc);
LV_IMG_DECLARE(focus_mask_bot_dsc);
LV_IMG_DECLARE(focus_mask_pick_dsc);
LV_IMG_DECLARE(focus_mask_run_l_dsc);
LV_IMG_DECLARE(focus_mask_run_r_dsc);
LV_FONT_DECLARE(tactorb_num88);

#define RUN_L_MASK_X        58
#define RUN_L_MASK_Y        308
#define RUN_R_MASK_X        242
#define RUN_R_MASK_Y        308

#define TOP_MASK_X          11
#define TOP_MASK_Y          9
#define TOP_MASK_W          444
#define TOP_MASK_H          223

#define REST_X              18      /* 430x84 stadium pill right between top arch & bottom button */
#define REST_W              430
#define REST_Y              242
#define REST_H              84

#define BOT_MASK_X          46
#define BOT_MASK_Y          336
#define BOT_MASK_W          374
#define BOT_MASK_H          121

#define PICK_MASK_X         77
#define PICK_MASK_Y         380
#define PICK_MASK_W         312
#define PICK_MASK_H         77

/* Picker selection pill: matches Rest capsule's exact 430x84 stadium pill (r=42) */
#define PICK_PILL_X         18
#define PICK_PILL_Y         191     /* 233 - 42 (exact vertical center) */
#define PICK_PILL_W         430
#define PICK_PILL_H         84
#define PICK_PILL_R         42

#define WHEEL_STEP_PX       52.0f
#define WHEEL_CY_SCREEN     233     /* geometric center of 466x466 */
#define WHEEL_CLIP_Y        80
#define WHEEL_CLIP_H        298
#define WHEEL_CY_LOCAL      (WHEEL_CY_SCREEN - WHEEL_CLIP_Y) /* 153 */
#define WHEEL_SLOTS         5
#define DETENT_MIN_MS       38
#define INERTIA_IDLE_MS     110
#define OVERSCROLL_MAX      0.65f
#define OVERSCROLL_DAMP     0.28f

#define FOCUS_ALARM_PERIOD_MS  2100U  /* Rhythmic beat cadence (2.1s/beat) */
#define FOCUS_ALARM_MAX_BEATS  14     /* ~30s total auto-timeout if unattended */

/* TactOrb Ceramic OLED (Apple Precision Chassis x Google M3 Warm Macaron) Focus Tokens */
#define COL_FOCUS_CONT      0x161618  /* Apple anodized dark ceramic */
#define COL_FOCUS_CONT_PR   0x242428  /* Pressed ceramic */
#define COL_FOCUS_TITLE     0xF7C488  /* Apricot Macaron (harmonizes Apple Amber x M3 Peach) */
#define COL_FOCUS_NUM       0xFFFFFF  /* Pure OLED crisp white numerals */
#define COL_FOCUS_ADJ       0x8E8E93  /* Apple secondaryLabel */
#define COL_FOCUS_FAR       0x48484A  /* Apple tertiaryLabel */
#define COL_FOCUS_BTN       0xF7C488  /* Apricot Macaron CTA */
#define COL_FOCUS_BTN_PR    0xDFAC72  /* Pressed Apricot */
#define COL_FOCUS_ON_BTN    0x2A1A06  /* Deep espresso ink on Apricot */
#define COL_FOCUS_TRACK     0x2A2014  /* Subtle warm ceramic track on pure black */
#define COL_FOCUS_STOP_BG   0x242428  /* Anodized stop button */
#define COL_FOCUS_STOP_FG   0xFFFFFF  /* Crisp white stop glyph */
#define COL_FOCUS_SUB       0x8E8E93  /* Apple secondaryLabel */
#define COL_FOCUS_DONE_SUB  0xAEAEB2  /* Apple systemGray2 */

#define COL_REST_CONT       0x161618  /* Matching dark ceramic surface */
#define COL_REST_CONT_PR    0x242428  /* Matching pressed surface */
#define COL_REST_TITLE      0xCFE4B4  /* Pistachio Sage Macaron */
#define COL_REST_NUM        0xFFFFFF  /* Pure OLED crisp white numerals */
#define COL_REST_ADJ        0x8E8E93  /* Apple secondaryLabel */
#define COL_REST_FAR        0x48484A  /* Apple tertiaryLabel */
#define COL_REST_BTN        0xCFE4B4  /* Pistachio Sage Macaron CTA */
#define COL_REST_BTN_PR     0xB6CC9B  /* Pressed Sage */
#define COL_REST_ON_BTN     0x1E2E14  /* Deep moss ink on Sage */
#define COL_REST_TRACK      0x1A2416  /* Subtle sage ceramic track */
#define COL_REST_STOP_BG    0x242428  /* Anodized dark gray stop button */
#define COL_REST_ARROW      0xCFE4B4  /* Pistachio chevron accent */

#define COL_PAUSE_RING      0x28282C  /* Muted paused ring track */
#define COL_PAUSE_TITLE     0x98989D  /* Apple secondaryLabel */
#define COL_PAUSE_NUM       0xD1D1D6  /* Dimmed white paused digits */
#define COL_PAUSE_BTN_BG    0x2E1514  /* Restrained destructive coral-tint pill */
#define COL_PAUSE_BTN_PR    0x451F1D  /* Pressed destructive pill */
#define COL_PAUSE_BTN_FG    0xFF6961  /* Refined coral destructive label */

typedef enum {
    FVIEW_HOME = 0,
    FVIEW_PICKER,
    FVIEW_RUNNING,
} focus_view_t;

typedef enum {
    RSTATE_NONE = 0,
    RSTATE_FOCUS_RUN,
    RSTATE_REST_RUN,
    RSTATE_PAUSED,
    RSTATE_DONE,
} run_ui_state_t;

typedef struct {
    int id;             /* 0 = focus, 1 = rest */
    int lo;
    int hi;
    float pos;
    int val;
    int ticked_val;
    bool dragging;
    bool coasting;
    bool hit_bound_latched;
    float start_pos;
    int16_t start_x;
    int16_t start_y;
    int16_t last_y;
    uint32_t last_move_ms;
    uint32_t last_phys_ms;
    float vel;
    lv_obj_t *hit;
    lv_obj_t *slots[WHEEL_SLOTS];
    int8_t slot_tier[WHEEL_SLOTS];
} focus_wheel_t;

static focus_wheel_t s_wheels[2] = {
    { .id = 0, .lo = 1, .hi = 120, .pos = 25.0f, .val = 25, .ticked_val = 25 },
    { .id = 1, .lo = 1, .hi = 30,  .pos = 5.0f,  .val = 5,  .ticked_val = 5  },
};

static focus_view_t s_view = FVIEW_HOME;
static run_ui_state_t s_built_rstate = RSTATE_NONE;
static int s_edit_idx = 0;
static bool s_transitioning = false;

static bool s_running = false;
static bool s_done = false;
static bool s_resting = false;
static portMUX_TYPE s_focus_lock = portMUX_INITIALIZER_UNLOCKED;
static int s_round = 1;
static int s_remain = 1500;
static int s_total = 1500;
static int64_t s_deadline_us = 0;
static int64_t s_paused_left_us = 1500000000LL;
static uint32_t s_last_detent_ms = 0;

static lv_obj_t *s_root = NULL;
static lv_obj_t *s_card_focus = NULL;
static lv_obj_t *s_card_rest = NULL;
static lv_obj_t *s_btn_bot = NULL;
static lv_obj_t *s_blob = NULL;
static lv_obj_t *s_done_ring = NULL;
static lv_obj_t *s_done_ripple = NULL;
static lv_obj_t *s_done_sub_lbl = NULL;
static lv_obj_t *s_time_lbl = NULL;
static lv_obj_t *s_arc = NULL;
static lv_timer_t *s_phys_timer = NULL;

static bool s_alarm_active = false;
static bool s_just_finished = false;
static int s_alarm_beats_left = 0;
static uint32_t s_alarm_next_beat_ms = 0;
static lv_timer_t *s_alarm_timer = NULL;

static void build_view(void);
static void focus_alarm_stop(bool stop_audio);
static void trigger_done_visual_pulse(void);
void app_ui_focus_tick(void);

static float clampf(float v, float lo, float hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int clampi(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void anim_x_cb(void *var, int32_t v) { lv_obj_set_x((lv_obj_t *)var, (lv_coord_t)v); }
static void anim_y_cb(void *var, int32_t v) { lv_obj_set_y((lv_obj_t *)var, (lv_coord_t)v); }
static void anim_w_cb(void *var, int32_t v) { lv_obj_set_width((lv_obj_t *)var, (lv_coord_t)v); }
static void anim_h_cb(void *var, int32_t v) { lv_obj_set_height((lv_obj_t *)var, (lv_coord_t)v); }
static void anim_r_cb(void *var, int32_t v) { lv_obj_set_style_radius((lv_obj_t *)var, (lv_coord_t)v, 0); }

static void alarm_ring_anim_cb(void *var, int32_t v)
{
    lv_obj_t *o = (lv_obj_t *)var;
    /* v: 0 (peak flash) -> 1000 (settled glow) */
    lv_opa_t opa = (lv_opa_t)(255 - ((255 - 56) * v) / 1000);
    int bw = 12 - (7 * v) / 1000;
    if (bw < 5) bw = 5;
    lv_obj_set_style_border_opa(o, opa, 0);
    lv_obj_set_style_border_width(o, bw, 0);
}

static void alarm_ripple_anim_cb(void *var, int32_t v)
{
    lv_obj_t *o = (lv_obj_t *)var;
    /* v: 0 -> 1000: expands concentric halo from card rim to circular bezel */
    int d = 264 + ((452 - 264) * v) / 1000;
    int bw = 6 - (4 * v) / 1000;
    if (bw < 2) bw = 2;
    lv_opa_t opa = (lv_opa_t)(230 - (230 * v) / 1000);
    lv_obj_set_size(o, d, d);
    lv_obj_set_pos(o, 233 - d / 2, 233 - d / 2);
    lv_obj_set_style_border_width(o, bw, 0);
    lv_obj_set_style_border_opa(o, opa, 0);
}

static void start_anim(lv_obj_t *obj, lv_anim_exec_xcb_t cb,
                       int32_t from, int32_t to, uint32_t ms,
                       lv_anim_path_cb_t path, lv_anim_ready_cb_t ready)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, obj);
    lv_anim_set_exec_cb(&a, cb);
    lv_anim_set_values(&a, from, to);
    lv_anim_set_time(&a, ms);
    lv_anim_set_path_cb(&a, path);
    if (ready) lv_anim_set_ready_cb(&a, ready);
    lv_anim_start(&a);
}

static void fire_detent_feedback(void)
{
    uint32_t now = lv_tick_get();
    if (now - s_last_detent_ms >= DETENT_MIN_MS) {
        s_last_detent_ms = now;
        bsp_haptic_play_async(HAP_SELECTION);
        bsp_audio_play_tick_async();
    }
}

static void fire_bound_feedback(void)
{
    s_last_detent_ms = lv_tick_get();
    bsp_haptic_play_async(HAP_CONFIRM);
    bsp_audio_play_bound_async();
}

static lv_obj_t *make_text(lv_obj_t *parent, const char *text, int x, int y, int w,
                           const lv_font_t *font, lv_color_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, text);
    lv_obj_set_pos(l, x, y);
    lv_obj_set_width(l, w);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, color, 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_clear_flag(l, LV_OBJ_FLAG_CLICKABLE);
    return l;
}

static lv_obj_t *make_mask_btn(lv_obj_t *parent, const lv_img_dsc_t *dsc,
                               int x, int y, uint32_t bg_hex, uint32_t press_hex,
                               lv_event_cb_t cb, void *user_data)
{
    lv_obj_t *img = lv_img_create(parent);
    lv_img_set_src(img, dsc);
    lv_obj_set_pos(img, x, y);
    lv_obj_set_style_img_recolor(img, lv_color_hex(bg_hex), 0);
    lv_obj_set_style_img_recolor(img, lv_color_hex(press_hex), LV_STATE_PRESSED);
    lv_obj_set_style_img_recolor_opa(img, LV_OPA_COVER, 0);
    lv_obj_add_flag(img, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_clear_flag(img, LV_OBJ_FLAG_SCROLLABLE);
    if (cb) lv_obj_add_event_cb(img, cb, LV_EVENT_CLICKED, user_data);
    return img;
}

/* ---- Apple-Physics 3D Drum Wheel inside M3 Expressive Picker ---- */

static void wheel_render(focus_wheel_t *w)
{
    if (!w->slots[0]) return;
    int center_n = clampi((int)lroundf(w->pos), w->lo, w->hi);
    bool is_rest = (w->id == 1);
    lv_color_t c_num = lv_color_hex(is_rest ? COL_REST_NUM : COL_FOCUS_NUM);
    lv_color_t c_adj = lv_color_hex(is_rest ? COL_REST_ADJ : COL_FOCUS_ADJ);
    lv_color_t c_far = lv_color_hex(is_rest ? COL_REST_FAR : COL_FOCUS_FAR);

    for (int i = 0; i < WHEEL_SLOTS; i++) {
        lv_obj_t *lbl = w->slots[i];
        int n = center_n + (i - 2);
        if (n < w->lo || n > w->hi) {
            lv_obj_add_flag(lbl, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        float off = (float)n - w->pos;
        if (fabsf(off) > 2.45f) {
            lv_obj_add_flag(lbl, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_clear_flag(lbl, LV_OBJ_FLAG_HIDDEN);

        float dy = 148.0f * sinf(off * 0.46f);
        float aoff = fabsf(off);

        const lv_font_t *font;
        lv_color_t col;
        int lh;
        int8_t tier;
        if (aoff < 0.45f) {
            font = UI_FONT_TIME;   /* 48px centered hero numeral */
            col = c_num;
            lh = 52;
            tier = 0;
        } else if (aoff < 1.45f) {
            font = UI_FONT_TITLE;  /* 32px adjacent */
            col = c_adj;
            lh = 36;
            tier = 1;
        } else {
            font = UI_FONT_AUX;    /* 20px far edge */
            col = c_far;
            lh = 24;
            tier = 2;
        }

        char buf[8];
        snprintf(buf, sizeof(buf), "%d", n);
        if (strcmp(lv_label_get_text(lbl), buf) != 0) {
            lv_label_set_text(lbl, buf);
        }
        if (w->slot_tier[i] != tier) {
            w->slot_tier[i] = tier;
            lv_obj_set_style_text_font(lbl, font, 0);
            lv_obj_set_style_text_color(lbl, col, 0);
        }
        lv_obj_set_pos(lbl, 90, (lv_coord_t)lroundf((float)WHEEL_CY_LOCAL + dy) - lh / 2);
    }
}

static void wheel_apply_pos(focus_wheel_t *w, float pos, bool allow_feedback)
{
    w->pos = clampf(pos, (float)w->lo - OVERSCROLL_MAX, (float)w->hi + OVERSCROLL_MAX);

    bool in_overscroll = (w->pos < (float)w->lo - 0.04f) || (w->pos > (float)w->hi + 0.04f);
    if (in_overscroll) {
        if (!w->hit_bound_latched && allow_feedback) {
            w->hit_bound_latched = true;
            fire_bound_feedback();
        }
    } else {
        w->hit_bound_latched = false;
    }

    w->val = clampi((int)lroundf(w->pos), w->lo, w->hi);

    int new_tick = w->ticked_val;
    if (w->pos >= (float)(w->ticked_val + 1)) {
        new_tick = clampi((int)floorf(w->pos), w->lo, w->hi);
    } else if (w->pos <= (float)(w->ticked_val - 1)) {
        new_tick = clampi((int)ceilf(w->pos), w->lo, w->hi);
    }
    if (new_tick != w->ticked_val) {
        w->ticked_val = new_tick;
        if (allow_feedback) {
            fire_detent_feedback();
        }
    }
    wheel_render(w);
}

static void wheel_physics_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_root || s_view != FVIEW_PICKER) return;

    focus_wheel_t *w = &s_wheels[s_edit_idx];
    if (!w->coasting || w->dragging) {
        if (s_phys_timer) lv_timer_pause(s_phys_timer);
        return;
    }

    uint32_t now = lv_tick_get();
    uint32_t dt_ms = now - w->last_phys_ms;
    if (dt_ms < 8) dt_ms = 8;
    if (dt_ms > 50) dt_ms = 50;
    w->last_phys_ms = now;
    float dt_scale = (float)dt_ms / 16.0f;

    if (w->pos < (float)w->lo || w->pos > (float)w->hi) {
        float bound = (w->pos < (float)w->lo) ? (float)w->lo : (float)w->hi;
        float diff = bound - w->pos;
        w->vel = 0.0f;
        if (fabsf(diff) < 0.012f) {
            w->coasting = false;
            wheel_apply_pos(w, bound, false);
        } else {
            float k_pull = 1.0f - powf(0.74f, dt_scale);
            wheel_apply_pos(w, w->pos + diff * k_pull, false);
        }
        return;
    }

    if (fabsf(w->vel) > 0.022f) {
        float next = w->pos + w->vel * dt_scale;
        w->vel *= powf(0.9982f, (float)dt_ms);

        if (next < (float)w->lo) {
            w->vel = 0.0f;
            wheel_apply_pos(w, (float)w->lo - 0.18f, true);
        } else if (next > (float)w->hi) {
            w->vel = 0.0f;
            wheel_apply_pos(w, (float)w->hi + 0.18f, true);
        } else {
            wheel_apply_pos(w, next, true);
        }
        return;
    }

    float target = clampf(roundf(w->pos), (float)w->lo, (float)w->hi);
    float diff = target - w->pos;
    if (fabsf(diff) < 0.015f) {
        w->vel = 0.0f;
        w->coasting = false;
        wheel_apply_pos(w, target, true);
        int ti = (int)lroundf(target);
        if (ti != w->ticked_val) {
            w->ticked_val = ti;
            fire_detent_feedback();
        }
        if (s_phys_timer) lv_timer_pause(s_phys_timer);
    } else {
        float k_snap = 1.0f - powf(0.76f, dt_scale);
        wheel_apply_pos(w, w->pos + diff * k_snap, true);
    }
}

static void wheel_start_physics(focus_wheel_t *w, float initial_vel)
{
    float av = fabsf(initial_vel);
    float boost = (av > 0.18f) ? (1.0f + av * 1.15f) : 1.0f;
    w->vel = clampf(initial_vel * boost, -4.2f, 4.2f);
    w->last_phys_ms = lv_tick_get();
    w->coasting = true;
    if (s_phys_timer) {
        lv_timer_resume(s_phys_timer);
    }
}

static void wheel_touch_cb(lv_event_t *e)
{
    focus_wheel_t *w = (focus_wheel_t *)lv_event_get_user_data(e);
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_get_act();
    if (!indev) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);

    if (code == LV_EVENT_PRESSED) {
        w->coasting = false;
        w->dragging = true;
        w->start_pos = w->pos;
        w->start_x = p.x;
        w->start_y = p.y;
        w->last_y = p.y;
        w->last_move_ms = lv_tick_get();
        w->vel = 0.0f;
    } else if (code == LV_EVENT_PRESSING) {
        if (!w->dragging) return;
        uint32_t now = lv_tick_get();
        uint32_t dt = now - w->last_move_ms;
        if (dt < 8) dt = 8;
        if (p.y != w->last_y) {
            float v = (((float)(w->last_y - p.y) / WHEEL_STEP_PX) / (float)dt) * 16.0f;
            if ((v > 0.0f && w->vel < 0.0f) || (v < 0.0f && w->vel > 0.0f)) {
                w->vel = v;
            } else if (fabsf(v) >= fabsf(w->vel)) {
                w->vel = w->vel * 0.20f + v * 0.80f;
            } else {
                w->vel = w->vel * 0.78f + v * 0.22f;
            }
            w->last_y = p.y;
            w->last_move_ms = now;
        }
        float raw = w->start_pos - (float)(p.y - w->start_y) / WHEEL_STEP_PX;
        float mapped = raw;
        if (raw < (float)w->lo) {
            mapped = (float)w->lo - ((float)w->lo - raw) * OVERSCROLL_DAMP;
        } else if (raw > (float)w->hi) {
            mapped = (float)w->hi + (raw - (float)w->hi) * OVERSCROLL_DAMP;
        }
        wheel_apply_pos(w, mapped, true);
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        if (!w->dragging) return;
        w->dragging = false;
        int dx = p.x - w->start_x;
        int dy = p.y - w->start_y;
        int dist = (dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy);
        if (dist < 12) {
            int step = (int)lroundf((float)(p.y - WHEEL_CY_SCREEN) / WHEEL_STEP_PX);
            if (step != 0) {
                float target = clampf(roundf(w->pos + (float)step), (float)w->lo, (float)w->hi);
                wheel_apply_pos(w, target, true);
            }
            wheel_start_physics(w, 0.0f);
        } else {
            uint32_t idle = lv_tick_get() - w->last_move_ms;
            wheel_start_physics(w, (idle < INERTIA_IDLE_MS) ? w->vel : 0.0f);
        }
    }
}

/* ---- Section 04: Continuous Shape-Morphing Transition (280ms 60FPS) ---- */

static void morph_to_picker_done_cb(lv_anim_t *a)
{
    (void)a;
    s_transitioning = false;
    if (!s_root) return;
    s_view = FVIEW_PICKER;
    build_view();
}

static void on_home_container_clicked(lv_event_t *e)
{
    if (s_transitioning || !s_card_focus || !s_card_rest || !s_btn_bot) return;
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    s_edit_idx = (idx == 1) ? 1 : 0;
    s_transitioning = true;
    bsp_haptic_play_async(HAP_TAP);

    lv_obj_add_flag(s_card_focus, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_card_rest, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clean(s_btn_bot);

    /* Create a clean 60FPS morph proxy pill from tapped container -> centered 380x104 picker pill */
    lv_obj_t *proxy = lv_obj_create(s_root);
    int sx = (s_edit_idx == 0) ? (TOP_MASK_X + 16) : REST_X;
    int sy = (s_edit_idx == 0) ? (TOP_MASK_Y + 40) : REST_Y;
    int sw = (s_edit_idx == 0) ? (TOP_MASK_W - 32) : REST_W;
    int sh = (s_edit_idx == 0) ? (TOP_MASK_H - 40) : REST_H;
    lv_obj_set_pos(proxy, sx, sy);
    lv_obj_set_size(proxy, sw, sh);
    lv_obj_set_style_radius(proxy, PICK_PILL_R, 0);
    lv_obj_set_style_bg_color(proxy, lv_color_hex(s_edit_idx == 0 ? COL_FOCUS_CONT : COL_REST_CONT), 0);
    lv_obj_set_style_bg_opa(proxy, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(proxy, 0, 0);
    lv_obj_set_style_shadow_width(proxy, 0, 0);
    lv_obj_clear_flag(proxy, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    start_anim(proxy, anim_x_cb, sx, PICK_PILL_X, 260, lv_anim_path_ease_out, NULL);
    start_anim(proxy, anim_y_cb, sy, PICK_PILL_Y, 260, lv_anim_path_ease_out, NULL);
    start_anim(proxy, anim_w_cb, sw, PICK_PILL_W, 260, lv_anim_path_ease_out, NULL);
    start_anim(proxy, anim_h_cb, sh, PICK_PILL_H, 260, lv_anim_path_ease_out, morph_to_picker_done_cb);

    /* Bottom edge-hugging mask smoothly glides down into picker ✓ position */
    if (s_edit_idx == 1) {
        lv_obj_set_style_img_recolor(s_btn_bot, lv_color_hex(COL_REST_BTN), 0);
    }
    start_anim(s_btn_bot, anim_y_cb, BOT_MASK_Y, PICK_MASK_Y, 260, lv_anim_path_ease_out, NULL);
}

/* ---- Completion Alarm Engine (Synced Warm-Glass Chord + Triple Haptic + OLED Halo) ---- */

static void trigger_done_visual_pulse(void)
{
    if (!s_root || s_built_rstate != RSTATE_DONE) return;
    if (s_done_ring) {
        lv_anim_del(s_done_ring, alarm_ring_anim_cb);
        start_anim(s_done_ring, alarm_ring_anim_cb, 0, 1000, 1150, lv_anim_path_ease_out, NULL);
    }
    if (s_done_ripple) {
        lv_obj_clear_flag(s_done_ripple, LV_OBJ_FLAG_HIDDEN);
        lv_anim_del(s_done_ripple, alarm_ripple_anim_cb);
        start_anim(s_done_ripple, alarm_ripple_anim_cb, 0, 1000, 920, lv_anim_path_ease_out, NULL);
    }
}

static void focus_alarm_settle_visuals(void)
{
    if (!s_root || s_built_rstate != RSTATE_DONE) return;
    if (s_done_ring) {
        lv_anim_del(s_done_ring, alarm_ring_anim_cb);
        lv_obj_set_style_border_width(s_done_ring, 4, 0);
        lv_obj_set_style_border_opa(s_done_ring, LV_OPA_30, 0);
    }
    if (s_done_ripple) {
        lv_anim_del(s_done_ripple, alarm_ripple_anim_cb);
        lv_obj_add_flag(s_done_ripple, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_blob) {
        lv_obj_set_style_border_opa(s_blob, LV_OPA_20, 0);
    }
    if (s_done_sub_lbl) {
        uint32_t sub_col = s_resting ? COL_REST_TITLE : COL_FOCUS_DONE_SUB;
        lv_label_set_text(s_done_sub_lbl, s_resting ? "准备好了，继续专注" : "做得不错，休息一下");
        lv_obj_set_style_text_color(s_done_sub_lbl, lv_color_hex(sub_col), 0);
    }
}

static void focus_alarm_stop(bool stop_audio)
{
    bool was_active = s_alarm_active;
    s_alarm_active = false;
    s_alarm_beats_left = 0;
    if (s_alarm_timer) {
        lv_timer_del(s_alarm_timer);
        s_alarm_timer = NULL;
    }
    if (stop_audio) {
        bsp_audio_stop_timer_alarm();
    }
    if (was_active) {
        focus_alarm_settle_visuals();
    }
}

static void alarm_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_alarm_active || !s_done) {
        focus_alarm_stop(false);
        return;
    }
    uint32_t now = lv_tick_get();

    if ((int32_t)(now - s_alarm_next_beat_ms) >= 0) {
        if (s_alarm_beats_left <= 0) {
            focus_alarm_stop(false);
            return;
        }
        s_alarm_beats_left--;
        s_alarm_next_beat_ms = now + FOCUS_ALARM_PERIOD_MS;

        /* Strong resonant double-burst tabletop vibration + gentle 4-note glass chord + OLED halo */
        bsp_haptic_play_async(HAP_ALARM);
        bsp_audio_play_timer_done_async();
        trigger_done_visual_pulse();
    }
}

static void focus_alarm_start(void)
{
    focus_alarm_stop(true);
    s_alarm_active = true;
    s_alarm_beats_left = FOCUS_ALARM_MAX_BEATS;
    s_alarm_next_beat_ms = lv_tick_get(); /* Fire beat #1 immediately */
    s_alarm_timer = lv_timer_create(alarm_timer_cb, 40, NULL);
    /* Trigger beat #1 synchronously on transition so there is zero latency */
    alarm_timer_cb(s_alarm_timer);
}

static void on_done_card_clicked(lv_event_t *e)
{
    (void)e;
    if (s_alarm_active) {
        focus_alarm_stop(true);
        bsp_haptic_play_async(HAP_TAP);
    }
}

/* ---- Timer Controls ---- */

static void start_phase(bool rest_phase)
{
    focus_alarm_stop(true);
    s_just_finished = false;
    s_wheels[0].coasting = false;
    s_wheels[1].coasting = false;
    s_wheels[0].pos = (float)s_wheels[0].val;
    s_wheels[1].pos = (float)s_wheels[1].val;
    if (s_phys_timer) lv_timer_pause(s_phys_timer);

    portENTER_CRITICAL(&s_focus_lock);
    if (!rest_phase && s_resting) {
        s_round++;
    }
    s_resting = rest_phase;
    s_total = (s_resting ? s_wheels[1].val : s_wheels[0].val) * 60;
    s_remain = s_total;
    s_paused_left_us = (int64_t)s_remain * 1000000LL;
    s_deadline_us = esp_timer_get_time() + s_paused_left_us;
    s_view = FVIEW_RUNNING;
    s_done = false;
    s_running = true;
    portEXIT_CRITICAL(&s_focus_lock);
    bsp_haptic_play_async(HAP_CONFIRM);
    build_view();
}

static void on_start_clicked(lv_event_t *e)
{
    (void)e;
    if (s_transitioning) return;
    s_round = 1;
    start_phase(false);
}

static void on_picker_done_clicked(lv_event_t *e)
{
    (void)e;
    focus_wheel_t *w = &s_wheels[s_edit_idx];
    w->coasting = false;
    w->pos = (float)w->val;
    w->ticked_val = w->val;
    s_view = FVIEW_HOME;
    bsp_haptic_play_async(HAP_CONFIRM);
    build_view();
}

static void on_stop_clicked(lv_event_t *e)
{
    (void)e;
    focus_alarm_stop(true);
    portENTER_CRITICAL(&s_focus_lock);
    s_just_finished = false;
    s_running = false;
    s_done = false;
    s_resting = false;
    s_view = FVIEW_HOME;
    portEXIT_CRITICAL(&s_focus_lock);
    bsp_haptic_play_async(HAP_TAP);
    build_view();
}

static bool pause_before_deadline(void)
{
    int64_t left = s_deadline_us - esp_timer_get_time();
    if (left <= 0) {
        app_ui_focus_tick();
        return false;
    }
    portENTER_CRITICAL(&s_focus_lock);
    s_paused_left_us = left;
    s_remain = (int)((left + 999999LL) / 1000000LL);
    s_running = false;
    portEXIT_CRITICAL(&s_focus_lock);
    return true;
}

static void on_pause_resume_clicked(lv_event_t *e)
{
    (void)e;
    if (s_done) {
        start_phase(!s_resting);
        return;
    }
    if (s_running) {
        if (!pause_before_deadline()) return;
    } else {
        s_deadline_us = esp_timer_get_time() + s_paused_left_us;
        s_running = true;
    }
    bsp_haptic_play_async(HAP_CONFIRM);
    build_view();
}

static run_ui_state_t current_run_state(void)
{
    if (s_done) return RSTATE_DONE;
    if (!s_running) return RSTATE_PAUSED;
    return s_resting ? RSTATE_REST_RUN : RSTATE_FOCUS_RUN;
}

static void clear_widget_refs(void)
{
    s_transitioning = false;
    if (s_card_focus) lv_anim_del(s_card_focus, NULL);
    if (s_card_rest) lv_anim_del(s_card_rest, NULL);
    if (s_btn_bot) lv_anim_del(s_btn_bot, NULL);
    if (s_blob) lv_anim_del(s_blob, NULL);
    if (s_done_ring) lv_anim_del(s_done_ring, NULL);
    if (s_done_ripple) lv_anim_del(s_done_ripple, NULL);
    if (s_phys_timer) {
        lv_timer_del(s_phys_timer);
        s_phys_timer = NULL;
    }
    s_card_focus = NULL;
    s_card_rest = NULL;
    s_btn_bot = NULL;
    s_blob = NULL;
    s_done_ring = NULL;
    s_done_ripple = NULL;
    s_done_sub_lbl = NULL;
    s_time_lbl = NULL;
    s_arc = NULL;
    s_built_rstate = RSTATE_NONE;
    for (int k = 0; k < 2; k++) {
        s_wheels[k].dragging = false;
        s_wheels[k].coasting = false;
        s_wheels[k].hit = NULL;
        for (int i = 0; i < WHEEL_SLOTS; i++) {
            s_wheels[k].slots[i] = NULL;
            s_wheels[k].slot_tier[i] = -1;
        }
    }
}

static void add_play_text_row(lv_obj_t *btn, const char *cn_text, int y_off, uint32_t fg_hex)
{
    /* Horizontal centered row: [▶] + [cn_text] (Montserrat icon + Chinese font) */
    lv_obj_t *row = lv_obj_create(btn);
    lv_obj_set_size(row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_style_pad_column(row, 8, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *ico = lv_label_create(row);
    lv_label_set_text(ico, LV_SYMBOL_PLAY);
    lv_obj_set_style_text_font(ico, UI_FONT_AUX, 0);
    lv_obj_set_style_text_color(ico, lv_color_hex(fg_hex), 0);

    lv_obj_t *lbl = lv_label_create(row);
    lv_label_set_text(lbl, cn_text);
    lv_obj_set_style_text_font(lbl, UI_FONT_CN_BODY, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(fg_hex), 0);

    lv_obj_align(row, LV_ALIGN_TOP_MID, 0, y_off);
}

static void build_view(void)
{
    if (!s_root) return;
    clear_widget_refs();
    lv_obj_clean(s_root);
    lv_obj_set_style_bg_color(s_root, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);

    if (s_view == FVIEW_HOME) {
        /* ---- 01/02. Home: Exact SVG Bezier Alpha Masks (B · Warm Material) ---- */
        /* 1. Top Focus Arch (4x4 AA ALPHA_8BIT mask at 24,19, 418x215) */
        s_card_focus = make_mask_btn(s_root, &focus_mask_top_dsc,
                                     TOP_MASK_X, TOP_MASK_Y,
                                     COL_FOCUS_CONT, COL_FOCUS_CONT_PR,
                                     on_home_container_clicked, (void *)(intptr_t)0);

        make_text(s_card_focus, "专注时长", (TOP_MASK_W - 200) / 2, 34, 200,
                  UI_FONT_CN_CAPTION, lv_color_hex(COL_FOCUS_TITLE));

        char fnum[8];
        snprintf(fnum, sizeof(fnum), "%d", s_wheels[0].val);
        lv_obj_t *fnl = lv_label_create(s_card_focus);
        lv_label_set_text(fnl, fnum);
        lv_obj_set_style_text_font(fnl, UI_FONT_DISPLAY_116, 0);
        lv_obj_set_style_text_color(fnl, lv_color_hex(COL_FOCUS_NUM), 0);
        lv_obj_align(fnl, LV_ALIGN_CENTER, -12, 16);
        lv_obj_clear_flag(fnl, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *ful = lv_label_create(s_card_focus);
        lv_label_set_text(ful, "分");
        lv_obj_set_style_text_font(ful, UI_FONT_CN_BODY, 0);
        lv_obj_set_style_text_color(ful, lv_color_hex(COL_FOCUS_TITLE), 0);
        lv_obj_align_to(ful, fnl, LV_ALIGN_OUT_RIGHT_BOTTOM, 6, -14);
        lv_obj_clear_flag(ful, LV_OBJ_FLAG_CLICKABLE);

        /* 2. Middle Rest Capsule (414x82 smooth stadium pill) */
        s_card_rest = lv_btn_create(s_root);
        lv_obj_set_pos(s_card_rest, REST_X, REST_Y);
        lv_obj_set_size(s_card_rest, REST_W, REST_H);
        lv_obj_set_style_radius(s_card_rest, 41, 0);
        lv_obj_set_style_radius(s_card_rest, 24, LV_STATE_PRESSED);
        lv_obj_set_style_bg_color(s_card_rest, lv_color_hex(COL_REST_CONT), 0);
        lv_obj_set_style_bg_color(s_card_rest, lv_color_hex(COL_REST_CONT_PR), LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(s_card_rest, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(s_card_rest, 0, 0);
        lv_obj_set_style_shadow_width(s_card_rest, 0, 0);
        lv_obj_set_style_pad_all(s_card_rest, 0, 0);
        lv_obj_add_flag(s_card_rest, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_add_event_cb(s_card_rest, on_home_container_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)1);

        lv_obj_t *rlbl = lv_label_create(s_card_rest);
        lv_label_set_text(rlbl, "休息");
        lv_obj_set_style_text_font(rlbl, UI_FONT_CN_BODY, 0);
        lv_obj_set_style_text_color(rlbl, lv_color_hex(COL_REST_TITLE), 0);
        lv_obj_align(rlbl, LV_ALIGN_LEFT_MID, 38, 0);
        lv_obj_clear_flag(rlbl, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *rarr = lv_label_create(s_card_rest);
        lv_label_set_text(rarr, LV_SYMBOL_RIGHT);
        lv_obj_set_style_text_font(rarr, UI_FONT_AUX, 0);
        lv_obj_set_style_text_color(rarr, lv_color_hex(COL_REST_ARROW), 0);
        lv_obj_align(rarr, LV_ALIGN_RIGHT_MID, -28, 0);
        lv_obj_clear_flag(rarr, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *rul = lv_label_create(s_card_rest);
        lv_label_set_text(rul, "分");
        lv_obj_set_style_text_font(rul, UI_FONT_CN_CAPTION, 0);
        lv_obj_set_style_text_color(rul, lv_color_hex(COL_REST_TITLE), 0);
        lv_obj_align(rul, LV_ALIGN_RIGHT_MID, -52, 2);
        lv_obj_clear_flag(rul, LV_OBJ_FLAG_CLICKABLE);

        char rnum[8];
        snprintf(rnum, sizeof(rnum), "%d", s_wheels[1].val);
        lv_obj_t *rnl = lv_label_create(s_card_rest);
        lv_label_set_text(rnl, rnum);
        lv_obj_set_style_text_font(rnl, UI_FONT_TITLE, 0);
        lv_obj_set_style_text_color(rnl, lv_color_hex(COL_REST_NUM), 0);
        lv_obj_align_to(rnl, rul, LV_ALIGN_OUT_LEFT_MID, -6, -2);
        lv_obj_clear_flag(rnl, LV_OBJ_FLAG_CLICKABLE);

        /* 3. Bottom Edge-Hugging Start Button (4x4 AA Bezier mask at 54,338, 358x109) */
        s_btn_bot = make_mask_btn(s_root, &focus_mask_bot_dsc,
                                  BOT_MASK_X, BOT_MASK_Y,
                                  COL_FOCUS_BTN, COL_FOCUS_BTN_PR,
                                  on_start_clicked, NULL);
        add_play_text_row(s_btn_bot, "开始", 34, COL_FOCUS_ON_BTN);
    } else if (s_view == FVIEW_PICKER) {
        /* ---- 03. Unified Material 3 Expressive Time Picker ---- */
        bool is_rest = (s_edit_idx == 1);
        uint32_t cont_hex  = is_rest ? COL_REST_CONT   : COL_FOCUS_CONT;
        uint32_t title_hex = is_rest ? COL_REST_TITLE  : COL_FOCUS_TITLE;
        uint32_t btn_hex   = is_rest ? COL_REST_BTN    : COL_FOCUS_BTN;
        uint32_t btn_pr    = is_rest ? COL_REST_BTN_PR : COL_FOCUS_BTN_PR;
        uint32_t on_btn    = is_rest ? COL_REST_ON_BTN : COL_FOCUS_ON_BTN;

        make_text(s_root, is_rest ? "休息时长" : "专注时长",
                  113, 38, 240, UI_FONT_CN_BODY, lv_color_hex(title_hex));

        /* Centered selection pill: matches Rest capsule 430x84 stadium pill (r=42) */
        lv_obj_t *pill = lv_obj_create(s_root);
        lv_obj_set_pos(pill, PICK_PILL_X, PICK_PILL_Y);
        lv_obj_set_size(pill, PICK_PILL_W, PICK_PILL_H);
        lv_obj_set_style_radius(pill, PICK_PILL_R, 0);
        lv_obj_set_style_bg_color(pill, lv_color_hex(cont_hex), 0);
        lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(pill, 0, 0);
        lv_obj_set_style_shadow_width(pill, 0, 0);
        lv_obj_clear_flag(pill, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *clip = lv_obj_create(s_root);
        lv_obj_set_pos(clip, 43, WHEEL_CLIP_Y);
        lv_obj_set_size(clip, 380, WHEEL_CLIP_H);
        lv_obj_set_style_bg_opa(clip, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(clip, 0, 0);
        lv_obj_set_style_shadow_width(clip, 0, 0);
        lv_obj_set_style_pad_all(clip, 0, 0);
        lv_obj_clear_flag(clip, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

        make_text(clip, "分", 242, WHEEL_CY_LOCAL - 12, 48,
                  UI_FONT_CN_BODY, lv_color_hex(title_hex));

        focus_wheel_t *w = &s_wheels[s_edit_idx];
        w->pos = (float)w->val;
        w->ticked_val = w->val;
        w->vel = 0.0f;
        w->coasting = false;
        w->hit_bound_latched = false;

        for (int i = 0; i < WHEEL_SLOTS; i++) {
            lv_obj_t *l = lv_label_create(clip);
            lv_label_set_text(l, "0");
            lv_obj_set_width(l, 160);
            lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_clear_flag(l, LV_OBJ_FLAG_CLICKABLE);
            w->slots[i] = l;
        }

        lv_obj_t *hit = lv_obj_create(clip);
        lv_obj_set_pos(hit, 0, 0);
        lv_obj_set_size(hit, 380, WHEEL_CLIP_H);
        lv_obj_set_style_bg_opa(hit, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(hit, 0, 0);
        lv_obj_set_style_pad_all(hit, 0, 0);
        lv_obj_clear_flag(hit, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(hit, wheel_touch_cb, LV_EVENT_PRESSED, w);
        lv_obj_add_event_cb(hit, wheel_touch_cb, LV_EVENT_PRESSING, w);
        lv_obj_add_event_cb(hit, wheel_touch_cb, LV_EVENT_RELEASED, w);
        lv_obj_add_event_cb(hit, wheel_touch_cb, LV_EVENT_PRESS_LOST, w);
        w->hit = hit;
        wheel_render(w);

        s_phys_timer = lv_timer_create(wheel_physics_cb, 16, NULL);
        lv_timer_pause(s_phys_timer);

        /* Bottom Edge-Hugging Confirm Button (4x4 AA Bezier mask at 75,388, 316x59) */
        lv_obj_t *ok_btn = make_mask_btn(s_root, &focus_mask_pick_dsc,
                                         PICK_MASK_X, PICK_MASK_Y,
                                         btn_hex, btn_pr,
                                         on_picker_done_clicked, NULL);
        lv_obj_t *okl = lv_label_create(ok_btn);
        lv_label_set_text(okl, LV_SYMBOL_OK);
        lv_obj_set_style_text_font(okl, UI_FONT_BODY, 0);
        lv_obj_set_style_text_color(okl, lv_color_hex(on_btn), 0);
        lv_obj_align(okl, LV_ALIGN_CENTER, 0, -2);
    } else {
        /* ---- 05. Four Dedicated Runtime States ---- */
        run_ui_state_t rs = current_run_state();
        s_built_rstate = rs;

        if (rs == RSTATE_FOCUS_RUN || rs == RSTATE_REST_RUN) {
            bool is_rest = (rs == RSTATE_REST_RUN);
            uint32_t ring_col  = is_rest ? COL_REST_BTN     : COL_FOCUS_BTN;
            uint32_t track_col = is_rest ? COL_REST_TRACK   : COL_FOCUS_TRACK;
            uint32_t title_col = is_rest ? COL_REST_TITLE   : COL_FOCUS_TITLE;
            uint32_t num_col   = is_rest ? COL_REST_NUM     : COL_FOCUS_NUM;
            uint32_t sub_col   = is_rest ? COL_REST_ADJ     : COL_FOCUS_SUB;
            uint32_t stop_bg   = is_rest ? COL_REST_STOP_BG : COL_FOCUS_STOP_BG;
            uint32_t stop_fg   = is_rest ? COL_REST_NUM     : COL_FOCUS_STOP_FG;
            uint32_t pause_fg  = is_rest ? COL_REST_ON_BTN  : COL_FOCUS_ON_BTN;

            s_arc = lv_arc_create(s_root);
            lv_obj_set_size(s_arc, 450, 450);
            lv_obj_set_pos(s_arc, 8, 8);
            lv_arc_set_rotation(s_arc, 270);
            lv_arc_set_bg_angles(s_arc, 0, 360);
            lv_arc_set_range(s_arc, 0, 1000);
            lv_obj_set_style_arc_width(s_arc, 12, LV_PART_MAIN);
            lv_obj_set_style_arc_color(s_arc, lv_color_hex(track_col), LV_PART_MAIN);
            lv_obj_set_style_arc_width(s_arc, 12, LV_PART_INDICATOR);
            lv_obj_set_style_arc_color(s_arc, lv_color_hex(ring_col), LV_PART_INDICATOR);
            lv_obj_set_style_arc_rounded(s_arc, true, LV_PART_INDICATOR);
            lv_obj_set_style_bg_opa(s_arc, LV_OPA_TRANSP, LV_PART_KNOB);
            lv_obj_set_style_bg_opa(s_arc, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(s_arc, 0, 0);
            lv_obj_clear_flag(s_arc, LV_OBJ_FLAG_CLICKABLE);

            make_text(s_root, is_rest ? "休息中" : "专注中",
                      113, 68, 240, UI_FONT_CN_BODY, lv_color_hex(title_col));

            /* Giant 88px SF Rounded countdown matching design mockup */
            s_time_lbl = make_text(s_root, "25:00", 33, 122, 400,
                                   &tactorb_num88, lv_color_hex(num_col));

            char sub[48];
            if (is_rest) {
                snprintf(sub, sizeof(sub), "下一阶段 · 专注");
            } else {
                snprintf(sub, sizeof(sub), "第 %d 轮 · 休息 %d 分钟", s_round, s_wheels[1].val);
            }
            make_text(s_root, sub, 63, 236, 340, UI_FONT_CN_CAPTION, lv_color_hex(sub_col));

            /* Wear OS 6 Split-Arc Edge-Hugging Stop (■) & Pause (||) Wedges */
            lv_obj_t *stop_btn = make_mask_btn(s_root, &focus_mask_run_l_dsc,
                                               RUN_L_MASK_X, RUN_L_MASK_Y,
                                               stop_bg, is_rest ? COL_REST_CONT_PR : COL_PAUSE_BTN_PR,
                                               on_stop_clicked, NULL);
            lv_obj_t *sq = lv_obj_create(stop_btn);
            lv_obj_set_size(sq, 26, 26);
            lv_obj_align(sq, LV_ALIGN_CENTER, 10, -4);
            lv_obj_set_style_radius(sq, 6, 0);
            lv_obj_set_style_bg_color(sq, lv_color_hex(stop_fg), 0);
            lv_obj_set_style_bg_opa(sq, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(sq, 0, 0);
            lv_obj_clear_flag(sq, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

            lv_obj_t *pause_btn = make_mask_btn(s_root, &focus_mask_run_r_dsc,
                                                RUN_R_MASK_X, RUN_R_MASK_Y,
                                                ring_col, is_rest ? COL_REST_BTN_PR : COL_FOCUS_BTN_PR,
                                                on_pause_resume_clicked, NULL);
            for (int b = 0; b < 2; b++) {
                lv_obj_t *bar = lv_obj_create(pause_btn);
                lv_obj_set_size(bar, 8, 30);
                lv_obj_align(bar, LV_ALIGN_CENTER, b == 0 ? -18 : -2, -4);
                lv_obj_set_style_radius(bar, 4, 0);
                lv_obj_set_style_bg_color(bar, lv_color_hex(pause_fg), 0);
                lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
                lv_obj_set_style_border_width(bar, 0, 0);
                lv_obj_clear_flag(bar, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
            }
        } else if (rs == RSTATE_PAUSED) {
            /* Paused State: Muted ring + "已暂停" + giant 88px countdown + "结束本轮" + "▶ 继续" */
            s_arc = lv_arc_create(s_root);
            lv_obj_set_size(s_arc, 450, 450);
            lv_obj_set_pos(s_arc, 8, 8);
            lv_arc_set_rotation(s_arc, 270);
            lv_arc_set_bg_angles(s_arc, 0, 360);
            lv_arc_set_range(s_arc, 0, 1000);
            lv_obj_set_style_arc_width(s_arc, 10, LV_PART_MAIN);
            lv_obj_set_style_arc_color(s_arc, lv_color_hex(COL_PAUSE_RING), LV_PART_MAIN);
            lv_obj_set_style_arc_width(s_arc, 10, LV_PART_INDICATOR);
            lv_obj_set_style_arc_color(s_arc, lv_color_hex(COL_PAUSE_TITLE), LV_PART_INDICATOR);
            lv_obj_set_style_arc_rounded(s_arc, true, LV_PART_INDICATOR);
            lv_obj_set_style_bg_opa(s_arc, LV_OPA_TRANSP, LV_PART_KNOB);
            lv_obj_set_style_bg_opa(s_arc, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(s_arc, 0, 0);
            lv_obj_clear_flag(s_arc, LV_OBJ_FLAG_CLICKABLE);

            make_text(s_root, "已暂停", 113, 66, 240,
                      UI_FONT_CN_BODY, lv_color_hex(COL_PAUSE_TITLE));

            s_time_lbl = make_text(s_root, "25:00", 33, 120, 400,
                                   &tactorb_num88, lv_color_hex(COL_PAUSE_NUM));

            /* Middle capsule: "结束本轮" (390x78) */
            lv_obj_t *end_btn = lv_btn_create(s_root);
            lv_obj_set_pos(end_btn, 38, 244);
            lv_obj_set_size(end_btn, 390, 78);
            lv_obj_set_style_radius(end_btn, 39, 0);
            lv_obj_set_style_radius(end_btn, 20, LV_STATE_PRESSED);
            lv_obj_set_style_bg_color(end_btn, lv_color_hex(COL_PAUSE_BTN_BG), 0);
            lv_obj_set_style_bg_color(end_btn, lv_color_hex(COL_PAUSE_BTN_PR), LV_STATE_PRESSED);
            lv_obj_set_style_bg_opa(end_btn, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(end_btn, 0, 0);
            lv_obj_set_style_shadow_width(end_btn, 0, 0);
            lv_obj_add_flag(end_btn, LV_OBJ_FLAG_EVENT_BUBBLE);
            lv_obj_add_event_cb(end_btn, on_stop_clicked, LV_EVENT_CLICKED, NULL);

            lv_obj_t *el = lv_label_create(end_btn);
            lv_label_set_text(el, "结束本轮");
            lv_obj_set_style_text_font(el, UI_FONT_CN_BODY, 0);
            lv_obj_set_style_text_color(el, lv_color_hex(COL_PAUSE_BTN_FG), 0);
            lv_obj_center(el);

            /* Bottom Edge-Hugging Resume Button: "▶ 继续" (4x4 AA Bezier mask) */
            uint32_t rbg = s_resting ? COL_REST_BTN     : COL_FOCUS_BTN;
            uint32_t rpr = s_resting ? COL_REST_BTN_PR  : COL_FOCUS_BTN_PR;
            uint32_t rfg = s_resting ? COL_REST_ON_BTN  : COL_FOCUS_ON_BTN;
            lv_obj_t *res_btn = make_mask_btn(s_root, &focus_mask_bot_dsc,
                                              BOT_MASK_X, BOT_MASK_Y,
                                              rbg, rpr, on_pause_resume_clicked, NULL);
            add_play_text_row(res_btn, "继续", 34, rfg);
        } else {
            /* Stage Done State:
             * - Outer bezel pulsing halo + beat-synced radar ripple wave
             * - Tap-to-silence organic breathing card (✓ + title + hint/subtitle)
             * - Symmetrical split-arc edge-hugging wedges: Left "结束" | Right "▶ 休息/专注" */
            bool next_is_rest = !s_resting;
            uint32_t blob_col = s_resting ? COL_REST_CONT   : COL_FOCUS_CONT;
            uint32_t chk_col  = s_resting ? COL_REST_BTN    : COL_FOCUS_BTN;
            uint32_t ttl_col  = s_resting ? COL_REST_NUM    : COL_FOCUS_NUM;
            uint32_t sub_col  = s_resting ? COL_REST_TITLE  : COL_FOCUS_DONE_SUB;
            uint32_t nbtn_bg  = next_is_rest ? COL_REST_BTN     : COL_FOCUS_BTN;
            uint32_t nbtn_pr  = next_is_rest ? COL_REST_BTN_PR  : COL_FOCUS_BTN_PR;
            uint32_t nbtn_fg  = next_is_rest ? COL_REST_ON_BTN  : COL_FOCUS_ON_BTN;

            /* 1. Outer circular bezel halo ring */
            s_done_ring = lv_obj_create(s_root);
            lv_obj_set_size(s_done_ring, 454, 454);
            lv_obj_set_pos(s_done_ring, 6, 6);
            lv_obj_set_style_radius(s_done_ring, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_opa(s_done_ring, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_color(s_done_ring, lv_color_hex(chk_col), 0);
            lv_obj_set_style_border_width(s_done_ring, s_alarm_active ? 10 : 4, 0);
            lv_obj_set_style_border_opa(s_done_ring, s_alarm_active ? LV_OPA_COVER : LV_OPA_30, 0);
            lv_obj_set_style_shadow_width(s_done_ring, 0, 0);
            lv_obj_clear_flag(s_done_ring, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

            /* 2. Beat-synced expanding radar ripple ring */
            s_done_ripple = lv_obj_create(s_root);
            lv_obj_set_size(s_done_ripple, 264, 264);
            lv_obj_set_pos(s_done_ripple, 233 - 132, 233 - 132);
            lv_obj_set_style_radius(s_done_ripple, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_opa(s_done_ripple, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_color(s_done_ripple, lv_color_hex(chk_col), 0);
            lv_obj_set_style_border_width(s_done_ripple, 5, 0);
            lv_obj_set_style_border_opa(s_done_ripple, LV_OPA_TRANSP, 0);
            lv_obj_set_style_shadow_width(s_done_ripple, 0, 0);
            lv_obj_clear_flag(s_done_ripple, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
            if (!s_alarm_active) {
                lv_obj_add_flag(s_done_ripple, LV_OBJ_FLAG_HIDDEN);
            }

            /* 3. Center organic breathing card (tap to silence alarm immediately) */
            s_blob = lv_obj_create(s_root);
            lv_obj_set_size(s_blob, 264, 238);
            lv_obj_set_pos(s_blob, 101, 56);
            lv_obj_set_style_radius(s_blob, 120, 0);
            lv_obj_set_style_bg_color(s_blob, lv_color_hex(blob_col), 0);
            lv_obj_set_style_bg_color(s_blob, lv_color_hex(COL_FOCUS_CONT_PR), LV_STATE_PRESSED);
            lv_obj_set_style_bg_opa(s_blob, LV_OPA_COVER, 0);
            lv_obj_set_style_border_color(s_blob, lv_color_hex(chk_col), 0);
            lv_obj_set_style_border_width(s_blob, 2, 0);
            lv_obj_set_style_border_opa(s_blob, s_alarm_active ? LV_OPA_50 : LV_OPA_20, 0);
            lv_obj_set_style_shadow_width(s_blob, 0, 0);
            lv_obj_set_style_pad_all(s_blob, 0, 0);
            lv_obj_add_flag(s_blob, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_EVENT_BUBBLE);
            lv_obj_clear_flag(s_blob, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_event_cb(s_blob, on_done_card_clicked, LV_EVENT_CLICKED, NULL);

            lv_anim_t ab;
            lv_anim_init(&ab);
            lv_anim_set_var(&ab, s_blob);
            lv_anim_set_exec_cb(&ab, anim_r_cb);
            lv_anim_set_values(&ab, 120, 82);
            lv_anim_set_time(&ab, 2000);
            lv_anim_set_playback_time(&ab, 2000);
            lv_anim_set_repeat_count(&ab, LV_ANIM_REPEAT_INFINITE);
            lv_anim_set_path_cb(&ab, lv_anim_path_ease_in_out);
            lv_anim_start(&ab);

            lv_obj_t *chk = lv_label_create(s_blob);
            lv_label_set_text(chk, LV_SYMBOL_OK);
            lv_obj_set_style_text_font(chk, UI_FONT_TIME, 0);
            lv_obj_set_style_text_color(chk, lv_color_hex(chk_col), 0);
            lv_obj_align(chk, LV_ALIGN_TOP_MID, 0, 32);
            lv_obj_clear_flag(chk, LV_OBJ_FLAG_CLICKABLE);

            make_text(s_blob, s_resting ? "休息完成" : "专注完成",
                      12, 102, 240, UI_FONT_CN_TITLE, lv_color_hex(ttl_col));
            s_done_sub_lbl = make_text(
                s_blob,
                s_alarm_active ? "轻点或翻转停止提醒"
                               : (s_resting ? "准备好了，继续专注" : "做得不错，休息一下"),
                12, 152, 240, UI_FONT_CN_CAPTION,
                lv_color_hex(s_alarm_active ? chk_col : sub_col));

            /* 4. Bottom symmetrical split-arc edge-hugging wedges: Left "结束" | Right "▶ 休息/专注" */
            lv_obj_t *end_wedge = make_mask_btn(s_root, &focus_mask_run_l_dsc,
                                                RUN_L_MASK_X, RUN_L_MASK_Y,
                                                COL_FOCUS_STOP_BG, COL_PAUSE_BTN_PR,
                                                on_stop_clicked, NULL);
            lv_obj_t *elbl = lv_label_create(end_wedge);
            lv_label_set_text(elbl, "结束");
            lv_obj_set_style_text_font(elbl, UI_FONT_CN_BODY, 0);
            lv_obj_set_style_text_color(elbl, lv_color_hex(COL_FOCUS_STOP_FG), 0);
            lv_obj_align(elbl, LV_ALIGN_CENTER, 12, -4);
            lv_obj_clear_flag(elbl, LV_OBJ_FLAG_CLICKABLE);

            lv_obj_t *next_wedge = make_mask_btn(s_root, &focus_mask_run_r_dsc,
                                                 RUN_R_MASK_X, RUN_R_MASK_Y,
                                                 nbtn_bg, nbtn_pr,
                                                 on_pause_resume_clicked, NULL);
            lv_obj_t *nrow = lv_obj_create(next_wedge);
            lv_obj_set_size(nrow, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
            lv_obj_set_style_bg_opa(nrow, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(nrow, 0, 0);
            lv_obj_set_style_pad_all(nrow, 0, 0);
            lv_obj_set_style_pad_column(nrow, 6, 0);
            lv_obj_set_flex_flow(nrow, LV_FLEX_FLOW_ROW);
            lv_obj_set_flex_align(nrow, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
            lv_obj_clear_flag(nrow, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

            lv_obj_t *nico = lv_label_create(nrow);
            lv_label_set_text(nico, LV_SYMBOL_PLAY);
            lv_obj_set_style_text_font(nico, UI_FONT_AUX, 0);
            lv_obj_set_style_text_color(nico, lv_color_hex(nbtn_fg), 0);

            lv_obj_t *nlbl = lv_label_create(nrow);
            lv_label_set_text(nlbl, next_is_rest ? "休息" : "专注");
            lv_obj_set_style_text_font(nlbl, UI_FONT_CN_BODY, 0);
            lv_obj_set_style_text_color(nlbl, lv_color_hex(nbtn_fg), 0);
            lv_obj_align(nrow, LV_ALIGN_CENTER, -10, -4);

            if (s_alarm_active) {
                trigger_done_visual_pulse();
            }
        }

        app_ui_focus_tick();
    }
}

void app_ui_focus_build(lv_obj_t *parent)
{
    s_root = parent;
    if (!s_running && !s_done && s_view == FVIEW_PICKER) {
        s_view = FVIEW_HOME;
    }
    build_view();
}

void app_ui_focus_cleanup(void)
{
    if (s_root && s_done && s_alarm_active) {
        /* Swiping away from the displayed Done screen intentionally dismisses the ringing alarm */
        focus_alarm_stop(true);
    }
    clear_widget_refs();
    s_root = NULL;
}

bool app_ui_focus_is_running(void)
{
    return s_running;
}

bool app_ui_focus_is_alarming(void)
{
    return s_alarm_active;
}

void app_ui_focus_silence_alarm(void)
{
    focus_alarm_stop(true);
}

bool app_ui_focus_consume_just_finished(void)
{
    if (!s_just_finished) return false;
    s_just_finished = false;
    return true;
}

void app_ui_focus_start_minutes(int minutes)
{
    minutes = clampi(minutes, s_wheels[0].lo, s_wheels[0].hi);
    s_wheels[0].val = minutes;
    s_wheels[0].pos = (float)minutes;
    s_wheels[0].ticked_val = minutes;
    s_round = 1;
    start_phase(false);
}

void app_ui_focus_start_rest(int minutes)
{
    if (minutes > 0) {
        minutes = clampi(minutes, s_wheels[1].lo, s_wheels[1].hi);
        s_wheels[1].val = minutes;
        s_wheels[1].pos = (float)minutes;
        s_wheels[1].ticked_val = minutes;
    }
    start_phase(true);
}

void app_ui_focus_pause(void)
{
    if (!s_running || s_view != FVIEW_RUNNING) return;
    if (!pause_before_deadline()) return;
    bsp_haptic_play_async(HAP_SELECTION);
    if (s_root) build_view();
}

void app_ui_focus_resume(void)
{
    if (s_view == FVIEW_RUNNING && !s_running && !s_done && s_remain > 0) {
        s_deadline_us = esp_timer_get_time() + s_paused_left_us;
        s_running = true;
        bsp_haptic_play_async(HAP_CONFIRM);
        if (s_root) build_view();
    }
}

void app_ui_focus_stop(void)
{
    focus_alarm_stop(true);
    s_just_finished = false;
    s_running = false;
    s_done = false;
    s_resting = false;
    s_view = FVIEW_HOME;
    s_remain = s_wheels[0].val * 60;
    s_total = s_remain;
    s_paused_left_us = (int64_t)s_remain * 1000000LL;
    if (s_root) build_view();
}

void app_ui_focus_toggle_from_flip(void)
{
    if (s_alarm_active) {
        /* First face-down flip immediately silences the alarm without auto-starting next phase */
        focus_alarm_stop(true);
        bsp_haptic_play_async(HAP_CONFIRM);
        return;
    }
    if (s_view != FVIEW_RUNNING) {
        s_round = 1;
        start_phase(false);
        return;
    }
    if (s_done) {
        start_phase(!s_resting);
        return;
    }
    if (s_running) {
        if (!pause_before_deadline()) return;
    } else {
        s_deadline_us = esp_timer_get_time() + s_paused_left_us;
        s_running = true;
    }
    bsp_haptic_play_async(HAP_IMPACT);
    if (s_root) build_view();
}

void app_ui_focus_tick(void)
{
    int64_t left_us = s_paused_left_us;
    if (s_running) {
        left_us = s_deadline_us - esp_timer_get_time();
        if (left_us < 0) left_us = 0;
        s_remain = (int)((left_us + 999999LL) / 1000000LL);
        if (s_remain == 0) {
            portENTER_CRITICAL(&s_focus_lock);
            s_running = false;
            s_done = true;
            s_paused_left_us = 0;
            s_just_finished = true;
            portEXIT_CRITICAL(&s_focus_lock);
            focus_alarm_start();
        }
    }
    if (!s_root || s_view != FVIEW_RUNNING) return;

    /* Rebuild runtime view cleanly if state transitioned (e.g., Running -> Done) */
    if (current_run_state() != s_built_rstate) {
        build_view();
        return;
    }

    if (s_time_lbl) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%02d:%02d", s_remain / 60, s_remain % 60);
        if (strcmp(lv_label_get_text(s_time_lbl), buf) != 0) {
            lv_label_set_text(s_time_lbl, buf);
        }
    }

    if (s_arc) {
        int64_t total_us = (int64_t)s_total * 1000000LL;
        int arc_v = (total_us > 0) ? (int)((left_us * 1000LL) / total_us) : 0;
        if (arc_v < 0) arc_v = 0;
        if (arc_v > 1000) arc_v = 1000;
        if (lv_arc_get_value(s_arc) != arc_v) {
            lv_arc_set_value(s_arc, arc_v);
        }
    }
}

bool app_ui_focus_get_live(int *out_remain_sec, bool *out_resting, bool *out_paused)
{
    portENTER_CRITICAL(&s_focus_lock);
    bool running = s_running;
    bool active = running || (s_view == FVIEW_RUNNING && !s_done && s_remain > 0);
    int rem = s_remain;
    bool resting = s_resting;
    portEXIT_CRITICAL(&s_focus_lock);
    if (!active) return false;
    if (out_remain_sec) *out_remain_sec = rem;
    if (out_resting) *out_resting = resting;
    if (out_paused) *out_paused = !running;
    return true;
}

bool app_ui_focus_get_progress(int *out_remain_sec, int *out_total_sec,
                               int *out_permille, bool *out_resting, bool *out_paused)
{
    bool active = s_running || (s_view == FVIEW_RUNNING && !s_done && s_remain > 0);
    if (!active) return false;
    int64_t left_us = s_paused_left_us;
    if (s_running) {
        left_us = s_deadline_us - esp_timer_get_time();
        if (left_us < 0) left_us = 0;
    }
    int rem = (int)((left_us + 999999LL) / 1000000LL);
    int64_t total_us = (int64_t)s_total * 1000000LL;
    int pm = (total_us > 0) ? (int)((left_us * 1000LL) / total_us) : 0;
    if (pm < 0) pm = 0;
    if (pm > 1000) pm = 1000;
    if (out_remain_sec) *out_remain_sec = rem;
    if (out_total_sec) *out_total_sec = s_total;
    if (out_permille) *out_permille = pm;
    if (out_resting) *out_resting = s_resting;
    if (out_paused) *out_paused = !s_running;
    return true;
}
