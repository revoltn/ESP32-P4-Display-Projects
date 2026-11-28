/* Fallback-chained text fonts: built-in Montserrat (ASCII) in front, the generated accented-Latin
 * and Cyrillic supplement behind. See app_fonts.h.
 *
 * Provenance: adapted from src/bedside_clock/main/fonts/app_fonts.c (MIT, same author). */
#include "app_fonts.h"

lv_font_t app_font_16;
lv_font_t app_font_20;
lv_font_t app_font_28;

/* The built-ins are const, so chain via a copy. The copy keeps pointing at LVGL's static glyph
 * descriptor, which is all the glyph callbacks dereference. */
static void chain(lv_font_t *dst, const lv_font_t *primary, const lv_font_t *supplement)
{
    *dst = *primary;
    dst->fallback = supplement;
}

void app_fonts_init(void)
{
    chain(&app_font_16, &lv_font_montserrat_16, &montserrat_ext_16);
    chain(&app_font_20, &lv_font_montserrat_20, &montserrat_ext_20);
    chain(&app_font_28, &lv_font_montserrat_28, &montserrat_ext_28);
}
