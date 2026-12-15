/*
 * TactOrb Wallet — Vertical Card Stack with Direct Swipe-to-Activate.
 *
 * Interaction & Power Design:
 * - Spatial consistency: cards are stacked vertically (rear peeking above
 *   front), so VERTICAL swipe (up / down) flips cards and HORIZONTAL swipe
 *   (left / right) slides Wallet back out to HOME with 1:1 follow-finger drag.
 * - Zero two-step friction:
 *   - Passive CUID Card 1 / Card 2 auto-activate immediately (~5 ms RF switch,
 *     zero extra power) as soon as they land in the front slot.
 *   - Active PN7160 Card Emulation ("碰一碰分享") auto-activates after a
 *     250 ms settle debounce (so fast swiping past it never wakes PN7160),
 *     or immediately on tap.
 * - Guaranteed RF/power cleanup: leaving Card 3 or closing Wallet (by swipe,
 *   header tap, completion, BOOT button, or idle timeout) ALWAYS powers down
 *   PN7160 (VEN=0) and restores the last-used passive access card.
 */

#include "app_ui.h"
#include "app_ui_pages.h"
#include "app_ui_theme.h"
#include "bsp_audio.h"
#include "bsp_haptic.h"
#include "bsp_nfc.h"

#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "lvgl.h"

static const char *TAG = "app_ui_wallet";

#define CARD_COUNT          3
#define CARD_RADIUS         32
#define TAP_TOL_PX          20
#define AXIS_LOCK_PX        16
#define SWIPE_V_THRESH_PX   50
#define SWIPE_H_EXIT_PX     76
#define CE_AUTO_ARM_MS      250
#define SWITCH_TIMEOUT_MS   3000

typedef enum {
    WST_LIVE = 0,
    WST_DONE,
} wallet_stage_t;

typedef struct {
    const char *title;
    const char *sub;
    const char *ready_prompt;
    const char *ready_header;
    uint32_t bg_top[CARD_COUNT];  /* front / mid / rear pastel tones */
    uint32_t bg_bot[CARD_COUNT];
    uint32_t ink_primary;         /* deep high-contrast M3 "on-container" ink */
    uint32_t ink_secondary;       /* softer secondary ink on pastel card */
    uint32_t orb_left;            /* minimalist overlapping orb mark (left) */
    uint32_t orb_right;           /* minimalist overlapping orb mark (right) */
    uint32_t accent_hex;          /* vertical indicator & pulse accent */
    bsp_nfc_mode_t mode;
} card_def_t;

static const card_def_t s_defs[CARD_COUNT] = {
    {
        /* Card 1: TactOrb Soft Sage Pastel */
        .title        = "门禁卡 1",
        .sub          = "0001",
        .ready_prompt = "已生效 · 请靠近读卡器",
        .ready_header = "使用中",
        .bg_top = { 0xDCEBC2, 0x8FA373, 0x515E40 },
        .bg_bot = { 0xC2D99E, 0x7A8C61, 0x434E35 },
        .ink_primary   = 0x223017,
        .ink_secondary = 0x485E36,
        .orb_left      = 0xB2CC8A,
        .orb_right     = 0xEEF6DE,
        .accent_hex    = 0xD4E5B6,
        .mode = BSP_NFC_MODE_CARD1,
    },
    {
        /* Card 2: TactOrb Soft Sky Pastel */
        .title        = "门禁卡 2",
        .sub          = "0002",
        .ready_prompt = "已生效 · 请靠近读卡器",
        .ready_header = "使用中",
        .bg_top = { 0xC6E3FA, 0x7B9EB8, 0x455A6B },
        .bg_bot = { 0xA4CFF0, 0x6788A1, 0x384A59 },
        .ink_primary   = 0x182C3D,
        .ink_secondary = 0x3A5870,
        .orb_left      = 0x8EBEE6,
        .orb_right     = 0xE3F2FD,
        .accent_hex    = 0xB8DBF5,
        .mode = BSP_NFC_MODE_CARD2,
    },
    {
        /* Card 3: TactOrb Soft Lavender Pastel */
        .title        = "碰一碰分享",
        .sub          = "NDEF",
        .ready_prompt = "已就绪 · 请贴近手机",
        .ready_header = "碰一碰就绪",
        .bg_top = { 0xD3C6F8, 0x887BA8, 0x4D4563 },
        .bg_bot = { 0xB8A4EE, 0x726691, 0x3F3852 },
        .ink_primary   = 0x281F42,
        .ink_secondary = 0x52447A,
        .orb_left      = 0xA48DE6,
        .orb_right     = 0xECE6FC,
        .accent_hex    = 0xC8B9F4,
        .mode = BSP_NFC_MODE_CE,
    },
};

/* Circular-inscribed vertical stack geometry (466x466, R=233) */
static const int16_t s_slot_w[CARD_COUNT] = { 348, 312, 276 };
static const int16_t s_slot_h[CARD_COUNT] = { 212, 190, 168 };
static const int16_t s_slot_x[CARD_COUNT] = {  59,  77,  95 };
static const int16_t s_slot_y[CARD_COUNT] = { 144, 118,  94 };

