/* Alerts on the display (milestone N1b; design docs/n1_alerts_design_v01.md section 3, FR-SUM-12,
 * FR-SUM-13).
 * SPDX-License-Identifier: MIT
 *
 * An "alert" (clip-based, with the hub's label, title and still) or "doorbell" message on the
 * events channel does five things, decided by blink_core's bc_alert_decide() (PC-tested):
 *
 *   - tile highlight: a border over the camera's tile picture, green for a doorbell press (with a bell chip)
 *     and for immediate movement, light yellow for a fresh clip, with a one-line note for the last two;
 *     per camera on/off and seconds (the hub's "hl"), device.alerts ring_s / hl_s as the fallback;
 *     priority doorbell > movement > clip, a weaker one never replaces a stronger one that is on, a same or
 *     stronger one restarts the timer; a tap ends it;
 *   - immediate movement (message "motion") and a fresh clip (message "event") do only that: no banner,
 *     no chime, no wake (alerts_on_motion, alerts_on_event);
 *   - banner: a card on the LVGL top layer (picture, title, camera) on every screen except live
 *     view, for banner_s; a tap dismisses it and opens the summary; during live view one line in
 *     the control strip instead, and the banner after it when the alert is under 60 s old;
 *   - chime: synthesised (bc_chime), played by the speaker task (live_audio_chime), outside the
 *     quiet window and at most once per 30 s;
 *   - wake: the backlight goes to 40 % instead of 10 % for 60 s inside device.screen.sleep
 *     (device.screen.wake_on_motion = "wake on an alert");
 *   - the banner's picture: GET /events/{event}/still at 320x180, decoded by the shared hardware
 *     decoder into one of two PSRAM buffers and swapped under the display lock.
 *
 * Hub task: alerts_set_config, alerts_on_message, alerts_fetch_pending. The rest is read by
 * ui_alerts.c in the LVGL task (spinlock copies, never blocks). No task of its own. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#include "bc_alert.h"
#include "bc_hubmsg.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ALERT_IMG_W 320
#define ALERT_IMG_H 180

/* Boot step 6, after stills_init() (shares its decoder and input buffer). A failure leaves the
 * banner without a picture; everything else works. */
esp_err_t alerts_init(void);

/* The configuration applied (each one fetched, and the cached one at boot). */
void alerts_set_config(const bc_alertcfg_t *cfg, bool wake_on_alert);

/* Hub task: an alert or doorbell message. camera_name is the tile's name (or the id). */
void alerts_on_message(const bc_hubmsg_t *m, const char *camera_name);

/* Hub task: a "motion" message (immediate movement from Blink push): the quiet green highlight only. */
void alerts_on_motion(const bc_hubmsg_t *m);

/* Hub task: an "event" message. A fresh motion clip from the queue gets the quiet yellow highlight; any other
 * event does nothing here. */
void alerts_on_event(const bc_hubmsg_t *m);

/* Hub task, next to stills_fetch_pending(), not during live view: the banner's picture. */
void alerts_fetch_pending(void);

/* ---- for the screens (any task; copies under a spinlock) ---- */

typedef struct {
    bc_hl_kind_t kind;                 /* BC_HL_NONE when there is none or it has run out */
    uint32_t     gen;                  /* changes with every event that (re)starts it */
    char         label[24];
    char         title[BC_TITLE_MAX];
    uint64_t     ts;                   /* the event's time, 0 = unknown */
    int64_t      rx_ms;                /* when the message arrived (app_now_ms) */
} alerts_hl_t;

void alerts_get_highlight(const char *camera, alerts_hl_t *out);
/* A tap on the tile. */
void alerts_clear_highlight(const char *camera);

typedef struct {
    bool           show;               /* the banner is wanted now */
    uint32_t       seq;                /* which alert */
    bool           doorbell;
    char           text[BC_TITLE_MAX + 8];   /* title, or "<What> at <camera>" */
    char           camera_name[BC_LABEL_MAX];
    uint64_t       ts;
    int64_t        rx_ms;
    const uint8_t *pixels;             /* the banner's picture, NULL = none (yet) */
    uint32_t       img_ver, w, h, stride_bytes;
} alerts_banner_t;

/* Advance the banner's state (pending -> shown -> done; live = a live session exists, so nothing
 * is shown and a shown banner goes back to pending) and report what to draw. */
void alerts_banner_poll(bool live, alerts_banner_t *out);
/* A tap on the banner: it is done, and so is its camera's highlight. */
void alerts_banner_dismiss(void);
/* Live view: the one line for the control strip; false when there is none. */
bool alerts_strip_note(char *out, size_t cap);
/* The screen was woken by an alert (apply_brightness: 40 % inside the sleep window). */
bool alerts_wake_active(void);

void alerts_print_status(void);

#ifdef __cplusplus
}
#endif
