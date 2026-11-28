/* SPDX-License-Identifier: MIT
 *
 * Spike S4: the 160 px LVGL control strip and the idle text in the video area.
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

void ui_strip_create(void);

/* Control task. Hand the video area to the decoder: the idle text is hidden and LVGL
 * finishes that repaint before this returns. From here until ui_video_end() nothing
 * LVGL owns may be invalidated left of x = 1120. */
void ui_video_begin(void);
/* Control task. Give the video area back: LVGL repaints the whole screen. */
void ui_video_end(void);

/* Any task: refresh the state lines and the button captions now. */
void ui_strip_update_controls(int quality, int fps, bool running);
/* Statistics task, once a second. */
void ui_strip_refresh(bool ui_stalled);
/* Which numbers the strip shows: 0 = last report period, 1 = totals. */
void ui_strip_next_page(void);

#ifdef __cplusplus
}
#endif
