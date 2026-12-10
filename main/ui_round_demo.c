#include "ui_round_demo.h"
#include "round_sim.h"
#include "lcd_ili9341v.h"
#include "battery_adc.h"
#include "haptic_lra.h"

#include <stdio.h>
#include "esp_timer.h"
#include "lvgl.h"

/* Native 466x466 screens */
static lv_obj_t *s_scr_dial = NULL;
static lv_obj_t *s_scr_calib = NULL;
static lv_obj_t *s_scr_tuner = NULL;

/* Dial screen widgets */
static lv_obj_t *s_arc_sec = NULL;
static lv_obj_t *s_arc_ctrl = NULL;
static lv_obj_t *s_lbl_bat = NULL;
static lv_obj_t *s_lbl_time = NULL;
static lv_obj_t *s_lbl_sub = NULL;
static lv_obj_t *s_lbl_val = NULL;

/* Calibration screen widgets */
static lv_obj_t *s_calib_dot = NULL;
static lv_obj_t *s_lbl_calib_tp = NULL;

/* LRA Tuner screen widgets */
static lv_obj_t *s_lbl_tuner_hz = NULL;
static lv_obj_t *s_lbl_tuner_gain = NULL;

static void on_ctrl_arc_changed(lv_event_t *e)
{
    static int32_t last_detent = 90 / 5;
    lv_obj_t *arc = lv_event_get_target(e);
    int32_t val = lv_arc_get_value(arc);
    lv_label_set_text_fmt(s_lbl_val, "BL %ld%%", (long)val);
    uint8_t bl = (uint8_t)(val < 10 ? 10 : val);
    lcd_ili9341v_set_backlight(bl);

    /* Crown-style razor-sharp detent snap every 5% step */
    int32_t detent = val / 5;
    if (detent != last_detent) {
        last_detent = detent;
        haptic_lra_play(HAPTIC_TICK);
    }
}

static void on_switch_to_calib(lv_event_t *e)
{
    (void)e;
    haptic_lra_play(HAPTIC_CLICK);
    lv_scr_load_anim(s_scr_calib, LV_SCR_LOAD_ANIM_FADE_ON, 150, 0, false);
}

static void on_switch_to_tuner(lv_event_t *e)
{
    (void)e;
    haptic_lra_play(HAPTIC_CLICK);
    lv_scr_load_anim(s_scr_tuner, LV_SCR_LOAD_ANIM_FADE_ON, 150, 0, false);
}

static void on_switch_to_dial(lv_event_t *e)
{
    (void)e;
    haptic_lra_play(HAPTIC_CLICK);
    lv_scr_load_anim(s_scr_dial, LV_SCR_LOAD_ANIM_FADE_ON, 150, 0, false);
}

static void on_tuner_freq_step(lv_event_t *e)
{
    int step = (int)(intptr_t)lv_event_get_user_data(e);
    int next = (int)haptic_lra_get_freq() + step;
    if (next < 140) next = 140;
    if (next > 250) next = 250;
    haptic_lra_set_freq((uint16_t)next);
    lv_label_set_text_fmt(s_lbl_tuner_hz, "%u Hz", (unsigned)haptic_lra_get_freq());
    haptic_lra_play(HAPTIC_CLICK);
}

static void on_tuner_gain_step(lv_event_t *e)
{
    int step = (int)(intptr_t)lv_event_get_user_data(e);
    int next = (int)haptic_lra_get_gain() + step;
    if (next < 60) next = 60;
    if (next > 95) next = 95;
    haptic_lra_set_gain((uint8_t)next);
    lv_label_set_text_fmt(s_lbl_tuner_gain, "GAIN %u%%", (unsigned)haptic_lra_get_gain());
    haptic_lra_play(HAPTIC_CLICK);
}

static void on_tuner_test_effect(lv_event_t *e)
{
    haptic_effect_t fx = (haptic_effect_t)(intptr_t)lv_event_get_user_data(e);
    haptic_lra_play(fx);
}

static void on_calib_touch(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSING || code == LV_EVENT_PRESSED) {
        lv_indev_t *indev = lv_indev_get_act();
        if (indev) {
            lv_point_t pt;
            lv_indev_get_point(indev, &pt);
            lv_obj_set_pos(s_calib_dot, pt.x - 14, pt.y - 14);
            lv_obj_clear_flag(s_calib_dot, LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text_fmt(s_lbl_calib_tp, "X:%3d  Y:%3d", (int)pt.x, (int)pt.y);
        }
    }
}

