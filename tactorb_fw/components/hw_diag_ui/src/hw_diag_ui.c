#include "hw_diag_ui.h"

#include "bsp_audio.h"
#include "bsp_display.h"
#include "bsp_haptic.h"
#include "bsp_i2c.h"
#include "bsp_imu.h"
#include "bsp_ioexp.h"
#include "bsp_nfc.h"
#include "bsp_pins.h"
#include "bsp_power.h"
#include "bsp_touch.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "lvgl.h"

static const char *TAG = "hw_diag_ui";

/* TactOrb AMOLED High-Contrast Palette */
#define COL_BG          lv_color_hex(0x000000)
#define COL_CARD        lv_color_hex(0x16181D)
#define COL_BORDER      lv_color_hex(0x2C303A)
#define COL_TEXT        lv_color_hex(0xF5F5F7)
#define COL_MUTED       lv_color_hex(0x8E93A2)
#define COL_ORANGE      lv_color_hex(0xFF5A1F)
#define COL_BLUE        lv_color_hex(0x00A3FF)
#define COL_GREEN       lv_color_hex(0x00E676)
#define COL_PURPLE      lv_color_hex(0xA855F7)
#define COL_RED         lv_color_hex(0xFF3B30)
#define COL_YELLOW      lv_color_hex(0xFFD60A)

#define PAGE_COUNT      8
#define TRAIL_POOL_LEN  18

static lv_obj_t *s_tileview = NULL;
static lv_obj_t *s_tiles[PAGE_COUNT] = {0};
static lv_obj_t *s_page_dots[PAGE_COUNT] = {0};
static int s_active_page = 0;
static lv_obj_t *s_nav_overlay = NULL;
static lv_timer_t *s_anim_timer = NULL;
static lv_timer_t *s_telemetry_timer = NULL;

/* Page 0: Dashboard & 60FPS Benchmark */
static lv_obj_t *s_anim_ring = NULL;
static lv_obj_t *s_lbl_fps = NULL;
static lv_obj_t *s_lbl_frametime = NULL;
static lv_obj_t *s_lbl_bat = NULL;
static lv_obj_t *s_lbl_boot = NULL;
static lv_obj_t *s_lbl_mem = NULL;
static lv_obj_t *s_lbl_bl = NULL;
static lv_obj_t *s_btn_led = NULL;
static lv_obj_t *s_lbl_led = NULL;
static uint16_t s_ring_angle = 0;

/* Page 1: Touch Precision & Trail */
static lv_obj_t *s_lbl_tp_info = NULL;
static lv_obj_t *s_tp_cursor = NULL;
static lv_obj_t *s_trail_dots[TRAIL_POOL_LEN] = {0};
static int s_trail_head = 0;

/* Page 2: Audio & Dual-Mic */
static lv_obj_t *s_bar_mic1 = NULL;
static lv_obj_t *s_bar_mic2 = NULL;
static lv_obj_t *s_lbl_audio_stat = NULL;
static lv_obj_t *s_lbl_vol = NULL;

/* Page 3: Display Color & Alignment Test */
static lv_obj_t *s_disp_overlay = NULL;
static lv_obj_t *s_disp_ring = NULL;
static lv_obj_t *s_disp_cross_h = NULL;
static lv_obj_t *s_disp_cross_v = NULL;
static lv_obj_t *s_lbl_disp_mode = NULL;
static int s_disp_mode = 0;

/* Page 4: I2C Bus & Wi-Fi Scan */
static lv_obj_t *s_lbl_i2c_list = NULL;
static lv_obj_t *s_lbl_wifi_res = NULL;
static bsp_i2c_scan_result_t s_i2c_res = {0};
static volatile bool s_wifi_scanning = false;
static char s_wifi_summary[160] = "Tap 'Wi-Fi Scan' to test 2.4GHz RF";

/* Page 5: 6-Axis IMU & Gravity Ball */
static lv_obj_t *s_lbl_imu_chip = NULL;
static lv_obj_t *s_lbl_imu_acc = NULL;
static lv_obj_t *s_lbl_imu_gyr = NULL;
static lv_obj_t *s_lbl_imu_pose = NULL;
static lv_obj_t *s_lbl_imu_cal = NULL;
static lv_obj_t *s_imu_ball = NULL;
static float s_ball_x = 0.0f, s_ball_y = 0.0f;
static float s_ball_vx = 0.0f, s_ball_vy = 0.0f;

/* Page 6: NFC & RF Switch */
static lv_obj_t *s_btn_nfc[4] = {0};
static lv_obj_t *s_lbl_nfc_io = NULL;
static lv_obj_t *s_lbl_nfc_stat = NULL;
static lv_obj_t *s_lbl_nfc_uid = NULL;
static lv_obj_t *s_lbl_nfc_type = NULL;

/* Page 7: LRA Haptic Motor (AW86927FCR) */
static lv_obj_t *s_lbl_hap_chip = NULL;
static lv_obj_t *s_lbl_hap_stat = NULL;
static lv_obj_t *s_lbl_hap_freq = NULL;
static lv_obj_t *s_lbl_hap_rail = NULL;
static lv_obj_t *s_lbl_hap_gain = NULL;

static void update_page_dots(int page)
{
    for (int i = 0; i < PAGE_COUNT; i++) {
        if (!s_page_dots[i]) continue;
        if (i == page) {
            lv_obj_set_size(s_page_dots[i], 18, 6);
            lv_obj_set_style_bg_color(s_page_dots[i], COL_ORANGE, 0);
        } else {
            lv_obj_set_size(s_page_dots[i], 6, 6);
            lv_obj_set_style_bg_color(s_page_dots[i], COL_BORDER, 0);
        }
    }
}

