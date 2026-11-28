/* The live view screen (technical approach 3.8): a 1120x800 video area on the left, which the
 * hardware decoder owns while frames flow, and a 160 px control strip on the right (camera name,
 * "Waking the camera..." or the countdown, picture and sound notes, volume, mute, Stop).
 * SPDX-License-Identifier: MIT
 *
 * Rule while the decoder owns the band: nothing LVGL draws may be invalidated left of x = 1120.
 * Everything that changes during a session is a child of the strip (which clips its children);
 * the cover over the video area is hidden, and its spinner deleted, before the first frame is
 * decoded, and not touched again until the summary is back. */
#pragma once

#include <stdbool.h>
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ui_init(), display lock held. */
void ui_live_build(void);

/* LVGL task (the 1 s refresh): refresh the strip when scr is the live screen. */
bool ui_live_refresh(lv_obj_t *scr);
/* LVGL task: the live screen is showing. */
bool ui_live_showing(void);

/* Session task: show the live screen for this camera, cover up ("Connecting..."). */
void ui_live_enter(const char *name);
/* Video task, before the first frame is decoded: hide the cover and wait until LVGL has drawn
 * that, so it has nothing left to draw inside the band. */
void ui_live_video_begin(void);
/* Session task, after the last decode: back to the summary, with a short message if msg. */
void ui_live_leave(const char *msg);

#ifdef __cplusplus
}
#endif
