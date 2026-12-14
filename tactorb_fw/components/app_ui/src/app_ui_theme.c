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

/* Dark (default) — TactOrb Ceramic OLED: Apple Precision Chassis x Google M3 Macaron.
 * Pure #000000 OLED canvas + anodized charcoal (#161618) surfaces + crisp white ink +
 * 4 curated warm ceramic macarons (Apricot, Pistachio Sage, Ceramic Sky, Mist Lavender). */
const app_ui_theme_t app_ui_theme_dark = {
    .bg          = LV_COLOR_MAKE(0x00, 0x00, 0x00), /* #000000 pure OLED black */
    .surface     = LV_COLOR_MAKE(0x16, 0x16, 0x18), /* #161618 Apple anodized dark ceramic */
    .surface_dim = LV_COLOR_MAKE(0x0E, 0x0E, 0x10), /* #0E0E10 deep recessed track */
    .label       = LV_COLOR_MAKE(0xFF, 0xFF, 0xFF), /* #FFFFFF crisp OLED white */
    .muted       = LV_COLOR_MAKE(0x8E, 0x8E, 0x93), /* #8E8E93 Apple secondaryLabel */
    .accent      = LV_COLOR_MAKE(0xF7, 0xC4, 0x88), /* #F7C488 Apricot Macaron (brand primary) */
    .on_accent   = LV_COLOR_MAKE(0x2A, 0x1A, 0x06), /* #2A1A06 deep espresso ink */
    .blue        = LV_COLOR_MAKE(0xB8, 0xDC, 0xF7), /* #B8DCF7 Ceramic Sky Macaron */
    .on_blue     = LV_COLOR_MAKE(0x14, 0x2A, 0x3E), /* #142A3E deep slate ink */
    .green       = LV_COLOR_MAKE(0xCF, 0xE4, 0xB4), /* #CFE4B4 Pistachio Sage Macaron */
    .on_green    = LV_COLOR_MAKE(0x1E, 0x2E, 0x14), /* #1E2E14 deep moss ink */
    .yellow      = LV_COLOR_MAKE(0xF7, 0xC4, 0x88), /* #F7C488 Apricot Amber Macaron */
    .on_yellow   = LV_COLOR_MAKE(0x2A, 0x1A, 0x06), /* #2A1A06 deep espresso ink */
    .pink        = LV_COLOR_MAKE(0xCF, 0xC2, 0xF5), /* #CFC2F5 Mist Lavender Macaron */
    .on_pink     = LV_COLOR_MAKE(0x24, 0x1B, 0x40), /* #241B40 deep plum ink */
    .error       = LV_COLOR_MAKE(0xFF, 0x69, 0x61), /* #FF6961 refined coral red */
    .on_error    = LV_COLOR_MAKE(0xFF, 0xFF, 0xFF), /* #FFFFFF */
    .separator   = LV_COLOR_MAKE(0x28, 0x28, 0x2C), /* #28282C hairline */
};