static void on_tile_changed(lv_event_t *e)
{
    (void)e;
    lv_obj_t *act = lv_tileview_get_tile_act(s_tileview);
    for (int i = 0; i < PAGE_COUNT; i++) {
        if (act == s_tiles[i]) {
            if (s_active_page != i) {
                ESP_LOGI(TAG, "Page -> %d (SRAM=%uK PSRAM=%uK)", i,
                         (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                         (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
            }
            s_active_page = i;
            update_page_dots(i);
            /* Only run live mic / IMU polling when on their respective pages */
            bsp_audio_set_monitor_enabled(i == 2);
            bsp_imu_set_polling(i == 5);
            break;
        }
    }
}

int hw_diag_ui_get_page(void)
{
    return s_active_page;
}

void hw_diag_ui_goto_page(int page)
{
    if (!s_tileview) return;
    if (page < 0) page = 0;
    if (page >= PAGE_COUNT) page = PAGE_COUNT - 1;
    ESP_LOGI(TAG, "Force goto Page %d", page);
    bsp_audio_set_monitor_enabled(page == 2);
    bsp_imu_set_polling(page == 5);
    lv_obj_set_tile_id(s_tileview, (uint32_t)page, 0, LV_ANIM_OFF);
    s_active_page = page;
    update_page_dots(page);
}

static void on_nav_btn(lv_event_t *e)
{
    int delta = (int)(intptr_t)lv_event_get_user_data(e);
    int next = (s_active_page + delta + PAGE_COUNT) % PAGE_COUNT;
    ESP_LOGI(TAG, "Nav btn -> Page %d", next);
    lv_obj_set_tile_id(s_tileview, (uint32_t)next, 0, LV_ANIM_ON);
    s_active_page = next;
    update_page_dots(next);
    bsp_audio_set_monitor_enabled(next == 2);
    bsp_imu_set_polling(next == 5);
}

static void style_pill_btn(lv_obj_t *btn, lv_color_t bg)
{
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(btn, bg, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
}

/* =========================== Page 0: Dashboard =========================== */

static void on_brightness_changed(lv_event_t *e)
{
    lv_obj_t *arc = lv_event_get_target(e);
    int32_t val = lv_arc_get_value(arc);
    if (val < 8) val = 8;
    bsp_display_set_brightness((uint8_t)val);
    lv_label_set_text_fmt(s_lbl_bl, "BL %ld%%", (long)val);
}

static void on_led_toggle(lv_event_t *e)
{
    (void)e;
    bool next = !bsp_power_get_led();
    bsp_power_set_led(next);
    lv_obj_set_style_bg_color(s_btn_led, next ? COL_GREEN : COL_CARD, 0);
    lv_obj_set_style_text_color(s_lbl_led, next ? COL_BG : COL_TEXT, 0);
    lv_label_set_text(s_lbl_led, next ? "LED ON" : "LED OFF");
}

static void build_page_dashboard(lv_obj_t *parent)
{
    /* Fast rotating 60FPS outer accent ring (non-clickable) */
    s_anim_ring = lv_arc_create(parent);
    lv_obj_set_size(s_anim_ring, 444, 444);
    lv_obj_center(s_anim_ring);
    lv_arc_set_bg_angles(s_anim_ring, 0, 360);
    lv_arc_set_angles(s_anim_ring, 0, 75);
    lv_obj_remove_style(s_anim_ring, NULL, LV_PART_KNOB);
    lv_obj_clear_flag(s_anim_ring, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(s_anim_ring, 5, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_anim_ring, lv_color_hex(0x14161B), LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_anim_ring, 6, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_anim_ring, COL_ORANGE, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_anim_ring, true, LV_PART_INDICATOR);

    /* Interactive Brightness Arc */
    lv_obj_t *arc_bl = lv_arc_create(parent);
    lv_obj_set_size(arc_bl, 404, 404);
    lv_obj_center(arc_bl);
    lv_arc_set_rotation(arc_bl, 145);
    lv_arc_set_bg_angles(arc_bl, 0, 250);
    lv_arc_set_range(arc_bl, 8, 100);
    lv_arc_set_value(arc_bl, bsp_display_get_brightness());
    lv_obj_clear_flag(arc_bl, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_set_style_arc_width(arc_bl, 14, LV_PART_MAIN);
    lv_obj_set_style_arc_color(arc_bl, lv_color_hex(0x1E222B), LV_PART_MAIN);
    lv_obj_set_style_arc_width(arc_bl, 14, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(arc_bl, COL_BLUE, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(arc_bl, COL_TEXT, LV_PART_KNOB);
    lv_obj_set_style_pad_all(arc_bl, 6, LV_PART_KNOB);
    lv_obj_add_event_cb(arc_bl, on_brightness_changed, LV_EVENT_VALUE_CHANGED, NULL);

    /* Title */
    lv_obj_t *lbl_title = lv_label_create(parent);
    lv_label_set_text(lbl_title, "TACTORB 1.43C");
    lv_obj_set_style_text_font(lbl_title, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(lbl_title, COL_ORANGE, 0);
    lv_obj_align(lbl_title, LV_ALIGN_CENTER, 0, -120);

    /* Big FPS readout */
    s_lbl_fps = lv_label_create(parent);
    lv_label_set_text(s_lbl_fps, "-- FPS");
    lv_obj_set_style_text_font(s_lbl_fps, &lv_font_montserrat_48, 0);
    lv_obj_set_style_text_color(s_lbl_fps, COL_TEXT, 0);
    lv_obj_align(s_lbl_fps, LV_ALIGN_CENTER, 0, -68);

    s_lbl_frametime = lv_label_create(parent);
    lv_label_set_text(s_lbl_frametime, "QSPI 80MHz | -- ms");
    lv_obj_set_style_text_font(s_lbl_frametime, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_frametime, COL_MUTED, 0);
    lv_obj_align(s_lbl_frametime, LV_ALIGN_CENTER, 0, -28);

    /* Battery & RAM Card */
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_set_size(card, 270, 96);
    lv_obj_align(card, LV_ALIGN_CENTER, 0, 34);
    lv_obj_set_style_bg_color(card, COL_CARD, 0);
    lv_obj_set_style_border_color(card, COL_BORDER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, 18, 0);
    lv_obj_set_style_pad_all(card, 10, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    s_lbl_bat = lv_label_create(card);
    lv_label_set_text(s_lbl_bat, "BAT: ---- mV (--%)");
    lv_obj_set_style_text_font(s_lbl_bat, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_lbl_bat, COL_GREEN, 0);
    lv_obj_align(s_lbl_bat, LV_ALIGN_TOP_MID, 0, 2);

    s_lbl_boot = lv_label_create(card);
    lv_label_set_text(s_lbl_boot, "BOOT: 0   |  BL 85%");
    lv_obj_set_style_text_font(s_lbl_boot, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_boot, COL_TEXT, 0);
    lv_obj_align(s_lbl_boot, LV_ALIGN_CENTER, 0, 4);

    s_lbl_mem = lv_label_create(card);
    lv_label_set_text(s_lbl_mem, "SRAM: ---K  PSRAM: ---K");
    lv_obj_set_style_text_font(s_lbl_mem, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_mem, COL_MUTED, 0);
    lv_obj_align(s_lbl_mem, LV_ALIGN_BOTTOM_MID, 0, -2);

    /* Brightness label + LED toggle pill */
    s_lbl_bl = lv_label_create(parent);
    lv_label_set_text_fmt(s_lbl_bl, "BL %u%%", (unsigned)bsp_display_get_brightness());
    lv_obj_set_style_text_font(s_lbl_bl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_lbl_bl, COL_BLUE, 0);
    lv_obj_align(s_lbl_bl, LV_ALIGN_CENTER, -64, 114);

    s_btn_led = lv_btn_create(parent);
    lv_obj_set_size(s_btn_led, 112, 36);
    lv_obj_align(s_btn_led, LV_ALIGN_CENTER, 58, 114);
    style_pill_btn(s_btn_led, COL_CARD);
    lv_obj_set_style_border_width(s_btn_led, 1, 0);
    lv_obj_set_style_border_color(s_btn_led, COL_BORDER, 0);
    lv_obj_add_event_cb(s_btn_led, on_led_toggle, LV_EVENT_CLICKED, NULL);

    s_lbl_led = lv_label_create(s_btn_led);
    lv_label_set_text(s_lbl_led, "LED OFF");
    lv_obj_set_style_text_font(s_lbl_led, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_led, COL_TEXT, 0);
    lv_obj_center(s_lbl_led);
}

/* =========================== Page 1: Touch Trail ========================= */

static void on_touch_pad_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code != LV_EVENT_PRESSED && code != LV_EVENT_PRESSING) return;

    lv_indev_t *indev = lv_indev_get_act();
    if (!indev) return;

    lv_point_t pt;
    lv_indev_get_point(indev, &pt);

    lv_obj_set_pos(s_tp_cursor, pt.x - 16, pt.y - 16);
    lv_obj_clear_flag(s_tp_cursor, LV_OBJ_FLAG_HIDDEN);

    /* Place next dot in fixed pool (zero heap churn -> locked 60FPS!) */
    lv_obj_t *dot = s_trail_dots[s_trail_head];
    s_trail_head = (s_trail_head + 1) % TRAIL_POOL_LEN;
    lv_obj_set_pos(dot, pt.x - 7, pt.y - 7);
    lv_obj_clear_flag(dot, LV_OBJ_FLAG_HIDDEN);

    /* Update trail gradient opacity from newest to oldest */
    for (int i = 0; i < TRAIL_POOL_LEN; i++) {
        int idx = (s_trail_head - 1 - i + TRAIL_POOL_LEN) % TRAIL_POOL_LEN;
        lv_opa_t opa = (lv_opa_t)(240 - i * 12);
        lv_obj_set_style_bg_opa(s_trail_dots[idx], opa, 0);
    }

    bsp_touch_state_t st;
    bsp_touch_get_state(&st);
    lv_label_set_text_fmt(s_lbl_tp_info, "X:%3d Y:%3d | %lu Hz",
                          (int)pt.x, (int)pt.y, (unsigned long)st.report_hz);
}

static void on_touch_clear(lv_event_t *e)
{
    (void)e;
    for (int i = 0; i < TRAIL_POOL_LEN; i++) {
        lv_obj_add_flag(s_trail_dots[i], LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_add_flag(s_tp_cursor, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(s_lbl_tp_info, "Drag finger to test 100Hz");
}

static void build_page_touch(lv_obj_t *parent)
{
    /* Edge calibration circle */
    lv_obj_t *ring = lv_obj_create(parent);
    lv_obj_set_size(ring, 462, 462);
    lv_obj_center(ring);
    lv_obj_set_style_radius(ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(ring, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(ring, 2, 0);
    lv_obj_set_style_border_color(ring, lv_color_hex(0x23332A), 0);
    lv_obj_clear_flag(ring, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    /* Interactive drawing area (isolated from tileview swipe!) */
    lv_obj_t *pad = lv_obj_create(parent);
    lv_obj_set_size(pad, 360, 310);
    lv_obj_align(pad, LV_ALIGN_CENTER, 0, -6);
    lv_obj_set_style_bg_color(pad, lv_color_hex(0x0A0C10), 0);
    lv_obj_set_style_border_color(pad, COL_BORDER, 0);
    lv_obj_set_style_border_width(pad, 1, 0);
    lv_obj_set_style_radius(pad, 90, 0);
    lv_obj_clear_flag(pad, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_add_event_cb(pad, on_touch_pad_event, LV_EVENT_ALL, NULL);

    /* Crosshair inside pad */
    lv_obj_t *ch_h = lv_obj_create(pad);
    lv_obj_set_size(ch_h, 300, 1);
    lv_obj_center(ch_h);
    lv_obj_set_style_bg_color(ch_h, lv_color_hex(0x262B36), 0);
    lv_obj_set_style_border_width(ch_h, 0, 0);
    lv_obj_clear_flag(ch_h, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *ch_v = lv_obj_create(pad);
    lv_obj_set_size(ch_v, 1, 260);
    lv_obj_center(ch_v);
    lv_obj_set_style_bg_color(ch_v, lv_color_hex(0x262B36), 0);
    lv_obj_set_style_border_width(ch_v, 0, 0);
    lv_obj_clear_flag(ch_v, LV_OBJ_FLAG_CLICKABLE);

    /* Title & Live Coordinate Readout */
    lv_obj_t *lbl_t = lv_label_create(parent);
    lv_label_set_text(lbl_t, "TOUCH TEST (CST820)");
    lv_obj_set_style_text_font(lbl_t, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(lbl_t, COL_BLUE, 0);
    lv_obj_align(lbl_t, LV_ALIGN_TOP_MID, 0, 34);

    s_lbl_tp_info = lv_label_create(parent);
    lv_label_set_text(s_lbl_tp_info, "Drag inside pad to test");
    lv_obj_set_style_text_font(s_lbl_tp_info, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_tp_info, COL_TEXT, 0);
    lv_obj_align(s_lbl_tp_info, LV_ALIGN_TOP_MID, 0, 58);

    /* Trail dot pool (drawn on parent coordinates) */
    for (int i = 0; i < TRAIL_POOL_LEN; i++) {
        lv_obj_t *d = lv_obj_create(parent);
        lv_obj_set_size(d, 14, 14);
        lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(d, COL_BLUE, 0);
        lv_obj_set_style_border_width(d, 0, 0);
        lv_obj_add_flag(d, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(d, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        s_trail_dots[i] = d;
    }

    s_tp_cursor = lv_obj_create(parent);
    lv_obj_set_size(s_tp_cursor, 32, 32);
    lv_obj_set_style_radius(s_tp_cursor, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_tp_cursor, LV_OPA_30, 0);
    lv_obj_set_style_bg_color(s_tp_cursor, COL_ORANGE, 0);
    lv_obj_set_style_border_width(s_tp_cursor, 2, 0);
    lv_obj_set_style_border_color(s_tp_cursor, COL_ORANGE, 0);
    lv_obj_add_flag(s_tp_cursor, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_tp_cursor, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    /* Clear button */
    lv_obj_t *btn_clr = lv_btn_create(parent);
    lv_obj_set_size(btn_clr, 92, 32);
    lv_obj_align(btn_clr, LV_ALIGN_BOTTOM_MID, 0, -76);
    style_pill_btn(btn_clr, COL_CARD);
    lv_obj_set_style_border_width(btn_clr, 1, 0);
    lv_obj_set_style_border_color(btn_clr, COL_BORDER, 0);
    lv_obj_add_event_cb(btn_clr, on_touch_clear, LV_EVENT_CLICKED, NULL);
    lv_obj_t *l = lv_label_create(btn_clr);
    lv_label_set_text(l, "CLEAR");
    lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
    lv_obj_center(l);
}

/* =========================== Page 2: Audio & Mic ========================= */

static void on_btn_chime(lv_event_t *e)
{
    (void)e;
    bsp_audio_play_chime_async();
}

static void on_btn_rec_play(lv_event_t *e)
{
    (void)e;
    bsp_audio_record_and_replay_async(3000);
}

static void on_vol_changed(lv_event_t *e)
{
    lv_obj_t *sl = lv_event_get_target(e);
    int32_t v = lv_slider_get_value(sl);
    bsp_audio_set_volume((uint8_t)v);
    lv_label_set_text_fmt(s_lbl_vol, "VOL %ld%%", (long)v);
}

static void build_page_audio(lv_obj_t *parent)
{
    lv_obj_t *lbl_t = lv_label_create(parent);
    lv_label_set_text(lbl_t, "AUDIO & DUAL-MIC");
    lv_obj_set_style_text_font(lbl_t, &lv_font_montserrat_18, 0);
    lv_obj_set_style_text_color(lbl_t, COL_PURPLE, 0);
    lv_obj_align(lbl_t, LV_ALIGN_TOP_MID, 0, 56);

    s_lbl_audio_stat = lv_label_create(parent);
    lv_label_set_text(s_lbl_audio_stat, "ES8311 + ES7210 Ready");
    lv_obj_set_style_text_font(s_lbl_audio_stat, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_audio_stat, COL_MUTED, 0);
    lv_obj_align(s_lbl_audio_stat, LV_ALIGN_TOP_MID, 0, 84);

    /* Dual-Mic Live VU Bars */
    lv_obj_t *l1 = lv_label_create(parent);
    lv_label_set_text(l1, "MIC 1");
    lv_obj_set_style_text_font(l1, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(l1, COL_TEXT, 0);
    lv_obj_align(l1, LV_ALIGN_CENTER, -126, -78);

    s_bar_mic1 = lv_bar_create(parent);
    lv_obj_set_size(s_bar_mic1, 210, 18);
    lv_obj_align(s_bar_mic1, LV_ALIGN_CENTER, 24, -78);
    lv_bar_set_range(s_bar_mic1, 0, 100);
    lv_obj_set_style_bg_color(s_bar_mic1, COL_CARD, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bar_mic1, COL_GREEN, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_bar_mic1, 9, LV_PART_MAIN);
    lv_obj_set_style_radius(s_bar_mic1, 9, LV_PART_INDICATOR);

    lv_obj_t *l2 = lv_label_create(parent);
    lv_label_set_text(l2, "MIC 2");
    lv_obj_set_style_text_font(l2, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(l2, COL_TEXT, 0);
    lv_obj_align(l2, LV_ALIGN_CENTER, -126, -42);

    s_bar_mic2 = lv_bar_create(parent);
    lv_obj_set_size(s_bar_mic2, 210, 18);
    lv_obj_align(s_bar_mic2, LV_ALIGN_CENTER, 24, -42);
    lv_bar_set_range(s_bar_mic2, 0, 100);
    lv_obj_set_style_bg_color(s_bar_mic2, COL_CARD, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bar_mic2, COL_BLUE, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_bar_mic2, 9, LV_PART_MAIN);
    lv_obj_set_style_radius(s_bar_mic2, 9, LV_PART_INDICATOR);

    /* Action Buttons */
    lv_obj_t *btn_chime = lv_btn_create(parent);
    lv_obj_set_size(btn_chime, 134, 52);
    lv_obj_align(btn_chime, LV_ALIGN_CENTER, -76, 22);
    style_pill_btn(btn_chime, COL_ORANGE);
    lv_obj_add_event_cb(btn_chime, on_btn_chime, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lc = lv_label_create(btn_chime);
    lv_label_set_text(lc, "CHIME");
    lv_obj_set_style_text_font(lc, &lv_font_montserrat_16, 0);
    lv_obj_center(lc);

    lv_obj_t *btn_rec = lv_btn_create(parent);
    lv_obj_set_size(btn_rec, 144, 52);
    lv_obj_align(btn_rec, LV_ALIGN_CENTER, 76, 22);
    style_pill_btn(btn_rec, COL_PURPLE);
    lv_obj_add_event_cb(btn_rec, on_btn_rec_play, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lr = lv_label_create(btn_rec);
    lv_label_set_text(lr, "REC 3S PLAY");
    lv_obj_set_style_text_font(lr, &lv_font_montserrat_14, 0);
    lv_obj_center(lr);

    /* Volume Slider */
    s_lbl_vol = lv_label_create(parent);
    lv_label_set_text(s_lbl_vol, "VOL 80%");
    lv_obj_set_style_text_font(s_lbl_vol, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_vol, COL_TEXT, 0);
    lv_obj_align(s_lbl_vol, LV_ALIGN_CENTER, 0, 78);

    lv_obj_t *sl = lv_slider_create(parent);
    lv_obj_set_size(sl, 240, 14);
    lv_obj_align(sl, LV_ALIGN_CENTER, 0, 106);
    lv_slider_set_range(sl, 20, 100);
    lv_slider_set_value(sl, 80, LV_ANIM_OFF);
    lv_obj_clear_flag(sl, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_set_style_bg_color(sl, COL_CARD, LV_PART_MAIN);
    lv_obj_set_style_bg_color(sl, COL_ORANGE, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(sl, COL_TEXT, LV_PART_KNOB);
    lv_obj_add_event_cb(sl, on_vol_changed, LV_EVENT_VALUE_CHANGED, NULL);
}

/* =========================== Page 3: Display Test ======================== */

static void apply_disp_mode(int mode)
{
    static const struct { const char *name; uint32_t bg; uint32_t fg; bool show_grid; } modes[] = {
        { "ALIGN & BORDER", 0x000000, 0xF5F5F7, true  },
        { "PURE RED",       0xFF0000, 0xFFFFFF, false },
        { "PURE GREEN",     0x00FF00, 0x000000, false },
        { "PURE BLUE",      0x0000FF, 0xFFFFFF, false },
        { "PURE WHITE",     0xFFFFFF, 0x000000, false },
        { "PURE BLACK",     0x000000, 0x8E93A2, false },
    };
    int idx = mode % (int)(sizeof(modes) / sizeof(modes[0]));
    lv_obj_set_style_bg_color(s_disp_overlay, lv_color_hex(modes[idx].bg), 0);
    lv_label_set_text(s_lbl_disp_mode, modes[idx].name);
    lv_obj_set_style_text_color(s_lbl_disp_mode, lv_color_hex(modes[idx].fg), 0);

    if (modes[idx].show_grid) {
        lv_obj_clear_flag(s_disp_ring, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(s_disp_cross_h, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(s_disp_cross_v, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_disp_ring, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_disp_cross_h, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_disp_cross_v, LV_OBJ_FLAG_HIDDEN);
    }
}

static void on_disp_cycle(lv_event_t *e)
{
    (void)e;
    s_disp_mode = (s_disp_mode + 1) % 6;
    apply_disp_mode(s_disp_mode);
}

static void build_page_display(lv_obj_t *parent)
{
    s_disp_overlay = lv_obj_create(parent);
    lv_obj_set_size(s_disp_overlay, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_center(s_disp_overlay);
    lv_obj_set_style_border_width(s_disp_overlay, 0, 0);
    lv_obj_set_style_radius(s_disp_overlay, 0, 0);
    lv_obj_clear_flag(s_disp_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_disp_overlay, on_disp_cycle, LV_EVENT_CLICKED, NULL);

    s_disp_ring = lv_obj_create(s_disp_overlay);
    lv_obj_set_size(s_disp_ring, 464, 464);
    lv_obj_center(s_disp_ring);
    lv_obj_set_style_radius(s_disp_ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_disp_ring, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_disp_ring, 2, 0);
    lv_obj_set_style_border_color(s_disp_ring, COL_GREEN, 0);
    lv_obj_clear_flag(s_disp_ring, LV_OBJ_FLAG_CLICKABLE);

    s_disp_cross_h = lv_obj_create(s_disp_overlay);
    lv_obj_set_size(s_disp_cross_h, 460, 1);
    lv_obj_center(s_disp_cross_h);
    lv_obj_set_style_bg_color(s_disp_cross_h, COL_BORDER, 0);
    lv_obj_set_style_border_width(s_disp_cross_h, 0, 0);
    lv_obj_clear_flag(s_disp_cross_h, LV_OBJ_FLAG_CLICKABLE);

    s_disp_cross_v = lv_obj_create(s_disp_overlay);
    lv_obj_set_size(s_disp_cross_v, 1, 460);
    lv_obj_center(s_disp_cross_v);
    lv_obj_set_style_bg_color(s_disp_cross_v, COL_BORDER, 0);
    lv_obj_set_style_border_width(s_disp_cross_v, 0, 0);
    lv_obj_clear_flag(s_disp_cross_v, LV_OBJ_FLAG_CLICKABLE);

    s_lbl_disp_mode = lv_label_create(s_disp_overlay);
    lv_obj_set_style_text_font(s_lbl_disp_mode, &lv_font_montserrat_24, 0);
    lv_obj_align(s_lbl_disp_mode, LV_ALIGN_CENTER, 0, -16);

    lv_obj_t *hint = lv_label_create(s_disp_overlay);
    lv_label_set_text(hint, "Tap screen to cycle colors");
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(hint, COL_MUTED, 0);
    lv_obj_align(hint, LV_ALIGN_CENTER, 0, 20);

    apply_disp_mode(0);
}

/* =========================== Page 4: I2C & Wi-Fi ========================= */

static void format_i2c_label(void)
{
    char buf[256];
    snprintf(buf, sizeof(buf),
             "Onboard I2C (GPIO47/48):\n"
             "  0x15 CST820 : %s\n"
             "  0x18 ES8311 : %s\n"
             "  0x40 ES7210 : %s\n"
             "Expansion Slots:\n"
             "  0x44 IO %s | 0x5A LRA %s\n"
             "  0x6A IMU %s | 0x28 NFC %s",
             s_i2c_res.has_cst820 ? "OK" : "MISS",
             s_i2c_res.has_es8311 ? "OK" : "MISS",
             s_i2c_res.has_es7210 ? "OK" : "MISS",
             s_i2c_res.has_ioexp  ? "OK" : "--",
             s_i2c_res.has_haptic ? "OK" : "--",
             s_i2c_res.has_imu    ? "OK" : "--",
             s_i2c_res.has_nfc    ? "OK" : "--");
    lv_label_set_text(s_lbl_i2c_list, buf);
}

static void on_i2c_rescan(lv_event_t *e)
{
    (void)e;
    bsp_i2c_scan(&s_i2c_res);
    format_i2c_label();
}

static void wifi_scan_task(void *arg)
{
    (void)arg;
    static bool wifi_inited = false;

    if (!wifi_inited) {
        wifi_mode_t cur_mode;
        if (esp_wifi_get_mode(&cur_mode) == ESP_OK) {
            wifi_inited = true;
        }
    }
    if (!wifi_inited) {
        esp_netif_init();
        esp_err_t ev_err = esp_event_loop_create_default();
        if (ev_err == ESP_OK || ev_err == ESP_ERR_INVALID_STATE) {
            esp_netif_create_default_wifi_sta();
            wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
            if (esp_wifi_init(&cfg) == ESP_OK) {
                esp_wifi_set_mode(WIFI_MODE_STA);
                esp_wifi_start();
                wifi_inited = true;
            }
        }
    }

    if (!wifi_inited) {
        snprintf(s_wifi_summary, sizeof(s_wifi_summary), "Wi-Fi init failed!");
        s_wifi_scanning = false;
        vTaskDelete(NULL);
        return;
    }

    wifi_scan_config_t scan_cfg = { .show_hidden = false };
    if (esp_wifi_scan_start(&scan_cfg, true) == ESP_OK) {
        uint16_t ap_num = 0;
        esp_wifi_scan_get_ap_num(&ap_num);
        uint16_t fetch = ap_num > 4 ? 4 : ap_num;
        wifi_ap_record_t recs[4];
        if (fetch > 0 && esp_wifi_scan_get_ap_records(&fetch, recs) == ESP_OK) {
            snprintf(s_wifi_summary, sizeof(s_wifi_summary),
                     "Wi-Fi OK! Found %u APs\nTop: %.20s (%d dBm)",
                     (unsigned)ap_num, (const char *)recs[0].ssid, (int)recs[0].rssi);
            ESP_LOGI(TAG, "Wi-Fi scan OK: %u APs, strongest='%s' (%d dBm)",
                     (unsigned)ap_num, (const char *)recs[0].ssid, (int)recs[0].rssi);
        } else {
            snprintf(s_wifi_summary, sizeof(s_wifi_summary), "Wi-Fi OK! 0 APs nearby");
        }
    } else {
        snprintf(s_wifi_summary, sizeof(s_wifi_summary), "Wi-Fi scan failed");
    }

    s_wifi_scanning = false;
    vTaskDelete(NULL);
}

static void on_wifi_scan(lv_event_t *e)
{
    (void)e;
    if (s_wifi_scanning) return;
    s_wifi_scanning = true;
    snprintf(s_wifi_summary, sizeof(s_wifi_summary), "Scanning 2.4GHz Wi-Fi...");
    lv_label_set_text(s_lbl_wifi_res, s_wifi_summary);
    xTaskCreatePinnedToCore(wifi_scan_task, "wifi_scan", 4096, NULL, 3, NULL, 0);
}

static void build_page_bus_wifi(lv_obj_t *parent)
{
    lv_obj_t *lbl_t = lv_label_create(parent);
    lv_label_set_text(lbl_t, "I2C BUS & WI-FI RF");
    lv_obj_set_style_text_font(lbl_t, &lv_font_montserrat_18, 0);
    lv_obj_set_style_text_color(lbl_t, COL_GREEN, 0);
    lv_obj_align(lbl_t, LV_ALIGN_TOP_MID, 0, 50);

    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_set_size(card, 320, 146);
    lv_obj_align(card, LV_ALIGN_CENTER, 0, -44);
    lv_obj_set_style_bg_color(card, COL_CARD, 0);
    lv_obj_set_style_border_color(card, COL_BORDER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, 16, 0);
    lv_obj_set_style_pad_all(card, 10, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    s_lbl_i2c_list = lv_label_create(card);
    lv_obj_set_style_text_font(s_lbl_i2c_list, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_i2c_list, COL_TEXT, 0);
    lv_obj_align(s_lbl_i2c_list, LV_ALIGN_TOP_LEFT, 4, 0);
    format_i2c_label();

    s_lbl_wifi_res = lv_label_create(parent);
    lv_label_set_text(s_lbl_wifi_res, s_wifi_summary);
    lv_obj_set_style_text_font(s_lbl_wifi_res, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_wifi_res, COL_BLUE, 0);
    lv_obj_set_style_text_align(s_lbl_wifi_res, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_lbl_wifi_res, LV_ALIGN_CENTER, 0, 56);

    lv_obj_t *btn_i2c = lv_btn_create(parent);
    lv_obj_set_size(btn_i2c, 126, 40);
    lv_obj_align(btn_i2c, LV_ALIGN_CENTER, -70, 108);
    style_pill_btn(btn_i2c, COL_CARD);
    lv_obj_set_style_border_width(btn_i2c, 1, 0);
    lv_obj_set_style_border_color(btn_i2c, COL_BORDER, 0);
    lv_obj_add_event_cb(btn_i2c, on_i2c_rescan, LV_EVENT_CLICKED, NULL);
    lv_obj_t *li = lv_label_create(btn_i2c);
    lv_label_set_text(li, "RESCAN I2C");
    lv_obj_set_style_text_font(li, &lv_font_montserrat_14, 0);
    lv_obj_center(li);

    lv_obj_t *btn_wifi = lv_btn_create(parent);
    lv_obj_set_size(btn_wifi, 126, 40);
    lv_obj_align(btn_wifi, LV_ALIGN_CENTER, 70, 108);
    style_pill_btn(btn_wifi, COL_BLUE);
    lv_obj_add_event_cb(btn_wifi, on_wifi_scan, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lw = lv_label_create(btn_wifi);
    lv_label_set_text(lw, "WI-FI SCAN");
    lv_obj_set_style_text_font(lw, &lv_font_montserrat_14, 0);
    lv_obj_center(lw);
}

/* =========================== Page 5: 6-Axis IMU ========================== */

static void on_imu_zero_cal(lv_event_t *e)
{
    (void)e;
    s_ball_x = 0.0f;
    s_ball_y = 0.0f;
    s_ball_vx = 0.0f;
    s_ball_vy = 0.0f;
    bsp_imu_start_calibrate();
    if (s_lbl_imu_cal) {
        lv_label_set_text_static(s_lbl_imu_cal, "CALIBRATING...");
    }
}

static void build_page_imu(lv_obj_t *parent)
{
    /* Circular gravity ball arena */
    lv_obj_t *arena = lv_obj_create(parent);
    lv_obj_set_size(arena, 432, 432);
    lv_obj_center(arena);
    lv_obj_set_style_radius(arena, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(arena, lv_color_hex(0x07090D), 0);
    lv_obj_set_style_border_width(arena, 2, 0);
    lv_obj_set_style_border_color(arena, COL_BORDER, 0);
    lv_obj_clear_flag(arena, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    /* Inner reference ring */
    lv_obj_t *inner = lv_obj_create(arena);
    lv_obj_set_size(inner, 220, 220);
    lv_obj_center(inner);
    lv_obj_set_style_radius(inner, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(inner, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(inner, 1, 0);
    lv_obj_set_style_border_color(inner, lv_color_hex(0x1E232E), 0);
    lv_obj_clear_flag(inner, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *lbl_t = lv_label_create(parent);
    lv_label_set_text(lbl_t, "6-AXIS IMU & GYRO");
    lv_obj_set_style_text_font(lbl_t, &lv_font_montserrat_18, 0);
    lv_obj_set_style_text_color(lbl_t, COL_ORANGE, 0);
    lv_obj_align(lbl_t, LV_ALIGN_TOP_MID, 0, 48);

    s_lbl_imu_chip = lv_label_create(parent);
    bsp_imu_data_t d;
    bsp_imu_get_data(&d);
    if (d.ready) {
        lv_label_set_text_fmt(s_lbl_imu_chip, "%s @ 0x%02X (ID 0x%02X)",
                              d.chip_name, d.i2c_addr, d.who_am_i);
        lv_obj_set_style_text_color(s_lbl_imu_chip, COL_GREEN, 0);
    } else {
        lv_label_set_text(s_lbl_imu_chip, "No IMU found at 0x6A/0x6B");
        lv_obj_set_style_text_color(s_lbl_imu_chip, COL_RED, 0);
    }
    lv_obj_set_style_text_font(s_lbl_imu_chip, &lv_font_montserrat_14, 0);
    lv_obj_align(s_lbl_imu_chip, LV_ALIGN_TOP_MID, 0, 74);

    /* Telemetry card in center */
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_set_size(card, 304, 110);
    lv_obj_align(card, LV_ALIGN_CENTER, 0, -4);
    lv_obj_set_style_bg_color(card, COL_CARD, 0);
    lv_obj_set_style_border_color(card, COL_BORDER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, 18, 0);
    lv_obj_set_style_pad_all(card, 10, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    s_lbl_imu_acc = lv_label_create(card);
    lv_label_set_text(s_lbl_imu_acc, "ACC:  +0.00  +0.00  +0.00 g");
    lv_obj_set_style_text_font(s_lbl_imu_acc, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_imu_acc, COL_BLUE, 0);
    lv_obj_align(s_lbl_imu_acc, LV_ALIGN_TOP_MID, 0, 4);

    s_lbl_imu_gyr = lv_label_create(card);
    lv_label_set_text(s_lbl_imu_gyr, "GYR:    +0     +0     +0 dps");
    lv_obj_set_style_text_font(s_lbl_imu_gyr, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_imu_gyr, COL_PURPLE, 0);
    lv_obj_align(s_lbl_imu_gyr, LV_ALIGN_CENTER, 0, 0);

    s_lbl_imu_pose = lv_label_create(card);
    lv_label_set_text(s_lbl_imu_pose, "P:+0  R:+0  |  WAITING");
    lv_obj_set_style_text_font(s_lbl_imu_pose, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_lbl_imu_pose, COL_TEXT, 0);
    lv_obj_align(s_lbl_imu_pose, LV_ALIGN_BOTTOM_MID, 0, -4);

    /* One-tap Level & Zero Calibration Button (persisted in NVS!) */
    lv_obj_t *btn_cal = lv_btn_create(parent);
    lv_obj_set_size(btn_cal, 168, 38);
    lv_obj_align(btn_cal, LV_ALIGN_CENTER, 0, 88);
    style_pill_btn(btn_cal, COL_BLUE);
    lv_obj_add_event_cb(btn_cal, on_imu_zero_cal, LV_EVENT_CLICKED, NULL);

    s_lbl_imu_cal = lv_label_create(btn_cal);
    lv_label_set_text_static(s_lbl_imu_cal, d.calibrated ? "ZERO CAL (SAVED)" : "ZERO / LEVEL CAL");
    lv_obj_set_style_text_font(s_lbl_imu_cal, &lv_font_montserrat_14, 0);
    lv_obj_center(s_lbl_imu_cal);

    /* Glowing Gravity Ball rolling on top */
    s_imu_ball = lv_obj_create(parent);
    lv_obj_set_size(s_imu_ball, 28, 28);
    lv_obj_align(s_imu_ball, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_radius(s_imu_ball, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_imu_ball, COL_ORANGE, 0);
    lv_obj_set_style_border_width(s_imu_ball, 2, 0);
    lv_obj_set_style_border_color(s_imu_ball, COL_TEXT, 0);
    lv_obj_clear_flag(s_imu_ball, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
}

/* =========================== Page 6: NFC & RF Switch ===================== */

static void update_nfc_btn_styles(bsp_nfc_mode_t mode)
{
    const lv_color_t active_cols[4] = { COL_GREEN, COL_BLUE, COL_ORANGE, COL_PURPLE };
    for (int i = 0; i < 4; i++) {
        if (!s_btn_nfc[i]) continue;
        if ((int)mode == i) {
            lv_obj_set_style_bg_color(s_btn_nfc[i], active_cols[i], 0);
            lv_obj_set_style_border_width(s_btn_nfc[i], 0, 0);
        } else {
            lv_obj_set_style_bg_color(s_btn_nfc[i], COL_CARD, 0);
            lv_obj_set_style_border_width(s_btn_nfc[i], 1, 0);
            lv_obj_set_style_border_color(s_btn_nfc[i], COL_BORDER, 0);
        }
    }
}

static void on_nfc_mode_btn(lv_event_t *e)
{
    bsp_nfc_mode_t mode = (bsp_nfc_mode_t)(intptr_t)lv_event_get_user_data(e);
    bsp_nfc_set_mode(mode);
    update_nfc_btn_styles(mode);
}

static void build_page_nfc(lv_obj_t *parent)
{
    lv_obj_t *lbl_t = lv_label_create(parent);
    lv_label_set_text(lbl_t, "NFC & RF SWITCH");
    lv_obj_set_style_text_font(lbl_t, &lv_font_montserrat_18, 0);
    lv_obj_set_style_text_color(lbl_t, COL_GREEN, 0);
    lv_obj_align(lbl_t, LV_ALIGN_TOP_MID, 0, 52);

    /* 4 Mode Selector Pills: CARD 1 | CARD 2 | ACTIVE | CE */
    static const char *names[4] = { "CARD 1", "CARD 2", "ACTIVE", "CE" };
    const lv_coord_t xs[4] = { -126, -42, 42, 126 };
    for (int i = 0; i < 4; i++) {
        lv_obj_t *b = lv_btn_create(parent);
        lv_obj_set_size(b, 72, 44);
        lv_obj_align(b, LV_ALIGN_CENTER, xs[i], -104);
        style_pill_btn(b, COL_CARD);
        lv_obj_add_event_cb(b, on_nfc_mode_btn, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *lb = lv_label_create(b);
        lv_label_set_text(lb, names[i]);
        lv_obj_set_style_text_font(lb, &lv_font_montserrat_14, 0);
        lv_obj_center(lb);
        s_btn_nfc[i] = b;
    }
    update_nfc_btn_styles(BSP_NFC_MODE_CARD1);

    /* Diagnostic Card */
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_set_size(card, 336, 176);
    lv_obj_align(card, LV_ALIGN_CENTER, 0, 26);
    lv_obj_set_style_bg_color(card, COL_CARD, 0);
    lv_obj_set_style_border_color(card, COL_BORDER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, 20, 0);
    lv_obj_set_style_pad_all(card, 12, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    s_lbl_nfc_io = lv_label_create(card);
    lv_label_set_text(s_lbl_nfc_io, "IOExp: checking...");
    lv_obj_set_style_text_font(s_lbl_nfc_io, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_nfc_io, COL_MUTED, 0);
    lv_obj_align(s_lbl_nfc_io, LV_ALIGN_TOP_MID, 0, 2);

    s_lbl_nfc_stat = lv_label_create(card);
    lv_label_set_text(s_lbl_nfc_stat, "CARD 1 Active (Passive)");
    lv_obj_set_style_text_font(s_lbl_nfc_stat, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_lbl_nfc_stat, COL_GREEN, 0);
    lv_obj_set_style_text_align(s_lbl_nfc_stat, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(s_lbl_nfc_stat, 310);
    lv_obj_align(s_lbl_nfc_stat, LV_ALIGN_TOP_MID, 0, 32);

    s_lbl_nfc_uid = lv_label_create(card);
    lv_label_set_text(s_lbl_nfc_uid, "Tap phone or NFC card");
    lv_obj_set_style_text_font(s_lbl_nfc_uid, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s_lbl_nfc_uid, COL_TEXT, 0);
    lv_obj_align(s_lbl_nfc_uid, LV_ALIGN_CENTER, 0, 18);

    s_lbl_nfc_type = lv_label_create(card);
    lv_label_set_text(s_lbl_nfc_type, "Passive CUID ready");
    lv_obj_set_style_text_font(s_lbl_nfc_type, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_nfc_type, COL_BLUE, 0);
    lv_obj_align(s_lbl_nfc_type, LV_ALIGN_BOTTOM_MID, 0, -4);
}

/* =========================== Page 7: LRA Haptic (AW86927) ================ */

static const char *haptic_rail_str(bsp_haptic_rail_t r)
{
    switch (r) {
        case BSP_HAPTIC_RAIL_5V0: return "BST 5.0V";
        case BSP_HAPTIC_RAIL_5V5: return "BST 5.5V";
        case BSP_HAPTIC_RAIL_6V0: return "BST 6.0V";
        case BSP_HAPTIC_RAIL_6V5: return "BST 6.5V";
        default:                  return "BST 6.0V";
    }
}

static void refresh_haptic_controls(void)
{
    bsp_haptic_status_t hs;
    bsp_haptic_get_status(&hs);
    if (s_lbl_hap_freq) {
        lv_label_set_text_fmt(s_lbl_hap_freq, "%u Hz", (unsigned)hs.freq_hz);
    }
    if (s_lbl_hap_rail) {
        lv_label_set_text(s_lbl_hap_rail, haptic_rail_str(hs.rail));
    }
    if (s_lbl_hap_gain) {
        lv_label_set_text_fmt(s_lbl_hap_gain, "%u%%", (unsigned)hs.gain_pct);
    }
}

static void refresh_haptic_state(const bsp_haptic_status_t *hs)
{
    if (!s_lbl_hap_chip) return;
    if (!hs->chip_id) {
        lv_label_set_text(s_lbl_hap_chip, "AW86927 unavailable");
    } else {
        const char *state = hs->checking ? "Checking" : hs->fault_locked ? "Paused" :
                            hs->ready ? "Ready" : "Offline";
        lv_label_set_text_fmt(s_lbl_hap_chip, "%s | RL %u mOhm | INT %02X",
                              state, (unsigned)hs->rl_mohm, (unsigned)hs->last_sysint);
    }
    lv_obj_set_style_text_color(s_lbl_hap_chip, hs->checking ? COL_YELLOW :
                                hs->ready ? COL_GREEN : COL_RED, 0);
}

static void on_hap_recheck(lv_event_t *e)
{
    (void)e;
    esp_err_t err = bsp_haptic_recheck_async();
    if (s_lbl_hap_stat) lv_label_set_text(s_lbl_hap_stat, err == ESP_OK ?
                                          "Checking LRA..." : "Recheck only when paused");
}

static void on_hap_effect(lv_event_t *e)
{
    bsp_haptic_effect_t eff = (bsp_haptic_effect_t)(intptr_t)lv_event_get_user_data(e);
    bsp_haptic_play_async(eff);
}

static void on_hap_freq_step(lv_event_t *e)
{
    int delta = (int)(intptr_t)lv_event_get_user_data(e);
    bsp_haptic_status_t hs;
    bsp_haptic_get_status(&hs);
    int next = (int)hs.freq_hz + delta;
    if (next < 80) next = 80;
    if (next > 220) next = 220;
    bsp_haptic_set_freq((uint16_t)next);
    refresh_haptic_controls();
    /* Play a quick click so the user feels the frequency change immediately */
    bsp_haptic_play_async(BSP_HAPTIC_CLICK);
}

static void on_hap_rail_cycle(lv_event_t *e)
{
    (void)e;
    bsp_haptic_status_t hs;
    bsp_haptic_get_status(&hs);
    bsp_haptic_rail_t next = hs.rail == BSP_HAPTIC_RAIL_6V0 ? BSP_HAPTIC_RAIL_6V5 : BSP_HAPTIC_RAIL_6V0;
    bsp_haptic_set_rail(next);
    refresh_haptic_controls();
}

static void on_hap_f0_cal(lv_event_t *e)
{
    (void)e;
    /* Runs in a background task; keep the device flat on a table and
     * don't tap anything until the status line reports the result. */
    if (bsp_haptic_calibrate_f0_async() == ESP_OK) {
        if (s_lbl_hap_stat) {
            lv_label_set_text(s_lbl_hap_stat, "F0 calibrating... keep flat");
        }
    } else {
        refresh_haptic_controls();
    }
}

static void on_hap_gain_cycle(lv_event_t *e)
{
    (void)e;
    static const uint8_t gains[] = { 30, 50, 65, 80, 100 };
    bsp_haptic_status_t hs;
    bsp_haptic_get_status(&hs);
    uint8_t next = gains[0];
    for (size_t i = 0; i < sizeof(gains); i++) {
        if (hs.gain_pct < gains[i]) {
            next = gains[i];
            break;
        }
    }
    bsp_haptic_set_gain(next);
    refresh_haptic_controls();
}

static void build_page_haptic(lv_obj_t *parent)
{
    lv_obj_t *lbl_t = lv_label_create(parent);
    lv_label_set_text(lbl_t, "LRA HAPTIC");
    lv_obj_set_style_text_font(lbl_t, &lv_font_montserrat_18, 0);
    lv_obj_set_style_text_color(lbl_t, COL_ORANGE, 0);
    lv_obj_align(lbl_t, LV_ALIGN_TOP_MID, 0, 32);

    bsp_haptic_status_t hs;
    bsp_haptic_get_status(&hs);

    s_lbl_hap_chip = lv_label_create(parent);
    refresh_haptic_state(&hs);
    lv_obj_set_style_text_font(s_lbl_hap_chip, &lv_font_montserrat_14, 0);
    lv_obj_align(s_lbl_hap_chip, LV_ALIGN_TOP_MID, 0, 60);

    /* Row 1: CLICK | DOUBLE | TICK */
    static const char *r1_txt[3] = { "CLICK", "DOUBLE", "TICK" };
    const lv_color_t r1_col[3] = { COL_ORANGE, COL_BLUE, COL_PURPLE };
    const bsp_haptic_effect_t r1_eff[3] = { BSP_HAPTIC_CLICK, BSP_HAPTIC_DOUBLE, BSP_HAPTIC_TICK };
    const lv_coord_t r1_x[3] = { -114, 0, 114 };
    for (int i = 0; i < 3; i++) {
        lv_obj_t *b = lv_btn_create(parent);
        lv_obj_set_size(b, 102, 46);
        lv_obj_align(b, LV_ALIGN_CENTER, r1_x[i], -115);
        style_pill_btn(b, r1_col[i]);
        lv_obj_add_event_cb(b, on_hap_effect, LV_EVENT_CLICKED, (void *)(intptr_t)r1_eff[i]);
        lv_obj_t *lb = lv_label_create(b);
        lv_label_set_text(lb, r1_txt[i]);
        lv_obj_set_style_text_font(lb, &lv_font_montserrat_14, 0);
        lv_obj_center(lb);
    }

    /* Row 2: THUMP | BUZZ 250ms (Resonance Sweep) */
    lv_obj_t *b_thump = lv_btn_create(parent);
    lv_obj_set_size(b_thump, 146, 46);
    lv_obj_align(b_thump, LV_ALIGN_CENTER, -82, -61);
    style_pill_btn(b_thump, COL_GREEN);
    lv_obj_add_event_cb(b_thump, on_hap_effect, LV_EVENT_CLICKED, (void *)(intptr_t)BSP_HAPTIC_THUMP);
    lv_obj_t *lt = lv_label_create(b_thump);
    lv_label_set_text(lt, "THUMP");
    lv_obj_set_style_text_font(lt, &lv_font_montserrat_14, 0);
    lv_obj_center(lt);

    lv_obj_t *b_buzz = lv_btn_create(parent);
    lv_obj_set_size(b_buzz, 166, 46);
    lv_obj_align(b_buzz, LV_ALIGN_CENTER, 82, -61);
    style_pill_btn(b_buzz, lv_color_hex(0x008080));
    lv_obj_add_event_cb(b_buzz, on_hap_effect, LV_EVENT_CLICKED, (void *)(intptr_t)BSP_HAPTIC_BUZZ);
    lv_obj_t *lbz = lv_label_create(b_buzz);
    lv_label_set_text(lbz, "BUZZ 250ms");
    lv_obj_set_style_text_font(lbz, &lv_font_montserrat_14, 0);
    lv_obj_center(lbz);

    /* Row 3: Frequency Tuner  [-10]  150 Hz  [+10] */
    lv_obj_t *b_fdec = lv_btn_create(parent);
    lv_obj_set_size(b_fdec, 64, 40);
    lv_obj_align(b_fdec, LV_ALIGN_CENTER, -110, -9);
    style_pill_btn(b_fdec, COL_CARD);
    lv_obj_set_style_border_width(b_fdec, 1, 0);
    lv_obj_set_style_border_color(b_fdec, COL_BORDER, 0);
    lv_obj_add_event_cb(b_fdec, on_hap_freq_step, LV_EVENT_CLICKED, (void *)(intptr_t)-10);
    lv_obj_t *lfd = lv_label_create(b_fdec);
    lv_label_set_text(lfd, "-10");
    lv_obj_center(lfd);

    s_lbl_hap_freq = lv_label_create(parent);
    lv_label_set_text_fmt(s_lbl_hap_freq, "%u Hz", (unsigned)hs.freq_hz);
    lv_obj_set_style_text_font(s_lbl_hap_freq, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s_lbl_hap_freq, COL_YELLOW, 0);
    lv_obj_align(s_lbl_hap_freq, LV_ALIGN_CENTER, 0, -9);

    lv_obj_t *b_finc = lv_btn_create(parent);
    lv_obj_set_size(b_finc, 64, 40);
    lv_obj_align(b_finc, LV_ALIGN_CENTER, 110, -9);
    style_pill_btn(b_finc, COL_CARD);
    lv_obj_set_style_border_width(b_finc, 1, 0);
    lv_obj_set_style_border_color(b_finc, COL_BORDER, 0);
    lv_obj_add_event_cb(b_finc, on_hap_freq_step, LV_EVENT_CLICKED, (void *)(intptr_t)10);
    lv_obj_t *lfi = lv_label_create(b_finc);
    lv_label_set_text(lfi, "+10");
    lv_obj_center(lfi);

    /* Row 4: Rail Voltage | Gain % */
    lv_obj_t *b_rail = lv_btn_create(parent);
    lv_obj_set_size(b_rail, 134, 38);
    lv_obj_align(b_rail, LV_ALIGN_CENTER, -72, 38);
    style_pill_btn(b_rail, COL_CARD);
    lv_obj_set_style_border_width(b_rail, 1, 0);
    lv_obj_set_style_border_color(b_rail, COL_BLUE, 0);
    lv_obj_add_event_cb(b_rail, on_hap_rail_cycle, LV_EVENT_CLICKED, NULL);
    s_lbl_hap_rail = lv_label_create(b_rail);
    lv_label_set_text(s_lbl_hap_rail, haptic_rail_str(hs.rail));
    lv_obj_set_style_text_font(s_lbl_hap_rail, &lv_font_montserrat_14, 0);
    lv_obj_center(s_lbl_hap_rail);

    lv_obj_t *b_gain = lv_btn_create(parent);
    lv_obj_set_size(b_gain, 118, 38);
    lv_obj_align(b_gain, LV_ALIGN_CENTER, 72, 38);
    style_pill_btn(b_gain, COL_CARD);
    lv_obj_set_style_border_width(b_gain, 1, 0);
    lv_obj_set_style_border_color(b_gain, COL_ORANGE, 0);
    lv_obj_add_event_cb(b_gain, on_hap_gain_cycle, LV_EVENT_CLICKED, NULL);
    s_lbl_hap_gain = lv_label_create(b_gain);
    lv_label_set_text_fmt(s_lbl_hap_gain, "%u%%", (unsigned)hs.gain_pct);
    lv_obj_set_style_text_font(s_lbl_hap_gain, &lv_font_montserrat_14, 0);
    lv_obj_center(s_lbl_hap_gain);

    /* Footer: Play count & SYSINT status */
    s_lbl_hap_stat = lv_label_create(parent);
    lv_label_set_text(s_lbl_hap_stat, hs.status_msg);
    lv_obj_set_style_text_font(s_lbl_hap_stat, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_hap_stat, COL_MUTED, 0);
    lv_obj_set_width(s_lbl_hap_stat, 360);
    lv_obj_set_style_text_align(s_lbl_hap_stat, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_lbl_hap_stat, LV_ALIGN_CENTER, 0, 79);

    /* F0 auto-calibration (chip-native BEMF detection, 3x median, NVS saved) */
    lv_obj_t *b_f0 = lv_btn_create(parent);
    lv_obj_set_size(b_f0, 96, 40);
    lv_obj_align(b_f0, LV_ALIGN_CENTER, -59, 131);
    style_pill_btn(b_f0, COL_CARD);
    lv_obj_set_style_border_width(b_f0, 1, 0);
    lv_obj_set_style_border_color(b_f0, COL_GREEN, 0);
    lv_obj_add_event_cb(b_f0, on_hap_f0_cal, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lf0 = lv_label_create(b_f0);
    lv_label_set_text(lf0, "F0 CAL");
    lv_obj_set_style_text_font(lf0, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(lf0, COL_GREEN, 0);
    lv_obj_center(lf0);

    lv_obj_t *check = lv_btn_create(parent);
    lv_obj_set_size(check, 110, 40);
    lv_obj_align(check, LV_ALIGN_CENTER, 52, 131);
    style_pill_btn(check, COL_BLUE);
    lv_obj_add_event_cb(check, on_hap_recheck, LV_EVENT_CLICKED, NULL);
    lv_obj_t *label = lv_label_create(check);
    lv_label_set_text(label, "RECHECK");
    lv_obj_set_style_text_font(label, &lv_font_montserrat_14, 0);
    lv_obj_center(label);
}

/* =========================== Timers ====================================== */

static void anim_60fps_timer_cb(lv_timer_t *t)
{
    (void)t;
    /* Smooth 60FPS ring sweep on Dashboard */
    if (s_active_page == 0 && s_anim_ring) {
        s_ring_angle = (uint16_t)((s_ring_angle + 4) % 360);
        lv_arc_set_angles(s_anim_ring, s_ring_angle, (uint16_t)((s_ring_angle + 75) % 360));
    }

    /* Responsive live VU meters on Audio page (diff-checked, zero 60Hz heap/style churn!) */
    if (s_active_page == 2) {
        static uint8_t last_m1 = 255, last_m2 = 255;
        static int last_stat_key = -1;

        bsp_audio_status_t st;
        bsp_audio_get_status(&st);
        if (st.mic1_level != last_m1) {
            last_m1 = st.mic1_level;
            lv_bar_set_value(s_bar_mic1, st.mic1_level, LV_ANIM_OFF);
        }
        if (st.mic2_level != last_m2) {
            last_m2 = st.mic2_level;
            lv_bar_set_value(s_bar_mic2, st.mic2_level, LV_ANIM_OFF);
        }

        int stat_key = (!st.speaker_ready || !st.mic_ready) ? 99 : (int)st.state;
        if (stat_key != last_stat_key) {
            last_stat_key = stat_key;
            const char *txt = "ES8311 + ES7210 Ready";
            lv_color_t col = COL_MUTED;
            if (stat_key == 99) {
                txt = "Codec init incomplete!";
                col = COL_RED;
            } else if (st.state == BSP_AUDIO_STATE_PLAYING_CHIME) {
                txt = "Playing Test Chime...";
                col = COL_ORANGE;
            } else if (st.state == BSP_AUDIO_STATE_RECORDING) {
                txt = "Recording 3s (Speak now)...";
                col = COL_RED;
            } else if (st.state == BSP_AUDIO_STATE_PLAYING_REC) {
                txt = "Replaying Recording...";
                col = COL_GREEN;
            }
            lv_label_set_text_static(s_lbl_audio_stat, txt);
            lv_obj_set_style_text_color(s_lbl_audio_stat, col, 0);
        }
    }
    /* 60FPS Gravity Ball physics on IMU page with static rolling friction deadzone */
    if (s_active_page == 5 && s_imu_ball) {
        bsp_imu_data_t d;
        bsp_imu_get_data(&d);
        if (d.ready && !d.calibrating) {
            /* Ignore tiny <0.025g (~1.4 deg) tilt so ball stays 100% still when flat */
            float fx = (fabsf(d.ax) < 0.025f) ? 0.0f : (d.ax - copysignf(0.025f, d.ax));
            float fy = (fabsf(d.ay) < 0.025f) ? 0.0f : (d.ay - copysignf(0.025f, d.ay));

            s_ball_vx = (s_ball_vx + fx * 1.8f) * 0.90f;
            s_ball_vy = (s_ball_vy + fy * 1.8f) * 0.90f;
            if (fabsf(s_ball_vx) < 0.08f && fx == 0.0f) s_ball_vx = 0.0f;
            if (fabsf(s_ball_vy) < 0.08f && fy == 0.0f) s_ball_vy = 0.0f;

            s_ball_x += s_ball_vx;
            s_ball_y += s_ball_vy;
            float dist = sqrtf(s_ball_x * s_ball_x + s_ball_y * s_ball_y);
            const float max_r = 194.0f;
            if (dist > max_r && dist > 0.001f) {
                float nx = s_ball_x / dist;
                float ny = s_ball_y / dist;
                s_ball_x = nx * max_r;
                s_ball_y = ny * max_r;
                float vn = s_ball_vx * nx + s_ball_vy * ny;
                if (vn > 0.0f) {
                    s_ball_vx -= 1.55f * vn * nx;
                    s_ball_vy -= 1.55f * vn * ny;
                }
            }
            static lv_coord_t last_bx = 9999, last_by = 9999;
            lv_coord_t bx = (lv_coord_t)s_ball_x;
            lv_coord_t by = (lv_coord_t)s_ball_y;
            if (bx != last_bx || by != last_by) {
                last_bx = bx;
                last_by = by;
                lv_obj_align(s_imu_ball, LV_ALIGN_CENTER, bx, by);
            }
        }
    }
}

static void telemetry_timer_cb(lv_timer_t *t)
{
    (void)t;
    static uint32_t tick_cnt = 0;
    tick_cnt++;

    size_t sram_kb = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024;
    size_t psram_kb = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024;
    bsp_display_stats_t dstats;
    bsp_display_get_stats(&dstats);

    /* Only redraw Page 0 labels while Page 0 is visible */
    if (s_active_page == 0) {
        lv_label_set_text_fmt(s_lbl_fps, "%lu FPS", (unsigned long)dstats.fps);
        lv_label_set_text_fmt(s_lbl_frametime, "QSPI 80MHz | %lu.%lu ms",
                              (unsigned long)(dstats.last_frame_us / 1000),
                              (unsigned long)((dstats.last_frame_us % 1000) / 100));

        bsp_battery_info_t bat = {0};
        if (bsp_power_read_battery(&bat) == ESP_OK) {
            lv_label_set_text_fmt(s_lbl_bat, "BAT: %d.%02dV (%u%%) %s",
                                  bat.voltage_mv / 1000, (bat.voltage_mv % 1000) / 10,
                                  (unsigned)bat.percent, bat.charging ? "CHG" : "DIS");
            lv_obj_set_style_text_color(s_lbl_bat, bat.charging ? COL_YELLOW : COL_GREEN, 0);
        }

        lv_label_set_text_fmt(s_lbl_boot, "BOOT: %lu (%s)",
                              (unsigned long)bsp_power_boot_get_press_count(),
                              bsp_power_boot_is_pressed() ? "DOWN" : "UP");

        lv_label_set_text_fmt(s_lbl_mem, "SRAM:%uK  PSRAM:%uK",
                              (unsigned)sram_kb, (unsigned)psram_kb);
    }

    /* Refresh Wi-Fi result text if on Page 4 */
    if (s_active_page == 4) {
        lv_label_set_text(s_lbl_wifi_res, s_wifi_summary);
    }

    /* Refresh IMU numbers at 4Hz if on Page 5 */
    if (s_active_page == 5) {
        bsp_imu_data_t d;
        bsp_imu_get_data(&d);
        if (d.ready) {
            lv_label_set_text_fmt(s_lbl_imu_acc, "ACC: %+.2f %+.2f %+.2f g",
                                  d.ax, d.ay, d.az);
            lv_label_set_text_fmt(s_lbl_imu_gyr, "GYR: %+4d %+4d %+4d dps",
                                  (int)d.gx, (int)d.gy, (int)d.gz);
            const char *pose = d.calibrating ? "CALIBRATING" :
                               (d.shaking ? "SHAKE!" : (d.face_down ? "FACE DOWN" : "FACE UP"));
            lv_label_set_text_fmt(s_lbl_imu_pose, "P:%+3d R:%+3d | %s",
                                  (int)d.pitch, (int)d.roll, pose);
            lv_obj_set_style_text_color(s_lbl_imu_pose,
                                        d.calibrating ? COL_YELLOW :
                                        (d.shaking ? COL_ORANGE : (d.face_down ? COL_PURPLE : COL_GREEN)), 0);
            if (s_lbl_imu_cal) {
                static int last_cal_st = -1;
                int cal_st = d.calibrating ? 2 : (d.calibrated ? 1 : 0);
                if (cal_st != last_cal_st) {
                    last_cal_st = cal_st;
                    lv_label_set_text_static(s_lbl_imu_cal,
                                             cal_st == 2 ? "CALIBRATING..." :
                                             (cal_st == 1 ? "ZERO CAL (SAVED)" : "ZERO / LEVEL CAL"));
                }
            }
        }
    }

    /* Refresh NFC & IO Expander telemetry at 4Hz if on Page 6 */
    if (s_active_page == 6) {
        bsp_ioexp_status_t io;
        if (bsp_ioexp_read_status(&io) == ESP_OK) {
            lv_label_set_text_fmt(s_lbl_nfc_io, "IO 0x%02X OUT:%02X | K:%d H:%d C:%d",
                                  io.i2c_addr, io.out_reg,
                                  io.key_side_pressed ? 1 : 0,
                                  io.hall_docked ? 1 : 0,
                                  io.mag_charging ? 1 : 0);
        } else {
            lv_label_set_text_static(s_lbl_nfc_io, "IOExp 0x44 not connected");
        }

        bsp_nfc_status_t ns;
        bsp_nfc_get_status(&ns);
        update_nfc_btn_styles(ns.mode);
        lv_label_set_text(s_lbl_nfc_stat, ns.status_msg);
        lv_color_t scol = COL_GREEN;
        if (ns.state == BSP_NFC_STATE_NO_CHIP || ns.state == BSP_NFC_STATE_NCI_ERROR) {
            scol = COL_RED;
        } else if (ns.state == BSP_NFC_STATE_SCANNING || ns.state == BSP_NFC_STATE_STARTING) {
            scol = COL_ORANGE;
        } else if (ns.state == BSP_NFC_STATE_CARD_FOUND) {
            scol = COL_GREEN;
        } else if (ns.mode == BSP_NFC_MODE_CARD2) {
            scol = COL_BLUE;
        }
        lv_obj_set_style_text_color(s_lbl_nfc_stat, scol, 0);

        if (ns.mode == BSP_NFC_MODE_ACTIVE) {
            if (ns.card_present && ns.uid_len > 0) {
                char ubuf[40] = {0};
                int pos = 0;
                for (int i = 0; i < ns.uid_len && pos < (int)sizeof(ubuf) - 4; i++) {
                    pos += snprintf(ubuf + pos, sizeof(ubuf) - (size_t)pos,
                                    (i == 0) ? "%02X" : ":%02X", ns.uid[i]);
                }
                lv_label_set_text(s_lbl_nfc_uid, ubuf);
                lv_label_set_text_fmt(s_lbl_nfc_type, "%s | SAK %02X", ns.card_type, ns.sak);
            } else {
                lv_label_set_text_static(s_lbl_nfc_uid, "Waiting for tag...");
                if (ns.self_test_done) {
                    lv_label_set_text_fmt(s_lbl_nfc_type, "TXLDO:%02X/%u | AGC:%02X/%u",
                                          ns.txldo_status, (unsigned)ns.txldo_val,
                                          ns.agc_status, (unsigned)ns.agc_val);
                } else {
                    lv_label_set_text_fmt(s_lbl_nfc_type, "PN7160 0x28: %s | IRQ:%d",
                                          ns.pn7160_ack ? "ACK OK" : "NACK",
                                          ns.irq_pin_seen_high ? 1 : 0);
                }
            }
        } else if (ns.mode == BSP_NFC_MODE_CE) {
            if (ns.ce_active) {
                lv_label_set_text_fmt(s_lbl_nfc_uid, "PHONE TAPPED #%lu",
                                      (unsigned long)ns.ce_tap_count);
            } else {
                lv_label_set_text_static(s_lbl_nfc_uid, "CE Listen: tap phone");
            }
            if (ns.ce_ndef_read) {
                lv_label_set_text_fmt(s_lbl_nfc_type, "NDEF URL sent | taps #%lu",
                                      (unsigned long)ns.ce_tap_count);
            } else {
                lv_label_set_text_static(s_lbl_nfc_type, "NDEF: weixin://dl/chat");
            }
        } else {
            lv_label_set_text_static(s_lbl_nfc_uid,
                                     ns.mode == BSP_NFC_MODE_CARD1 ? "CUID CARD 1 ON" : "CUID CARD 2 ON");
            lv_label_set_text_static(s_lbl_nfc_type, "Tap phone NFC / door reader");
        }
    }

    /* Refresh LRA Haptic telemetry at 4Hz if on Page 7 */
    if (s_active_page == 7) {
        bsp_haptic_status_t hs;
        bsp_haptic_get_status(&hs);
        /* Also refresh the frequency label: F0 calibration runs in a
         * background task and changes freq_hz without a button tap. */
        refresh_haptic_controls();
        refresh_haptic_state(&hs);
        if (s_lbl_hap_stat) {
            lv_label_set_text(s_lbl_hap_stat, hs.status_msg);
            lv_obj_set_style_text_color(s_lbl_hap_stat,
                                        (hs.fault_locked || (hs.last_sysint & 0xA6)) ? COL_RED :
                                        (hs.ready ? COL_GREEN : COL_MUTED), 0);
        }
    }

    /* Periodic 2s heartbeat to USB serial for live diagnostics */
    if ((tick_cnt % 8) == 0) {
        bsp_audio_status_t ast;
        bsp_audio_get_status(&ast);
        bsp_nfc_status_t nst;
        bsp_nfc_get_status(&nst);
        ESP_LOGI(TAG, "[HB] page=%d fps=%lu sram=%uK psram=%uK nfc=(m=%d st=%d ack=%d msg='%s')",
                 s_active_page, (unsigned long)dstats.fps,
                 (unsigned)sram_kb, (unsigned)psram_kb,
                 (int)nst.mode, (int)nst.state, (int)nst.pn7160_ack, nst.status_msg);
    }
}

/* =========================== Public Entry ================================ */

void hw_diag_ui_create(const bsp_i2c_scan_result_t *initial_i2c)
{
    if (initial_i2c) {
        s_i2c_res = *initial_i2c;
    }

    lv_obj_t *scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, COL_BG, 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    /* Horizontal 5-page swipeable TileView */
    s_tileview = lv_tileview_create(scr);
    lv_obj_set_size(s_tileview, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_center(s_tileview);
    lv_obj_set_style_bg_color(s_tileview, COL_BG, 0);
    lv_obj_set_style_bg_opa(s_tileview, LV_OPA_COVER, 0);
    lv_obj_set_scrollbar_mode(s_tileview, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(s_tileview, on_tile_changed, LV_EVENT_VALUE_CHANGED, NULL);

    for (int i = 0; i < PAGE_COUNT; i++) {
        s_tiles[i] = lv_tileview_add_tile(s_tileview, (uint8_t)i, 0, LV_DIR_LEFT | LV_DIR_RIGHT);
        lv_obj_set_style_bg_color(s_tiles[i], COL_BG, 0);
        lv_obj_set_style_bg_opa(s_tiles[i], LV_OPA_COVER, 0);
        lv_obj_clear_flag(s_tiles[i], LV_OBJ_FLAG_SCROLLABLE);
    }

    build_page_dashboard(s_tiles[0]);
    build_page_touch(s_tiles[1]);
    build_page_audio(s_tiles[2]);
    build_page_display(s_tiles[3]);
    build_page_bus_wifi(s_tiles[4]);
    build_page_imu(s_tiles[5]);
    build_page_nfc(s_tiles[6]);
    build_page_haptic(s_tiles[7]);

    /* Floating Bottom Navigation Overlay: [<]  ● ○ ○ ○ ○ ○ ○ ○  [>] (opaque for faster swipe!) */
    lv_obj_t *nav = lv_obj_create(scr);
    s_nav_overlay = nav;
    lv_obj_set_size(nav, 244, 40);
    lv_obj_align(nav, LV_ALIGN_BOTTOM_MID, 0, -24);
    lv_obj_set_style_bg_color(nav, lv_color_hex(0x12151C), 0);
    lv_obj_set_style_bg_opa(nav, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(nav, 1, 0);
    lv_obj_set_style_border_color(nav, COL_BORDER, 0);
    lv_obj_set_style_radius(nav, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_all(nav, 4, 0);
    lv_obj_clear_flag(nav, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *btn_prev = lv_btn_create(nav);
    lv_obj_set_size(btn_prev, 32, 30);
    lv_obj_align(btn_prev, LV_ALIGN_LEFT_MID, 2, 0);
    style_pill_btn(btn_prev, COL_CARD);
    lv_obj_add_event_cb(btn_prev, on_nav_btn, LV_EVENT_CLICKED, (void *)(intptr_t)-1);
    lv_obj_t *lp = lv_label_create(btn_prev);
    lv_label_set_text(lp, "<");
    lv_obj_center(lp);

    lv_obj_t *btn_next = lv_btn_create(nav);
    lv_obj_set_size(btn_next, 32, 30);
    lv_obj_align(btn_next, LV_ALIGN_RIGHT_MID, -2, 0);
    style_pill_btn(btn_next, COL_CARD);
    lv_obj_add_event_cb(btn_next, on_nav_btn, LV_EVENT_CLICKED, (void *)(intptr_t)1);
    lv_obj_t *ln = lv_label_create(btn_next);
    lv_label_set_text(ln, ">");
    lv_obj_center(ln);

    lv_obj_t *dot_row = lv_obj_create(nav);
    lv_obj_set_size(dot_row, 152, 16);
    lv_obj_center(dot_row);
    lv_obj_set_style_bg_opa(dot_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(dot_row, 0, 0);
    lv_obj_set_style_pad_all(dot_row, 0, 0);
    lv_obj_set_flex_flow(dot_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(dot_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(dot_row, 6, 0);
    lv_obj_clear_flag(dot_row, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    for (int i = 0; i < PAGE_COUNT; i++) {
        lv_obj_t *dot = lv_obj_create(dot_row);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(dot, 0, 0);
        lv_obj_clear_flag(dot, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        s_page_dots[i] = dot;
    }
    update_page_dots(0);

    /* 60Hz animation & VU timer + 250ms telemetry timer */
    s_anim_timer = lv_timer_create(anim_60fps_timer_cb, 16, NULL);
    s_telemetry_timer = lv_timer_create(telemetry_timer_cb, 250, NULL);
}

/* Destroy the diagnostic UI so the consumer UI can take the screen back.
 * Timers first (they are the only other writers of these objects), then
 * the nav overlay and the tileview (all page widgets are its children and
 * are freed with it). Cached pointers are cleared so a stale callback can
 * never touch a freed object. Safe to call when not created (no-op). */
void hw_diag_ui_destroy(void)
{
    if (s_anim_timer) { lv_timer_del(s_anim_timer); s_anim_timer = NULL; }
    if (s_telemetry_timer) { lv_timer_del(s_telemetry_timer); s_telemetry_timer = NULL; }
    if (s_nav_overlay) { lv_obj_del(s_nav_overlay); s_nav_overlay = NULL; }
    if (s_tileview) { lv_obj_del(s_tileview); s_tileview = NULL; }
    for (int i = 0; i < PAGE_COUNT; i++) {
        s_tiles[i] = NULL;
        s_page_dots[i] = NULL;
    }
    s_active_page = 0;
    s_anim_ring = NULL; s_lbl_fps = NULL; s_lbl_frametime = NULL;
    s_lbl_bat = NULL; s_lbl_boot = NULL; s_lbl_mem = NULL; s_lbl_bl = NULL;
    s_btn_led = NULL; s_lbl_led = NULL; s_ring_angle = 0;
    s_lbl_tp_info = NULL; s_tp_cursor = NULL;
    for (int i = 0; i < TRAIL_POOL_LEN; i++) s_trail_dots[i] = NULL;
    s_trail_head = 0;
    s_bar_mic1 = NULL; s_bar_mic2 = NULL; s_lbl_audio_stat = NULL; s_lbl_vol = NULL;
    s_disp_overlay = NULL; s_disp_ring = NULL; s_disp_cross_h = NULL;
    s_disp_cross_v = NULL; s_lbl_disp_mode = NULL; s_disp_mode = 0;
    s_lbl_i2c_list = NULL; s_lbl_wifi_res = NULL;
    s_lbl_imu_chip = NULL; s_lbl_imu_acc = NULL; s_lbl_imu_gyr = NULL;
    s_lbl_imu_pose = NULL; s_lbl_imu_cal = NULL; s_imu_ball = NULL;
    s_ball_x = 0.0f; s_ball_y = 0.0f; s_ball_vx = 0.0f; s_ball_vy = 0.0f;
    for (int i = 0; i < 4; i++) s_btn_nfc[i] = NULL;
    s_lbl_nfc_io = NULL; s_lbl_nfc_stat = NULL; s_lbl_nfc_uid = NULL; s_lbl_nfc_type = NULL;
    s_lbl_hap_chip = NULL; s_lbl_hap_stat = NULL; s_lbl_hap_freq = NULL;
    s_lbl_hap_rail = NULL; s_lbl_hap_gain = NULL;
    ESP_LOGI(TAG, "hw_diag_ui destroyed");
}