static lv_obj_t *s_root = NULL;
static lv_obj_t *s_title_lbl = NULL;
static lv_obj_t *s_pulse_ring = NULL;
static lv_obj_t *s_pulse_core = NULL;
static lv_obj_t *s_status_lbl = NULL;
static lv_obj_t *s_hint_lbl = NULL;
static lv_obj_t *s_sub_hint_lbl = NULL;
static lv_obj_t *s_cards[CARD_COUNT] = { NULL, NULL, NULL };
static lv_obj_t *s_card_badges[CARD_COUNT] = { NULL, NULL, NULL };
static lv_obj_t *s_dots[CARD_COUNT] = { NULL, NULL, NULL };
static lv_obj_t *s_done_badge = NULL;

static int s_sel = 0;
static wallet_stage_t s_stage = WST_LIVE;
static bool s_switching = false;
static bool s_card_ready = false;
static bool s_ce_requested = false;
static uint32_t s_pending_seq = 0;
static uint32_t s_sw_start_ms = 0;
static uint32_t s_ce_arm_ms = 0;
static uint32_t s_last_ce_reads = 0;
static uint32_t s_done_close_ms = 0;

static bool s_drag = false;
static int16_t s_drag_sx = 0, s_drag_sy = 0;
static int8_t s_drag_axis = 0; /* 0=tap/undecided, 1=horiz exit, 2=vert card flip */
static bool s_drag_detent_fired = false;

/* ---- Native integer property anim wrappers (60FPS, zero layer alloc) ---- */

static void anim_x_cb(void *var, int32_t v)      { lv_obj_set_x((lv_obj_t *)var, (lv_coord_t)v); }
static void anim_y_cb(void *var, int32_t v)      { lv_obj_set_y((lv_obj_t *)var, (lv_coord_t)v); }
static void anim_ring_opa_cb(void *var, int32_t v)
{
    lv_obj_set_style_border_opa((lv_obj_t *)var, (lv_opa_t)v, 0);
}

static void start_anim(lv_obj_t *obj, lv_anim_exec_xcb_t cb,
                       int32_t from, int32_t to, uint32_t ms, uint32_t delay,
                       lv_anim_path_cb_t path)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, obj);
    lv_anim_set_exec_cb(&a, cb);
    lv_anim_set_values(&a, from, to);
    lv_anim_set_time(&a, ms);
    lv_anim_set_delay(&a, delay);
    lv_anim_set_path_cb(&a, path ? path : lv_anim_path_ease_out);
    lv_anim_start(&a);
}

