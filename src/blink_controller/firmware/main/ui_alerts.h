/* The alert screens: the tile highlight and the banner (N1b; see alerts.h).
 * SPDX-License-Identifier: MIT
 *
 * Tile highlight, per summary tile: a 6 px green frame over the picture (inside the tile), a round
 * semi-transparent bell chip top right for a doorbell press (a short pulse of its fill), a one-line
 * note top left for a camera event that carries a label or title. Nothing is drawn over the middle
 * of the picture. Styles change only when the state changes (kind or event), never per second;
 * the note's text only when its words change.
 *
 * Banner: a card on the LVGL top layer, so it shows over the summary, status and diagnostics
 * screens. It is never shown during live view: the top layer would draw into the video band the
 * hardware decoder owns. ui_live_enter() hides it; the strip carries a line instead.
 *
 * Everything runs in the LVGL task or with the display lock held. */
#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ui.c build_summary(): the highlight's objects inside tile box, on top of its other children. */
void ui_alerts_build_tile(lv_obj_t *box, unsigned i);
/* ui_init(): the banner card on the top layer (hidden). */
void ui_alerts_build_banner(void);

/* The 1 s timer, on every screen: expire, show or hide the banner, restyle changed tiles. */
void ui_alerts_tick(void);
/* Something changed now (display lock held): the same, at once. */
void ui_alerts_changed(void);
/* A tap on a tile (LVGL task): its highlight ends. */
void ui_alerts_tile_tapped(const char *camera);
/* ui_live_enter(), lock held: take the banner off the screen. */
void ui_alerts_banner_hide(void);

#ifdef __cplusplus
}
#endif
