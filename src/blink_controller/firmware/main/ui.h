/* The display's screens (LVGL, landscape 1280x800).
 * SPDX-License-Identifier: MIT
 *
 *   Summary     2x2 camera tiles of 640x360 (still, name, last motion) and an 80 px status
 *               bar; a tap on the bar opens Status (technical approach 3.7); a tap on a tile
 *               opens live view (ui_live.c, live_session.c).
 *   Status      drive state, card, USB, Wi-Fi, hub, queue counts, last upload, the journal,
 *               and how to provision when that has not been done.
 *   Diagnostics firmware, reset and crash facts, memory, USB safety and SCSI counters, the
 *               write gate (must show 0 refused), decoder and FatFs counters.
 *
 * Every label is refreshed by one 1 s lv_timer from non-blocking status getters. Sizes are
 * written for 1280x800; bedside_clock's ui_common.c (4.3" pixel literals) is not used. */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Build the screens (takes the display lock). Safe mode starts on Status. */
void ui_init(bool safe_mode);

/* stills.c, with the display lock held: */
void ui_summary_relayout(void);          /* the set of tiles changed */
void ui_summary_tile_image(unsigned i);  /* tile i has a new picture */

/* A short message on the summary screen for ms milliseconds ("" or 0 hides it). Any task,
 * LVGL callbacks included (the lock is recursive); waits at most 500 ms for the lock. */
void ui_toast(const char *text, uint32_t ms);
/* The summary screen object (display lock held), for screens that return to it. */
lv_obj_t *ui_summary_screen(void);

/* Console "screen": hold the backlight at 0-100 % (touch does not change it), or -1 to go
 * back to the automatic day/night level. Applied by the 1 s timer. Not stored. Used for the
 * Wi-Fi A/B test (is the panel near the C6's antenna a noise source?). */
void ui_set_brightness_override(int percent);
int ui_brightness_override(void);

#ifdef __cplusplus
}
#endif