static void ui_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    uint64_t ms = (uint64_t)(esp_timer_get_time() / 1000ULL);
    uint32_t total_sec = (uint32_t)(ms / 1000ULL);
    uint32_t sec = total_sec % 60;
    uint32_t min = (total_sec / 60) % 60;
    uint32_t hour = (12 + total_sec / 3600) % 24;

    uint32_t sweep = (uint32_t)((ms % 60000ULL) / 100ULL);
    if (s_arc_sec) {
        lv_arc_set_value(s_arc_sec, (int16_t)sweep);
    }

    if (s_lbl_time) {
        lv_label_set_text_fmt(s_lbl_time, "%02lu:%02lu",
                              (unsigned long)hour, (unsigned long)min);
    }
    if (s_lbl_sub) {
        lv_label_set_text_fmt(s_lbl_sub, ":%02lu  466x466", (unsigned long)sec);
    }

    static uint32_t last_bat_sec = UINT32_MAX;
    if (s_lbl_bat && total_sec != last_bat_sec) {
        last_bat_sec = total_sec;
        battery_status_t bat = {0};
        if (battery_adc_read(&bat) == ESP_OK) {
            int v_int = bat.voltage_mv / 1000;
            int v_frac = (bat.voltage_mv % 1000) / 10;
            lv_label_set_text_fmt(s_lbl_bat, LV_SYMBOL_BATTERY_FULL " %d.%02dV %u%%",
                                  v_int, v_frac, (unsigned)bat.percent);
            uint32_t col = (bat.percent >= 50) ? 0x2EE59D :
                           (bat.percent >= 20) ? 0xFF9F1C : 0xFF4D6D;
            lv_obj_set_style_text_color(s_lbl_bat, lv_color_hex(col), 0);
        }
    }
}

static lv_obj_t *make_pill_btn(lv_obj_t *parent, lv_coord_t w, lv_coord_t h,
                               uint32_t bg_hex, uint32_t border_hex, const char *text)
{
    lv_obj_t *btn = lv_btn_create(parent);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg_hex), 0);
    lv_obj_set_style_border_width(btn, 2, 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(border_hex), 0);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_center(lbl);
    return btn;
}

