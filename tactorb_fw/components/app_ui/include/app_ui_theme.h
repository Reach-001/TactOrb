#pragma once

/**
 * TactOrb app-UI theme tokens — Soft Orb UI (Digital Pastel).
 *
 * Source of truth: docs/ui/UI_SPEC_V1.md §2 (TactOrb OS · Soft Orb UI
 * Implementation Spec V1.0) + docs/ui/SOFT_ORB_UI.md (global constraint).
 *
 * Visual language = Google Material 3 Expressive (Soft Geometry),
 * interaction = Apple watchOS, haptics = Apple Taptic Engine.
 *
 * Rule: widgets use these tokens by ROLE, never a hardcoded hex.
 * Switching light/dark = swapping this table.
 * Dark is the default (AMOLED pure black saves power).
 *
 * Font sizes (spec §2 type scale 128/80/38/30/24):
 * the built-in Montserrat set only has 14/16/18/20/24/32/48. The large
 * display fonts are custom exports (Montserrat SemiBold, digits + ':' +
 * '-', lv_font_conv): 132px for V3 Soft Type face time, 116px for V3
 * Arc Dial face time. They match the V3 HTML demo (132px / 116px,
 * weight 650). Orbit Type uses 124px digits for the horizontal time layout.
 */

#include "lvgl.h"
#include <stdbool.h>

/* Custom display fonts (Montserrat SemiBold), defined in
 * src/lv_font_montserrat_132.c / lv_font_montserrat_116.c. Declared here
 * so pages can use them. */
LV_FONT_DECLARE(tactorb_cn24);
LV_FONT_DECLARE(tactorb_cn20);
LV_FONT_DECLARE(tactorb_cn32);

/* Chinese type scale (3 levels): page title / body & buttons / caption & status. */
#define UI_FONT_CN_TITLE   (&tactorb_cn32)
#define UI_FONT_CN_BODY    (&tactorb_cn24)
#define UI_FONT_CN_CAPTION (&tactorb_cn20)

/* Unfinished features (AI shell, tools menu, unfinished toys)
 * are hidden from menus unless this is set to 1. */
#ifndef TACTORB_SHOW_WIP
#define TACTORB_SHOW_WIP 0
#endif
LV_FONT_DECLARE(lv_font_montserrat_124);
LV_FONT_DECLARE(lv_font_montserrat_132);
LV_FONT_DECLARE(lv_font_montserrat_116);

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    lv_color_t bg;          /* AMOLED background (#000000 dark) */
    lv_color_t surface;     /* neutral container (#292833 dark) */
    lv_color_t surface_dim; /* soft black container (#111116 dark) */
    lv_color_t label;       /* primary text (#F3EFFA dark) */
    lv_color_t muted;       /* secondary text (#ADA8B8 dark) */
    lv_color_t accent;      /* main accent = soft lavender #C8B9F4 */
    lv_color_t on_accent;   /* dark text on lavender #30264D */
    lv_color_t blue;        /* powder blue #B8DBF5 */
    lv_color_t on_blue;     /* dark text on blue #203747 */
    lv_color_t green;       /* sage green #D4E5B6 */
    lv_color_t on_green;    /* dark text on green #2F4021 */
    lv_color_t yellow;      /* butter yellow #F6DEA2 */
    lv_color_t on_yellow;   /* dark text on yellow #493B14 */
    lv_color_t pink;        /* pastel pink #F3C2D8 */
    lv_color_t on_pink;     /* dark text on pink #4A293B */
    lv_color_t error;       /* error #FFB4AB */
    lv_color_t on_error;    /* dark text on error #601410 */
    lv_color_t separator;   /* separator / border */
} app_ui_theme_t;

extern const app_ui_theme_t app_ui_theme_light;
extern const app_ui_theme_t app_ui_theme_dark;

static inline const app_ui_theme_t *app_ui_theme_get(bool dark)
{
    return dark ? &app_ui_theme_dark : &app_ui_theme_light;
}

/* Font scale (spec §2: 128/80/38/30/24; mapped to available Montserrat).
 * FONT_DISPLAY_132 is the 132px custom export for the V3 Soft Type face
 * time; FONT_DISPLAY_116 is the 116px export for the V3 Arc Dial face
 * time (both match the V3 HTML demo). */
#define UI_FONT_DISPLAY_132 (&lv_font_montserrat_132)
#define UI_FONT_DISPLAY_116 (&lv_font_montserrat_116)
#define UI_FONT_TIME   (&lv_font_montserrat_48)
#define UI_FONT_TITLE  (&lv_font_montserrat_32)
#define UI_FONT_BODY   (&lv_font_montserrat_24)
#define UI_FONT_AUX    (&lv_font_montserrat_20)
#define UI_FONT_SMALL  (&lv_font_montserrat_16)

/* Motion (spec §2, ms): press 80, recover 160, morph 220, transition 280. */
#define UI_MOTION_PRESS_MS      80
#define UI_MOTION_RECOVER_MS    160
#define UI_MOTION_MORPH_MS      220
#define UI_MOTION_TRANSITION_MS 280

#ifdef __cplusplus
}
#endif
