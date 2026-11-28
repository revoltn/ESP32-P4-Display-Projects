/*
 * blink_core: what the display does with an alert (N1b) and with the quiet tile highlights, as pure functions.
 * SPDX-License-Identifier: MIT
 *
 * main/alerts.c collects the inputs (configuration, clock, live view, the last chime) and carries
 * out the answer (banner, chime, wake, tile highlight); the rules are here so the PC tests can
 * run them as a table (design n1_alerts_design_v01.md section 3, FR-SUM-12, FR-SUM-13):
 *
 *   - an alert older than BC_ALERT_STALE_S gets the tile highlight only;
 *   - no chime inside the quiet window, and none when the window is set but the clock is not
 *     valid (the time of day is unknown, so the night is assumed);
 *   - at most one chime per BC_ALERT_CHIME_GAP_S;
 *   - during live view: no banner and no chime, a one-line note in the live strip instead;
 *   - a tile has three highlights, strongest first (the enum order is the priority):
 *       BC_HL_DOORBELL  a doorbell press (push): green border and the bell, bell_s seconds
 *       BC_HL_MOTION    immediate movement (push): quiet green border and "Movement", mov_s seconds
 *       BC_HL_CLIP      a fresh clip from the queue (or a rule alert for one): quiet light yellow border and
 *                       "Clip - Movement", clip_s seconds
 *     each camera has its own on/off and seconds (the hub's per-camera "hl"; 0 = off); a camera without them
 *     (an older hub, or not loaded yet) falls back to device.alerts ring_s / hl_s. The highlight is not tied to
 *     the camera list of alerts: the banner, chime and wake are;
 *   - a weaker highlight never replaces a stronger one that is still on; the same or a stronger one replaces
 *     it and restarts the clock (bc_hl_wins);
 *   - motion and clip highlights are quiet: no banner, no chime, no wake (bc_hl_plan returns only seconds);
 *   - a clip alert whose clip is older than BC_HL_ALERT_MAX_AGE_S marks nothing: a backlog never highlights.
 */
#ifndef BC_ALERT_H
#define BC_ALERT_H

#include "bc_hubmsg.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BC_ALERT_STALE_S        120   /* older than this: tile highlight only */
#define BC_ALERT_CHIME_GAP_S    30    /* at most one chime per this many seconds */
#define BC_HL_ALERT_MAX_AGE_S   240   /* a clip alert older than this: no highlight at all */

typedef enum {
    BC_CHIME_NONE = 0,
    BC_CHIME_RISING = 1,              /* two rising notes (a camera alert) */
    BC_CHIME_DINGDONG = 2             /* ding-dong (a doorbell press) */
} bc_chime_pattern_t;

/* The enum order is the priority: a larger value is stronger. */
typedef enum {
    BC_HL_NONE = 0,
    BC_HL_CLIP,                       /* light yellow border, a note */
    BC_HL_MOTION,                     /* green border, a note */
    BC_HL_DOORBELL                    /* green border and the bell chip */
} bc_hl_kind_t;

typedef struct {
    bool     doorbell;                /* a doorbell press: message "doorbell", or kind "doorbell" */
    bool     camera_ok;               /* the camera is in device.alerts.cameras (or that list is empty) */
    int64_t  age_s;                   /* seconds since the event; < 0 = unknown (counts as fresh) */
    int      minute_of_day;           /* local time, 0..1439; < 0 = the clock is not valid */
    bool     live_active;             /* a live session exists */
    int64_t  since_chime_s;           /* seconds since the last chime; < 0 = none yet */
    bool     wake_enabled;            /* device.screen.wake_on_motion ("wake on an alert") */
    bc_camera_hl_t cam_hl;            /* the camera's own highlight settings (have = false: none) */
} bc_alert_in_t;

typedef struct {
    bool               banner;        /* show the banner card now */
    bool               strip_note;    /* live view: one line in the control strip instead */
    bc_chime_pattern_t chime;
    bool               wake;
    bc_hl_kind_t       highlight;     /* BC_HL_NONE when this camera's highlight is off or the clip is too old */
    uint32_t           highlight_s;
} bc_alert_out_t;

void bc_alert_decide(const bc_alertcfg_t *cfg, const bc_alert_in_t *in, bc_alert_out_t *out);

/* True when alerts from this camera are shown and heard (the list is empty, or has it). */
bool bc_alertcfg_camera_ok(const bc_alertcfg_t *cfg, const char *camera);

/* Seconds a highlight of this kind lasts on a camera: its own setting (0 = off), else device.alerts
 * ring_s (doorbell) or hl_s (movement, clip). cam may be NULL. */
uint32_t bc_hl_seconds(const bc_alertcfg_t *cfg, const bc_camera_hl_t *cam, bc_hl_kind_t kind);

/* A quiet highlight (immediate movement, or a clip event): how long, 0 = none.
 * kind is BC_HL_MOTION or BC_HL_CLIP. A clip highlight needs age_s < BC_HL_ALERT_MAX_AGE_S when the age is
 * known (< 0 = unknown counts as fresh); movement has no age check (the hub dropped stale pushes). */
uint32_t bc_hl_plan(const bc_alertcfg_t *cfg, const bc_camera_hl_t *cam, bc_hl_kind_t kind, int64_t age_s);

/* Should a new highlight of new_kind replace the tile's current one (cur_kind, ending at cur_until_ms)?
 * Yes when the tile has none, the current one has ended (now_ms >= cur_until_ms), or the new one is the same
 * or stronger. Never for a weaker one while the current is on. */
bool bc_hl_wins(bc_hl_kind_t cur_kind, int64_t cur_until_ms, bc_hl_kind_t new_kind, int64_t now_ms);

/* Is this "event" message a fresh clip from the queue? kind "motion", src "clip", fresh true. A press from
 * push (src "push"), a doorbell clip, a system event, a backlog clip and a hub that does not say (old) are not. */
bool bc_hl_event_is_fresh_clip(const char *kind, const char *src, bool fresh);

/* The tile's one-line note, "" = none (a doorbell press has the bell). The detector's label (shown
 * capitalised by the caller), else the rule's title, else "Movement" or "Clip - Movement"; the age is added
 * ("Movement - 2 min"), except to the clip's fixed words, which are long enough already. Cut to cap-1 bytes. */
void bc_hl_pill_text(bc_hl_kind_t kind, const char *label, const char *title, const char *age, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* BC_ALERT_H */