/* Vertical right-edge pill indicator reinforcing vertical swipe affordance */
static void update_dots(bool visible)
{
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    const int total_h = 24 + 8 + 6 + 8 + 6;
    int y = (466 - total_h) / 2;
    for (int i = 0; i < CARD_COUNT; i++) {
        if (!s_dots[i]) continue;
        if (!visible) {
            lv_obj_add_flag(s_dots[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_clear_flag(s_dots[i], LV_OBJ_FLAG_HIDDEN);
        bool active = (i == s_sel);
        int h = active ? 24 : 6;
        lv_obj_set_size(s_dots[i], 6, h);
        lv_obj_set_pos(s_dots[i], 426, y);
        lv_obj_set_style_bg_color(s_dots[i],
            active ? lv_color_hex(s_defs[s_sel].accent_hex) : th->surface, 0);
        y += h + 8;
    }
}

static void nfc_pulse_start(uint32_t color_hex, bool pulsing)
{
    if (!s_pulse_ring || !s_pulse_core) return;
    lv_anim_del(s_pulse_ring, anim_ring_opa_cb);
    lv_obj_clear_flag(s_pulse_ring, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_pulse_core, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_border_color(s_pulse_ring, lv_color_hex(color_hex), 0);
    lv_obj_set_style_bg_color(s_pulse_core, lv_color_hex(color_hex), 0);

    if (pulsing) {
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, s_pulse_ring);
        lv_anim_set_exec_cb(&a, anim_ring_opa_cb);
        lv_anim_set_values(&a, 45, 240);
        lv_anim_set_time(&a, 850);
        lv_anim_set_playback_time(&a, 850);
        lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
        lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
        lv_anim_start(&a);
    } else {
        lv_obj_set_style_border_opa(s_pulse_ring, 90, 0);
    }
}

static void nfc_pulse_stop(void)
{
    if (s_pulse_ring) {
        lv_anim_del(s_pulse_ring, anim_ring_opa_cb);
        lv_obj_add_flag(s_pulse_ring, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_pulse_core) {
        lv_obj_add_flag(s_pulse_core, LV_OBJ_FLAG_HIDDEN);
    }
}

static void update_card_badges(void)
{
    bsp_nfc_status_t st = {0};
    bsp_nfc_get_status(&st);
    for (int i = 0; i < CARD_COUNT; i++) {
        if (!s_card_badges[i]) continue;
        bool hw_active = false;
        if (s_defs[i].mode == BSP_NFC_MODE_CE) {
            hw_active = (st.mode == BSP_NFC_MODE_CE &&
                         (st.state == BSP_NFC_STATE_SCANNING ||
                          st.state == BSP_NFC_STATE_CARD_FOUND));
        } else {
            hw_active = (st.mode == s_defs[i].mode &&
                         st.state == BSP_NFC_STATE_PASSIVE);
        }
        if (hw_active) {
            lv_label_set_text(s_card_badges[i], "使用中");
        } else if (i == s_sel && (s_switching || s_ce_arm_ms != 0)) {
            lv_label_set_text(s_card_badges[i], "启动中");
        } else {
            lv_label_set_text(s_card_badges[i], "TactOrb");
        }
    }
}

static void set_live_status(const char *header_txt, const char *hint_txt,
                            uint32_t accent_hex, bool show_pulse, bool animate_pulse,
                            bool is_error)
{
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    if (s_title_lbl) lv_obj_add_flag(s_title_lbl, LV_OBJ_FLAG_HIDDEN);
    if (s_status_lbl) {
        lv_obj_clear_flag(s_status_lbl, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_status_lbl, header_txt);
        lv_obj_set_style_text_color(s_status_lbl,
            is_error ? th->error : lv_color_hex(accent_hex), 0);
    }
    if (s_hint_lbl) {
        lv_label_set_text(s_hint_lbl, hint_txt);
        lv_obj_set_style_text_color(s_hint_lbl, is_error ? th->error : th->label, 0);
    }
    if (s_sub_hint_lbl) {
        lv_obj_clear_flag(s_sub_hint_lbl, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_sub_hint_lbl, "上下滑动切卡 · 横滑返回");
    }
    if (show_pulse) {
        nfc_pulse_start(accent_hex, animate_pulse);
    } else {
        nfc_pulse_stop();
    }
    update_card_badges();
}

static void apply_slot_style(int idx, int slot)
{
    lv_obj_t *c = s_cards[idx];
    if (!c) return;
    const card_def_t *def = &s_defs[idx];
    lv_obj_set_style_bg_color(c, lv_color_hex(def->bg_top[slot]), 0);
    lv_obj_set_style_bg_grad_color(c, lv_color_hex(def->bg_bot[slot]), 0);
}

static void layout_stack(bool animate, bool stagger_entrance)
{
    for (int slot = CARD_COUNT - 1; slot >= 0; slot--) {
        int idx = (s_sel + slot) % CARD_COUNT;
        lv_obj_t *c = s_cards[idx];
        if (!c) continue;
        lv_obj_clear_flag(c, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(c);
        lv_anim_del(c, NULL);
        apply_slot_style(idx, slot);

        if (stagger_entrance) {
            uint32_t delay = (uint32_t)(CARD_COUNT - 1 - slot) * 28;
            lv_obj_set_size(c, s_slot_w[slot], s_slot_h[slot]);
            lv_obj_set_pos(c, s_slot_x[slot], 466);
            start_anim(c, anim_y_cb, 466, s_slot_y[slot], 240, delay, lv_anim_path_overshoot);
        } else if (animate) {
            lv_obj_set_size(c, s_slot_w[slot], s_slot_h[slot]);
            start_anim(c, anim_x_cb, lv_obj_get_x(c), s_slot_x[slot], 200, 0, lv_anim_path_overshoot);
            start_anim(c, anim_y_cb, lv_obj_get_y(c), s_slot_y[slot], 200, 0, lv_anim_path_overshoot);
        } else {
            lv_obj_set_size(c, s_slot_w[slot], s_slot_h[slot]);
            lv_obj_set_pos(c, s_slot_x[slot], s_slot_y[slot]);
        }
    }
    if (s_done_badge) lv_obj_move_foreground(s_done_badge);
    update_dots(true);
    update_card_badges();
}

static void start_nfc_switch_now(const card_def_t *def)
{
    bsp_nfc_status_t st = {0};
    bsp_nfc_get_status(&st);
    s_last_ce_reads = st.ce_read_count;

    bool already_live = false;
    if (def->mode == BSP_NFC_MODE_CE) {
        already_live = (st.mode == BSP_NFC_MODE_CE &&
                        st.done_seq == st.req_seq &&
                        (st.state == BSP_NFC_STATE_SCANNING ||
                         st.state == BSP_NFC_STATE_CARD_FOUND));
    } else {
        already_live = (st.mode == def->mode &&
                        st.done_seq == st.req_seq &&
                        st.state == BSP_NFC_STATE_PASSIVE);
    }

    if (already_live) {
        s_switching = false;
        s_card_ready = true;
        s_ce_requested = (def->mode == BSP_NFC_MODE_CE);
        set_live_status(def->ready_header, def->ready_prompt,
                        def->accent_hex, true, true, false);
        return;
    }

    esp_err_t err = bsp_nfc_set_mode(def->mode);
    if (err != ESP_OK) {
        s_switching = false;
        s_card_ready = false;
        set_live_status("切换失败", "切换失败 · 点击重试",
                        def->accent_hex, false, false, true);
        bsp_haptic_play_async(HAP_ERROR);
        return;
    }

    bsp_nfc_get_status(&st);
    s_pending_seq = st.req_seq;
    s_switching = true;
    s_card_ready = false;
    s_sw_start_ms = lv_tick_get();
    s_ce_requested = (def->mode == BSP_NFC_MODE_CE);

    set_live_status(def->mode == BSP_NFC_MODE_CE ? "开启中…" : "切换中…",
                    def->mode == BSP_NFC_MODE_CE ? "正在开启碰一碰…" : "正在切换卡片…",
                    def->accent_hex, true, false, false);
    ESP_LOGI(TAG, "WALLET auto-activate: card=%d mode=%d seq=%lu",
             s_sel, (int)def->mode, (unsigned long)s_pending_seq);
}

static void activate_selected(bool immediate)
{
    s_stage = WST_LIVE;
    s_ce_arm_ms = 0;
    const card_def_t *def = &s_defs[s_sel];

    if (def->mode == BSP_NFC_MODE_CE && !immediate) {
        /* Brief 250 ms settle debounce so fast swiping past Card 3 never wakes PN7160 */
        bsp_nfc_status_t st = {0};
        bsp_nfc_get_status(&st);
        if (st.mode == BSP_NFC_MODE_CE &&
            (st.state == BSP_NFC_STATE_SCANNING || st.state == BSP_NFC_STATE_CARD_FOUND)) {
            start_nfc_switch_now(def);
            return;
        }
        s_switching = false;
        s_card_ready = false;
        s_ce_arm_ms = lv_tick_get() + CE_AUTO_ARM_MS;
        if (s_ce_arm_ms == 0) s_ce_arm_ms = 1;
        set_live_status("准备开启", "即将开启碰一碰…",
                        def->accent_hex, true, false, false);
        return;
    }

    start_nfc_switch_now(def);
}

static void enter_done_stage(void)
{
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    if (s_drag && s_drag_axis == 1) {
        /* Snap horizontal back-drag cleanly back to x=0 before locking into WST_DONE */
        s_drag = false;
        s_drag_axis = 0;
        app_ui_finish_drag_page_x(1, false);
    } else {
        s_drag = false;
        s_drag_axis = 0;
    }
    s_stage = WST_DONE;
    s_switching = false;
    s_ce_arm_ms = 0;
    s_done_close_ms = lv_tick_get() + 1100;
    nfc_pulse_stop();
    bsp_haptic_play_async(HAP_SUCCESS);
    bsp_audio_play_success_async();

    if (s_status_lbl) lv_obj_add_flag(s_status_lbl, LV_OBJ_FLAG_HIDDEN);
    if (s_title_lbl) {
        lv_obj_clear_flag(s_title_lbl, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_title_lbl, "已完成");
        lv_obj_set_style_text_color(s_title_lbl, th->green, 0);
    }
    if (s_hint_lbl) {
        lv_label_set_text(s_hint_lbl, "凭据已发送");
        lv_obj_set_style_text_color(s_hint_lbl, th->label, 0);
    }
    if (s_sub_hint_lbl) lv_obj_add_flag(s_sub_hint_lbl, LV_OBJ_FLAG_HIDDEN);
    update_dots(false);

    for (int i = 0; i < CARD_COUNT; i++) {
        if (s_cards[i]) lv_obj_add_flag(s_cards[i], LV_OBJ_FLAG_HIDDEN);
    }

    if (s_done_badge) {
        lv_obj_clear_flag(s_done_badge, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_done_badge);
        lv_obj_set_pos(s_done_badge, 179, 248);
        start_anim(s_done_badge, anim_y_cb, 248, 179, 280, 0, lv_anim_path_overshoot);
    }
}

static void card_touch_cb(lv_event_t *e)
{
    if (s_stage == WST_DONE) return;
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_get_act();
    if (!indev) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);

    if (code == LV_EVENT_PRESSED) {
        app_ui_notify_activity();
        s_drag = true;
        s_drag_axis = 0;
        s_drag_detent_fired = false;
        s_drag_sx = p.x;
        s_drag_sy = p.y;
    } else if (code == LV_EVENT_PRESSING) {
        if (!s_drag) return;
        app_ui_notify_activity();
        int dx = p.x - s_drag_sx;
        int dy = p.y - s_drag_sy;
        int adx = dx < 0 ? -dx : dx;
        int ady = dy < 0 ? -dy : dy;

        if (s_drag_axis == 0 && (adx > AXIS_LOCK_PX || ady > AXIS_LOCK_PX)) {
            /* Vertical stack -> vertical axis flips cards; horizontal axis exits Wallet */
            s_drag_axis = (ady >= adx) ? 2 : 1;
        }

        if (s_drag_axis == 2 && s_cards[s_sel]) {
            lv_obj_t *c = s_cards[s_sel];
            lv_anim_del(c, anim_x_cb);
            lv_anim_del(c, anim_y_cb);
            int clamped = dy;
            if (clamped > 115) clamped = 115;
            if (clamped < -115) clamped = -115;
            int abs_c = clamped < 0 ? -clamped : clamped;
            lv_obj_set_pos(c, s_slot_x[0], (lv_coord_t)(s_slot_y[0] + clamped));

            /* Subtle live anticipation on the next card peeking above */
            int mid_idx = (s_sel + 1) % CARD_COUNT;
            if (s_cards[mid_idx]) {
                lv_anim_del(s_cards[mid_idx], anim_y_cb);
                int peek = (clamped < 0) ? ((abs_c * 14) / 115) : -((abs_c * 6) / 115);
                lv_obj_set_y(s_cards[mid_idx], (lv_coord_t)(s_slot_y[1] + peek));
            }
            if (!s_drag_detent_fired && abs_c >= SWIPE_V_THRESH_PX) {
                s_drag_detent_fired = true;
                bsp_haptic_play_async(HAP_SELECTION);
                bsp_audio_play_tick_async();
            } else if (s_drag_detent_fired && abs_c < SWIPE_V_THRESH_PX - 14) {
                s_drag_detent_fired = false;
            }
        } else if (s_drag_axis == 1) {
            app_ui_drag_page_x((int16_t)dx);
            if (!s_drag_detent_fired && adx >= SWIPE_H_EXIT_PX) {
                s_drag_detent_fired = true;
                bsp_haptic_play_async(HAP_SELECTION);
                bsp_audio_play_tick_async();
            } else if (s_drag_detent_fired && adx < SWIPE_H_EXIT_PX - 16) {
                s_drag_detent_fired = false;
            }
        }
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        if (!s_drag) return;
        s_drag = false;
        app_ui_notify_activity();
        int dx = p.x - s_drag_sx;
        int dy = p.y - s_drag_sy;
        int adx = dx < 0 ? -dx : dx;
        int ady = dy < 0 ? -dy : dy;

        if (s_drag_axis == 1) {
            bool commit = (code == LV_EVENT_RELEASED) &&
                          (adx >= SWIPE_H_EXIT_PX) && (adx * 10 > ady * 12);
            int8_t dir = (dx >= 0) ? 1 : -1;
            app_ui_finish_drag_page_x(dir, commit);
            return;
        }

        if (s_drag_axis == 2) {
            if (code == LV_EVENT_RELEASED && ady >= SWIPE_V_THRESH_PX) {
                /* Swipe UP advances to the card peeking behind; swipe DOWN pulls previous */
                s_sel = (s_sel + (dy < 0 ? 1 : CARD_COUNT - 1)) % CARD_COUNT;
                if (!s_drag_detent_fired) {
                    bsp_haptic_play_async(HAP_SELECTION);
                    bsp_audio_play_tick_async();
                }
                layout_stack(true, false);
                activate_selected(false);
            } else {
                layout_stack(true, false);
            }
            return;
        }

        /* Clean tap (within generous TAP_TOL_PX tolerance) */
        if (code == LV_EVENT_RELEASED && adx <= TAP_TOL_PX && ady <= TAP_TOL_PX) {
            if (p.y < 76) {
                app_ui_nav_back();
                return;
            }
            if (s_ce_arm_ms != 0 || (!s_card_ready && !s_switching)) {
                activate_selected(true);
            } else {
                bsp_haptic_play_async(HAP_TAP);
            }
        }
    }
}

static lv_obj_t *create_card(lv_obj_t *parent, int idx)
{
    const card_def_t *def = &s_defs[idx];
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_set_size(c, s_slot_w[0], s_slot_h[0]);
    lv_obj_set_pos(c, s_slot_x[0], 466);
    lv_obj_set_style_radius(c, CARD_RADIUS, 0);
    lv_obj_set_style_bg_color(c, lv_color_hex(def->bg_top[0]), 0);
    lv_obj_set_style_bg_grad_color(c, lv_color_hex(def->bg_bot[0]), 0);
    lv_obj_set_style_bg_grad_dir(c, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(c, 0, 0);
    lv_obj_set_style_shadow_width(c, 0, 0);
    lv_obj_set_style_pad_all(c, 0, 0);
    lv_obj_clear_flag(c, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    /* Top-left bold card name in deep M3 on-container ink */
    lv_obj_t *t = lv_label_create(c);
    lv_label_set_text(t, def->title);
    lv_obj_align(t, LV_ALIGN_TOP_LEFT, 26, 24);
    lv_obj_set_style_text_font(t, UI_FONT_CN_TITLE, 0);
    lv_obj_set_style_text_color(t, lv_color_hex(def->ink_primary), 0);

    /* Top-right minimalist overlapping-orb brand emblem */
    lv_obj_t *o1 = lv_obj_create(c);
    lv_obj_set_size(o1, 28, 28);
    lv_obj_align(o1, LV_ALIGN_TOP_RIGHT, -40, 26);
    lv_obj_set_style_radius(o1, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(o1, lv_color_hex(def->orb_left), 0);
    lv_obj_set_style_bg_opa(o1, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(o1, 0, 0);
    lv_obj_clear_flag(o1, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *o2 = lv_obj_create(c);
    lv_obj_set_size(o2, 28, 28);
    lv_obj_align(o2, LV_ALIGN_TOP_RIGHT, -24, 26);
    lv_obj_set_style_radius(o2, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(o2, lv_color_hex(def->orb_right), 0);
    lv_obj_set_style_bg_opa(o2, LV_OPA_80, 0);
    lv_obj_set_style_border_width(o2, 0, 0);
    lv_obj_clear_flag(o2, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    /* Clean footer metadata: card ID left, live hardware status badge right */
    lv_obj_t *sub = lv_label_create(c);
    lv_label_set_text(sub, def->sub);
    lv_obj_align(sub, LV_ALIGN_BOTTOM_LEFT, 26, -22);
    lv_obj_set_style_text_font(sub, UI_FONT_AUX, 0);
    lv_obj_set_style_text_color(sub, lv_color_hex(def->ink_primary), 0);

    lv_obj_t *badge = lv_label_create(c);
    lv_label_set_text(badge, "TactOrb");
    lv_obj_align(badge, LV_ALIGN_BOTTOM_RIGHT, -26, -22);
    lv_obj_set_style_text_font(badge, UI_FONT_CN_CAPTION, 0);
    lv_obj_set_style_text_color(badge, lv_color_hex(def->ink_secondary), 0);
    s_card_badges[idx] = badge;

    return c;
}

static int s_pending_initial_card = -1;

void app_ui_wallet_set_initial_card(int card_idx)
{
    if (card_idx >= 0 && card_idx < CARD_COUNT) {
        s_pending_initial_card = card_idx;
    } else {
        s_pending_initial_card = -1;
    }
}

void app_ui_wallet_select_card(int card_idx)
{
    if (card_idx < 0 || card_idx >= CARD_COUNT) return;
    if (!s_root) {
        s_pending_initial_card = card_idx;
        return;
    }
    s_pending_initial_card = -1;
    s_stage = WST_LIVE;
    s_ce_arm_ms = 0;
    bool changed = (s_sel != card_idx);
    s_sel = card_idx;
    if (s_done_badge) lv_obj_add_flag(s_done_badge, LV_OBJ_FLAG_HIDDEN);
    if (changed) {
        bsp_haptic_play_async(HAP_SELECTION);
        bsp_audio_play_tick_async();
    }
    layout_stack(true, false);
    activate_selected(true);
    ESP_LOGI(TAG, "WALLET AI-selected card=%d mode=%d", s_sel, (int)s_defs[s_sel].mode);
}

void app_ui_wallet_build(lv_obj_t *parent)
{
    const app_ui_theme_t *th = app_ui_theme_get(app_ui_is_dark());
    s_root = parent;
    s_stage = WST_LIVE;
    s_switching = false;
    s_card_ready = false;
    s_ce_requested = false;
    s_ce_arm_ms = 0;
    s_drag = false;
    s_drag_axis = 0;

    bsp_nfc_status_t st = {0};
    bsp_nfc_get_status(&st);
    s_last_ce_reads = st.ce_read_count;
    if (s_pending_initial_card >= 0 && s_pending_initial_card < CARD_COUNT) {
        s_sel = s_pending_initial_card;
        s_pending_initial_card = -1;
    } else if (st.mode == BSP_NFC_MODE_CARD2) s_sel = 1;
    else if (st.mode == BSP_NFC_MODE_CE) s_sel = 2;
    else s_sel = 0;

    /* Header title (shown only in WST_DONE) */
    s_title_lbl = lv_label_create(parent);
    lv_label_set_text(s_title_lbl, "卡包");
    lv_obj_set_width(s_title_lbl, 220);
    lv_obj_set_pos(s_title_lbl, 123, 36);
    lv_obj_set_style_text_font(s_title_lbl, UI_FONT_CN_TITLE, 0);
    lv_obj_set_style_text_color(s_title_lbl, th->label, 0);
    lv_obj_set_style_text_align(s_title_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_clear_flag(s_title_lbl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_title_lbl, LV_OBJ_FLAG_HIDDEN);

    /* Top-center live NFC pulsing status badge */
    s_pulse_ring = lv_obj_create(parent);
    lv_obj_set_size(s_pulse_ring, 26, 26);
    lv_obj_set_pos(s_pulse_ring, 166, 42);
    lv_obj_set_style_radius(s_pulse_ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_pulse_ring, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_pulse_ring, 2, 0);
    lv_obj_set_style_border_color(s_pulse_ring, th->green, 0);
    lv_obj_set_style_pad_all(s_pulse_ring, 0, 0);
    lv_obj_clear_flag(s_pulse_ring, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    s_pulse_core = lv_obj_create(parent);
    lv_obj_set_size(s_pulse_core, 10, 10);
    lv_obj_set_pos(s_pulse_core, 174, 50);
    lv_obj_set_style_radius(s_pulse_core, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_pulse_core, th->green, 0);
    lv_obj_set_style_bg_opa(s_pulse_core, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_pulse_core, 0, 0);
    lv_obj_clear_flag(s_pulse_core, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    s_status_lbl = lv_label_create(parent);
    lv_label_set_text(s_status_lbl, "使用中");
    lv_obj_set_width(s_status_lbl, 160);
    lv_obj_set_pos(s_status_lbl, 200, 43);
    lv_obj_set_style_text_font(s_status_lbl, UI_FONT_CN_BODY, 0);
    lv_obj_set_style_text_color(s_status_lbl, th->green, 0);
    lv_obj_set_style_text_align(s_status_lbl, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_clear_flag(s_status_lbl, LV_OBJ_FLAG_CLICKABLE);

    for (int i = 0; i < CARD_COUNT; i++) {
        s_cards[i] = create_card(parent, i);
    }

    s_hint_lbl = lv_label_create(parent);
    lv_label_set_text(s_hint_lbl, "已生效 · 请靠近读卡器");
    lv_obj_set_width(s_hint_lbl, 320);
    lv_obj_set_pos(s_hint_lbl, 73, 372);
    lv_obj_set_style_text_font(s_hint_lbl, UI_FONT_CN_CAPTION, 0);
    lv_obj_set_style_text_color(s_hint_lbl, th->label, 0);
    lv_obj_set_style_text_align(s_hint_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_clear_flag(s_hint_lbl, LV_OBJ_FLAG_CLICKABLE);

    s_sub_hint_lbl = lv_label_create(parent);
    lv_label_set_text(s_sub_hint_lbl, "上下滑动切卡 · 横滑返回");
    lv_obj_set_width(s_sub_hint_lbl, 280);
    lv_obj_set_pos(s_sub_hint_lbl, 93, 404);
    lv_obj_set_style_text_font(s_sub_hint_lbl, UI_FONT_CN_CAPTION, 0);
    lv_obj_set_style_text_color(s_sub_hint_lbl, th->muted, 0);
    lv_obj_set_style_text_align(s_sub_hint_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_clear_flag(s_sub_hint_lbl, LV_OBJ_FLAG_CLICKABLE);

    for (int i = 0; i < CARD_COUNT; i++) {
        s_dots[i] = lv_obj_create(parent);
        lv_obj_set_style_radius(s_dots[i], 3, 0);
        lv_obj_set_style_bg_opa(s_dots[i], LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(s_dots[i], 0, 0);
        lv_obj_clear_flag(s_dots[i], LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    }

    s_done_badge = lv_obj_create(parent);
    lv_obj_set_size(s_done_badge, 108, 108);
    lv_obj_set_pos(s_done_badge, 179, 179);
    lv_obj_set_style_radius(s_done_badge, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_done_badge, th->green, 0);
    lv_obj_set_style_bg_opa(s_done_badge, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_done_badge, 0, 0);
    lv_obj_set_style_shadow_width(s_done_badge, 0, 0);
    lv_obj_clear_flag(s_done_badge, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_done_badge, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *ok = lv_label_create(s_done_badge);
    lv_label_set_text(ok, LV_SYMBOL_OK);
    lv_obj_set_style_text_font(ok, UI_FONT_TIME, 0);
    lv_obj_set_style_text_color(ok, th->on_green, 0);
    lv_obj_center(ok);

    /* Single full-screen gesture layer: eliminates dead zones and dual-handler conflicts */
    lv_obj_t *hit = lv_obj_create(parent);
    lv_obj_set_size(hit, 466, 466);
    lv_obj_set_pos(hit, 0, 0);
    lv_obj_set_style_bg_opa(hit, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(hit, 0, 0);
    lv_obj_clear_flag(hit, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(hit, card_touch_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(hit, card_touch_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(hit, card_touch_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(hit, card_touch_cb, LV_EVENT_PRESS_LOST, NULL);

    layout_stack(true, true);
    activate_selected(true);
}

void app_ui_wallet_tick(void)
{
    if (!s_root) return;
    uint32_t now = lv_tick_get();

    if (s_stage == WST_DONE) {
        if ((int32_t)(now - s_done_close_ms) >= 0) {
            s_stage = WST_LIVE;
            app_ui_nav_back();
        }
        return;
    }

    /* Debounced auto-activation when user stops on Card 3 (CE share) */
    if (s_ce_arm_ms != 0 && (int32_t)(now - s_ce_arm_ms) >= 0) {
        s_ce_arm_ms = 0;
        if (s_defs[s_sel].mode == BSP_NFC_MODE_CE) {
            start_nfc_switch_now(&s_defs[s_sel]);
        }
    }

    bsp_nfc_status_t st = {0};
    bsp_nfc_get_status(&st);
    const card_def_t *def = &s_defs[s_sel];

    if (s_switching) {
        bool done = (st.done_seq >= s_pending_seq);
        if (done) {
            bool ok = false;
            if (def->mode == BSP_NFC_MODE_CE) {
                ok = (st.mode == BSP_NFC_MODE_CE &&
                      (st.state == BSP_NFC_STATE_SCANNING ||
                       st.state == BSP_NFC_STATE_CARD_FOUND));
            } else {
                ok = (st.mode == def->mode && st.state == BSP_NFC_STATE_PASSIVE);
            }
            s_switching = false;
            if (ok) {
                s_card_ready = true;
                s_last_ce_reads = st.ce_read_count;
                set_live_status(def->ready_header, def->ready_prompt,
                                def->accent_hex, true, true, false);
                if (def->mode == BSP_NFC_MODE_CE) {
                    bsp_haptic_play_async(HAP_CONFIRM);
                }
            } else {
                s_card_ready = false;
                s_ce_requested = false;
                set_live_status("启动失败", "NFC 启动失败 · 点击重试",
                                def->accent_hex, false, false, true);
                bsp_haptic_play_async(HAP_ERROR);
            }
        } else if ((now - s_sw_start_ms) >= SWITCH_TIMEOUT_MS) {
            s_switching = false;
            s_card_ready = false;
            s_ce_requested = false;
            set_live_status("切换超时", "切换超时 · 点击重试",
                            def->accent_hex, false, false, true);
            bsp_haptic_play_async(HAP_ERROR);
        }
        return;
    }

    /* CE mode: keep activity alive while a phone is actively tapping, and only
     * celebrate completion once the phone has actually read the NDEF payload. */
    if (s_card_ready && def->mode == BSP_NFC_MODE_CE) {
        if (st.ce_active) {
            app_ui_notify_activity();
        }
        if (st.ce_read_count > s_last_ce_reads) {
            s_last_ce_reads = st.ce_read_count;
            enter_done_stage();
        }
    }
}

void app_ui_wallet_cleanup(void)
{
    /* Guarantee PN7160 powers down and passive door card returns whenever Wallet closes */
    bsp_nfc_status_t st = {0};
    bsp_nfc_get_status(&st);
    if (s_ce_requested || st.mode == BSP_NFC_MODE_CE) {
        bsp_nfc_mode_t restore = bsp_nfc_get_last_passive_mode();
        bsp_nfc_set_mode(restore);
        ESP_LOGI(TAG, "WALLET closed from CE -> restored passive mode %d (PN7160 OFF)",
                 (int)restore);
    }

    nfc_pulse_stop();
    for (int i = 0; i < CARD_COUNT; i++) {
        if (s_cards[i]) lv_anim_del(s_cards[i], NULL);
        s_cards[i] = NULL;
        s_card_badges[i] = NULL;
        s_dots[i] = NULL;
    }
    if (s_done_badge) lv_anim_del(s_done_badge, NULL);
    s_done_badge = NULL;
    s_pulse_ring = NULL;
    s_pulse_core = NULL;
    s_status_lbl = NULL;
    s_title_lbl = NULL;
    s_hint_lbl = NULL;
    s_sub_hint_lbl = NULL;
    s_root = NULL;
    s_drag = false;
    s_drag_axis = 0;
    s_switching = false;
    s_card_ready = false;
    s_ce_requested = false;
    s_ce_arm_ms = 0;
}

void app_ui_pages_wallet_toggle(void)
{
    if (!s_root || s_stage != WST_LIVE) return;
    s_sel = (s_sel + 1) % CARD_COUNT;
    bsp_haptic_play_async(HAP_SELECTION);
    bsp_audio_play_tick_async();
    layout_stack(true, false);
    activate_selected(false);
}

void app_ui_pages_wallet_quick_switch(void)
{
    if (!s_root) return;
    bsp_nfc_status_t st = {0};
    bsp_nfc_get_status(&st);
    if (st.mode == BSP_NFC_MODE_CARD2) s_sel = 1;
    else if (st.mode == BSP_NFC_MODE_CE) s_sel = 2;
    else s_sel = 0;

    s_stage = WST_LIVE;
    s_ce_arm_ms = 0;
    if (s_done_badge) lv_obj_add_flag(s_done_badge, LV_OBJ_FLAG_HIDDEN);
    for (int i = 0; i < CARD_COUNT; i++) {
        if (s_cards[i]) lv_obj_clear_flag(s_cards[i], LV_OBJ_FLAG_HIDDEN);
    }
    if (s_sub_hint_lbl) lv_obj_clear_flag(s_sub_hint_lbl, LV_OBJ_FLAG_HIDDEN);
    layout_stack(true, false);
    start_nfc_switch_now(&s_defs[s_sel]);
    ESP_LOGI(TAG, "WALLET quick-synced to active card=%d mode=%d", s_sel, (int)s_defs[s_sel].mode);
}
