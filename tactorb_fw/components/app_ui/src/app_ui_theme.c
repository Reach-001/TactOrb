#include "app_ui_theme.h"

/* Light (day) — Soft Orb UI, Digital Pastel on a light base.
 * Note: the light theme is a first pass; the dark theme is the default
 * and the one the P0 shell uses. Light/dark auto-switch (7:00/19:00)
 * is still to be wired up. */
const app_ui_theme_t app_ui_theme_light = {
    .bg         = LV_COLOR_MAKE(0xF3, 0xEF, 0xFA), /* #F3EFFA */
    .surface    = LV_COLOR_MAKE(0xFF, 0xFF, 0xFF), /* #FFFFFF */
    .surface_dim = LV_COLOR_MAKE(0xE9, 0xE4, 0xF5), /* light lavender tint */
    .label      = LV_COLOR_MAKE(0x11, 0x11, 0x16), /* #111116 */
    .muted      = LV_COLOR_MAKE(0x5A, 0x58, 0x6E), /* muted */
    .accent     = LV_COLOR_MAKE(0x7A, 0x5C, 0xE8), /* deep lavender (contrast on light) */
    .on_accent  = LV_COLOR_MAKE(0xFF, 0xFF, 0xFF), /* white on deep lavender */
    .blue       = LV_COLOR_MAKE(0xB8, 0xDB, 0xF5), /* #B8DBF5 */
    .on_blue    = LV_COLOR_MAKE(0x20, 0x37, 0x47), /* #203747 */
    .green      = LV_COLOR_MAKE(0xD4, 0xE5, 0xB6), /* #D4E5B6 */
    .on_green   = LV_COLOR_MAKE(0x2F, 0x40, 0x21), /* #2F4021 */
    .yellow     = LV_COLOR_MAKE(0xF6, 0xDE, 0xA2), /* #F6DEA2 */
    .on_yellow  = LV_COLOR_MAKE(0x49, 0x3B, 0x14), /* #493B14 */
    .pink       = LV_COLOR_MAKE(0xF3, 0xC2, 0xD8), /* #F3C2D8 */
    .on_pink    = LV_COLOR_MAKE(0x4A, 0x29, 0x3B), /* #4A293B */
    .error      = LV_COLOR_MAKE(0xB3, 0x26, 0x1E), /* #B3261E */
    .on_error   = LV_COLOR_MAKE(0xFF, 0xFF, 0xFF), /* white on error */
    .separator  = LV_COLOR_MAKE(0xC6, 0xC6, 0xC8), /* #C6C6C8 */
};

/* Dark (night, default) — Soft Orb UI, Digital Pastel on AMOLED black.
 * Tokens match UI_SPEC_V1.md §2 exactly. */
const app_ui_theme_t app_ui_theme_dark = {
    .bg         = LV_COLOR_MAKE(0x00, 0x00, 0x00), /* #000000 (AMOLED pixels off) */
    .surface    = LV_COLOR_MAKE(0x29, 0x28, 0x33), /* #292833 */
    .surface_dim = LV_COLOR_MAKE(0x11, 0x11, 0x16), /* #111116 soft black */
    .label      = LV_COLOR_MAKE(0xF3, 0xEF, 0xFA), /* #F3EFFA */
    .muted      = LV_COLOR_MAKE(0xAD, 0xA8, 0xB8), /* #ADA8B8 */
    .accent     = LV_COLOR_MAKE(0xC8, 0xB9, 0xF4), /* #C8B9F4 soft lavender */
    .on_accent  = LV_COLOR_MAKE(0x30, 0x26, 0x4D), /* #30264D */
    .blue       = LV_COLOR_MAKE(0xB8, 0xDB, 0xF5), /* #B8DBF5 */
    .on_blue    = LV_COLOR_MAKE(0x20, 0x37, 0x47), /* #203747 */
    .green      = LV_COLOR_MAKE(0xD4, 0xE5, 0xB6), /* #D4E5B6 */
    .on_green   = LV_COLOR_MAKE(0x2F, 0x40, 0x21), /* #2F4021 */
    .yellow     = LV_COLOR_MAKE(0xF6, 0xDE, 0xA2), /* #F6DEA2 */
    .on_yellow  = LV_COLOR_MAKE(0x49, 0x3B, 0x14), /* #493B14 */
    .pink       = LV_COLOR_MAKE(0xF3, 0xC2, 0xD8), /* #F3C2D8 */
    .on_pink    = LV_COLOR_MAKE(0x4A, 0x29, 0x3B), /* #4A293B */
    .error      = LV_COLOR_MAKE(0xFF, 0xB4, 0xAB), /* #FFB4AB */
    .on_error   = LV_COLOR_MAKE(0x60, 0x14, 0x10), /* #601410 */
    .separator  = LV_COLOR_MAKE(0x38, 0x38, 0x3A), /* #38383A */
};