static void build_dial_screen(void)
{
    s_scr_dial = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr_dial, lv_color_hex(0x050810), 0);
    lv_obj_set_style_bg_opa(s_scr_dial, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_scr_dial, LV_OBJ_FLAG_SCROLLABLE);

    /* Outer perimeter sweep ring (454x454 inside 466x466 circle) */
    s_arc_sec = lv_arc_create(s_scr_dial);
    lv_obj_set_size(s_arc_sec, 454, 454);
    lv_obj_center(s_arc_sec);
    lv_arc_set_rotation(s_arc_sec, 270);
    lv_arc_set_bg_angles(s_arc_sec, 0, 360);
    lv_arc_set_range(s_arc_sec, 0, 600);
    lv_arc_set_value(s_arc_sec, 0);
    lv_obj_remove_style(s_arc_sec, NULL, LV_PART_KNOB);
    lv_obj_clear_flag(s_arc_sec, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(s_arc_sec, 6, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_arc_sec, lv_color_hex(0x162236), LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_arc_sec, 6, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_arc_sec, lv_color_hex(0x00D8FF), LV_PART_INDICATOR);

    /* Interactive 270-degree control arc (388x388) */
    s_arc_ctrl = lv_arc_create(s_scr_dial);
    lv_obj_set_size(s_arc_ctrl, 388, 388);
    lv_obj_center(s_arc_ctrl);
    lv_arc_set_rotation(s_arc_ctrl, 135);
    lv_arc_set_bg_angles(s_arc_ctrl, 0, 270);
    lv_arc_set_range(s_arc_ctrl, 10, 100);
    lv_arc_set_value(s_arc_ctrl, 90);
    lv_obj_set_style_arc_width(s_arc_ctrl, 18, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_arc_ctrl, lv_color_hex(0x1D283A), LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_arc_ctrl, 18, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_arc_ctrl, lv_color_hex(0xFF9F1C), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_arc_ctrl, lv_color_hex(0xFFFFFF), LV_PART_KNOB);
    lv_obj_set_style_pad_all(s_arc_ctrl, 8, LV_PART_KNOB);
    lv_obj_add_event_cb(s_arc_ctrl, on_ctrl_arc_changed, LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *lbl_top = lv_label_create(s_scr_dial);
    lv_label_set_text(lbl_top, "38mm ROUND");
    lv_obj_set_style_text_font(lbl_top, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl_top, lv_color_hex(0x00D8FF), 0);
    lv_obj_align(lbl_top, LV_ALIGN_TOP_MID, 0, 74);

    s_lbl_bat = lv_label_create(s_scr_dial);
    lv_label_set_text(s_lbl_bat, LV_SYMBOL_BATTERY_FULL " --.--V --%");
    lv_obj_set_style_text_font(s_lbl_bat, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s_lbl_bat, lv_color_hex(0x2EE59D), 0);
    lv_obj_align(s_lbl_bat, LV_ALIGN_TOP_MID, 0, 106);

    s_lbl_time = lv_label_create(s_scr_dial);
    lv_label_set_text(s_lbl_time, "12:00");
    lv_obj_set_style_text_font(s_lbl_time, &lv_font_montserrat_48, 0);
    lv_obj_set_style_text_color(s_lbl_time, lv_color_hex(0xFFFFFF), 0);
    lv_obj_align(s_lbl_time, LV_ALIGN_CENTER, 0, -24);

    s_lbl_sub = lv_label_create(s_scr_dial);
    lv_label_set_text(s_lbl_sub, ":00  466x466");
    lv_obj_set_style_text_font(s_lbl_sub, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(s_lbl_sub, lv_color_hex(0x8FA4C2), 0);
    lv_obj_align(s_lbl_sub, LV_ALIGN_CENTER, 0, 32);

    s_lbl_val = lv_label_create(s_scr_dial);
    lv_label_set_text(s_lbl_val, "BL 90%");
    lv_obj_set_style_text_font(s_lbl_val, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(s_lbl_val, lv_color_hex(0xFF9F1C), 0);
    lv_obj_align(s_lbl_val, LV_ALIGN_CENTER, 0, 82);

    lv_obj_t *btn_calib = make_pill_btn(s_scr_dial, 118, 48, 0x1E3A5F, 0x00D8FF, "CALIB");
    lv_obj_align(btn_calib, LV_ALIGN_BOTTOM_MID, -66, -48);
    lv_obj_add_event_cb(btn_calib, on_switch_to_calib, LV_EVENT_CLICKED, NULL);

    lv_obj_t *btn_tuner = make_pill_btn(s_scr_dial, 118, 48, 0x3B234A, 0xC77DFF, "TUNE");
    lv_obj_align(btn_tuner, LV_ALIGN_BOTTOM_MID, 66, -48);
    lv_obj_add_event_cb(btn_tuner, on_switch_to_tuner, LV_EVENT_CLICKED, NULL);
}

static void build_tuner_screen(void)
{
    s_scr_tuner = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr_tuner, lv_color_hex(0x090712), 0);
    lv_obj_set_style_bg_opa(s_scr_tuner, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_scr_tuner, LV_OBJ_FLAG_SCROLLABLE);

    /* Title */
    lv_obj_t *lbl_title = lv_label_create(s_scr_tuner);
    lv_label_set_text(lbl_title, "LRA TAPTIC TUNER");
    lv_obj_set_style_text_font(lbl_title, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl_title, lv_color_hex(0xC77DFF), 0);
    lv_obj_align(lbl_title, LV_ALIGN_TOP_MID, 0, 52);

    /* Row 1: Resonant Frequency (-5Hz / 180 Hz / +5Hz) */
    s_lbl_tuner_hz = lv_label_create(s_scr_tuner);
    lv_label_set_text_fmt(s_lbl_tuner_hz, "%u Hz", (unsigned)haptic_lra_get_freq());
    lv_obj_set_style_text_font(s_lbl_tuner_hz, &lv_font_montserrat_32, 0);
    lv_obj_set_style_text_color(s_lbl_tuner_hz, lv_color_hex(0xFFFFFF), 0);
    lv_obj_align(s_lbl_tuner_hz, LV_ALIGN_TOP_MID, 0, 108);

    lv_obj_t *btn_f_dn = make_pill_btn(s_scr_tuner, 82, 54, 0x261B3B, 0xC77DFF, "-5");
    lv_obj_align(btn_f_dn, LV_ALIGN_TOP_MID, -132, 100);
    lv_obj_add_event_cb(btn_f_dn, on_tuner_freq_step, LV_EVENT_CLICKED, (void *)(intptr_t)(-5));

    lv_obj_t *btn_f_up = make_pill_btn(s_scr_tuner, 82, 54, 0x261B3B, 0xC77DFF, "+5");
    lv_obj_align(btn_f_up, LV_ALIGN_TOP_MID, 132, 100);
    lv_obj_add_event_cb(btn_f_up, on_tuner_freq_step, LV_EVENT_CLICKED, (void *)(intptr_t)(5));

    /* Row 2: ES8311 DAC Gain (-3% / GAIN 78% / +3%) */
    s_lbl_tuner_gain = lv_label_create(s_scr_tuner);
    lv_label_set_text_fmt(s_lbl_tuner_gain, "GAIN %u%%", (unsigned)haptic_lra_get_gain());
    lv_obj_set_style_text_font(s_lbl_tuner_gain, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(s_lbl_tuner_gain, lv_color_hex(0xFF9F1C), 0);
    lv_obj_align(s_lbl_tuner_gain, LV_ALIGN_TOP_MID, 0, 188);

    lv_obj_t *btn_g_dn = make_pill_btn(s_scr_tuner, 76, 50, 0x2E2212, 0xFF9F1C, "-3");
    lv_obj_align(btn_g_dn, LV_ALIGN_TOP_MID, -138, 178);
    lv_obj_add_event_cb(btn_g_dn, on_tuner_gain_step, LV_EVENT_CLICKED, (void *)(intptr_t)(-3));

    lv_obj_t *btn_g_up = make_pill_btn(s_scr_tuner, 76, 50, 0x2E2212, 0xFF9F1C, "+3");
    lv_obj_align(btn_g_up, LV_ALIGN_TOP_MID, 138, 178);
    lv_obj_add_event_cb(btn_g_up, on_tuner_gain_step, LV_EVENT_CLICKED, (void *)(intptr_t)(3));

    /* Row 3: 3 crisp test impulse buttons (SNAP / CLICK / 2xCLK) */
    lv_obj_t *btn_snap = make_pill_btn(s_scr_tuner, 104, 54, 0x103540, 0x00D8FF, "SNAP");
    lv_obj_align(btn_snap, LV_ALIGN_CENTER, -116, 48);
    lv_obj_add_event_cb(btn_snap, on_tuner_test_effect, LV_EVENT_CLICKED, (void *)(intptr_t)HAPTIC_TICK);

    lv_obj_t *btn_clk = make_pill_btn(s_scr_tuner, 104, 54, 0x133B2E, 0x2EE59D, "CLICK");
    lv_obj_align(btn_clk, LV_ALIGN_CENTER, 0, 48);
    lv_obj_add_event_cb(btn_clk, on_tuner_test_effect, LV_EVENT_CLICKED, (void *)(intptr_t)HAPTIC_CLICK);

    lv_obj_t *btn_dbl = make_pill_btn(s_scr_tuner, 104, 54, 0x3D1F2E, 0xFF5C8A, "2xCLK");
    lv_obj_align(btn_dbl, LV_ALIGN_CENTER, 116, 48);
    lv_obj_add_event_cb(btn_dbl, on_tuner_test_effect, LV_EVENT_CLICKED, (void *)(intptr_t)HAPTIC_DOUBLE_CLICK);

    /* Bottom: SWEEP + BACK */
    lv_obj_t *btn_swp = make_pill_btn(s_scr_tuner, 116, 48, 0x26263A, 0x9FA8DA, "SWEEP");
    lv_obj_align(btn_swp, LV_ALIGN_BOTTOM_MID, -66, -54);
    lv_obj_add_event_cb(btn_swp, on_tuner_test_effect, LV_EVENT_CLICKED, (void *)(intptr_t)HAPTIC_FREQ_SWEEP);

    lv_obj_t *btn_back = make_pill_btn(s_scr_tuner, 116, 48, 0x1E3A5F, 0x00D8FF, "BACK");
    lv_obj_align(btn_back, LV_ALIGN_BOTTOM_MID, 66, -54);
    lv_obj_add_event_cb(btn_back, on_switch_to_dial, LV_EVENT_CLICKED, NULL);
}

static void add_concentric_ring(lv_obj_t *parent, lv_coord_t diameter, uint32_t hex_color, lv_coord_t width)
{
    lv_obj_t *ring = lv_obj_create(parent);
    lv_obj_remove_style_all(ring);
    lv_obj_set_size(ring, diameter, diameter);
    lv_obj_center(ring);
    lv_obj_set_style_radius(ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(ring, width, 0);
    lv_obj_set_style_border_color(ring, lv_color_hex(hex_color), 0);
    lv_obj_set_style_border_opa(ring, LV_OPA_COVER, 0);
    lv_obj_clear_flag(ring, LV_OBJ_FLAG_CLICKABLE);
}

static void build_calib_screen(void)
{
    s_scr_calib = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr_calib, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_scr_calib, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_scr_calib, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_scr_calib, on_calib_touch, LV_EVENT_ALL, NULL);

    add_concentric_ring(s_scr_calib, 464, 0x00FF88, 3);
    add_concentric_ring(s_scr_calib, 380, 0x335577, 2);
    add_concentric_ring(s_scr_calib, 260, 0x335577, 2);
    add_concentric_ring(s_scr_calib, 140, 0x335577, 2);

    lv_obj_t *hline = lv_obj_create(s_scr_calib);
    lv_obj_remove_style_all(hline);
    lv_obj_set_size(hline, 466, 2);
    lv_obj_center(hline);
    lv_obj_set_style_bg_color(hline, lv_color_hex(0x284058), 0);
    lv_obj_set_style_bg_opa(hline, LV_OPA_COVER, 0);
    lv_obj_clear_flag(hline, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *vline = lv_obj_create(s_scr_calib);
    lv_obj_remove_style_all(vline);
    lv_obj_set_size(vline, 2, 466);
    lv_obj_center(vline);
    lv_obj_set_style_bg_color(vline, lv_color_hex(0x284058), 0);
    lv_obj_set_style_bg_opa(vline, LV_OPA_COVER, 0);
    lv_obj_clear_flag(vline, LV_OBJ_FLAG_CLICKABLE);

    const uint32_t bar_colors[4] = {0xFF2020, 0x20FF20, 0x2080FF, 0xFFFFFF};
    for (int i = 0; i < 4; i++) {
        lv_obj_t *bar = lv_obj_create(s_scr_calib);
        lv_obj_remove_style_all(bar);
        lv_obj_set_size(bar, 56, 20);
        lv_obj_set_style_bg_color(bar, lv_color_hex(bar_colors[i]), 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(bar, 4, 0);
        lv_obj_align(bar, LV_ALIGN_TOP_MID, (i - 1) * 64 - 32, 92);
        lv_obj_clear_flag(bar, LV_OBJ_FLAG_CLICKABLE);
    }

    lv_obj_t *lbl_title = lv_label_create(s_scr_calib);
    lv_label_set_text(lbl_title, "D=38.0mm  466x466");
    lv_obj_set_style_text_font(lbl_title, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(lbl_title, lv_color_hex(0x00FF88), 0);
    lv_obj_align(lbl_title, LV_ALIGN_CENTER, 0, -48);

    s_lbl_calib_tp = lv_label_create(s_scr_calib);
    lv_label_set_text(s_lbl_calib_tp, "Touch to test XY");
    lv_obj_set_style_text_font(s_lbl_calib_tp, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(s_lbl_calib_tp, lv_color_hex(0xFFD166), 0);
    lv_obj_align(s_lbl_calib_tp, LV_ALIGN_CENTER, 0, 24);

    lv_obj_t *btn_back = make_pill_btn(s_scr_calib, 168, 52, 0x16382C, 0x00FF88, "DIAL UI");
    lv_obj_align(btn_back, LV_ALIGN_BOTTOM_MID, 0, -56);
    lv_obj_add_event_cb(btn_back, on_switch_to_dial, LV_EVENT_CLICKED, NULL);

    s_calib_dot = lv_obj_create(s_scr_calib);
    lv_obj_remove_style_all(s_calib_dot);
    lv_obj_set_size(s_calib_dot, 28, 28);
    lv_obj_set_style_radius(s_calib_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_calib_dot, lv_color_hex(0xFF3366), 0);
    lv_obj_set_style_bg_opa(s_calib_dot, LV_OPA_80, 0);
    lv_obj_set_style_border_width(s_calib_dot, 3, 0);
    lv_obj_set_style_border_color(s_calib_dot, lv_color_hex(0xFFFFFF), 0);
    lv_obj_add_flag(s_calib_dot, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_calib_dot, LV_OBJ_FLAG_CLICKABLE);
}

void ui_round_demo_create(void)
{
    build_dial_screen();
    build_tuner_screen();
    build_calib_screen();
    lv_scr_load(s_scr_dial);

    lv_timer_create(ui_timer_cb, 50, NULL);
}
