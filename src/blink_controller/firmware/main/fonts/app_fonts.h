/* Text fonts for names that come from the hub (camera names, device name).
 *
 * Provenance: adapted from src/bedside_clock/main/fonts/app_fonts.h (MIT, same author): the
 * same fallback chain, 16/20/28 px only (no 14 px supplement).
 *
 * LVGL's built-in lv_font_montserrat_* cover ASCII only, so accented Latin ("Gärten") and
 * Cyrillic drew missing-glyph boxes. montserrat_ext_NN carry only Latin-1 Supplement, Latin
 * Extended-A and Cyrillic; app_font_NN is a copy of lv_font_montserrat_NN with .fallback set to
 * the matching supplement. Any label showing hub text uses &app_font_NN. app_fonts_init() runs
 * once before the first such label is created. */
#pragma once

#include "lvgl.h"

LV_FONT_DECLARE(montserrat_ext_16);
LV_FONT_DECLARE(montserrat_ext_20);
LV_FONT_DECLARE(montserrat_ext_28);

extern lv_font_t app_font_16;
extern lv_font_t app_font_20;
extern lv_font_t app_font_28;

void app_fonts_init(void);
