/* Live view (milestone M3): the session (technical approach 3.8, 3.9 and 4; the hub's live
 * protocol of 2026-11-22).
 * SPDX-License-Identifier: MIT
 *
 * A tap on a summary tile (or a doorbell press, when device.live.auto_open_doorbell is on) asks
 * for a session; one task ("live_ctl", core 1, PSRAM stack) does the rest in order:
 *
 *   1. POST /live {camera, video {800x1120, rot 90, fit, fps_max, q}, audio {16000}}.
 *      An error answer shows its "detail" on the summary for a few seconds; nothing is retried
 *      (B33: only the user starts another session).
 *   2. 201: the live screen (a 1120x800 video area left, a 160 px control strip right) and both
 *      WebSockets at once (the hub drops a viewer that is not connected within 10 s).
 *   3. "Waking the camera..." until the first frame, then the picture with a countdown from the
 *      hub's remaining_s. Audio, if any, plays through the jitter buffer; video never waits for it.
 *   4. Every 5 s the picture ladder (bc_rate_t) may send {"t":"set"} with lower or higher q/fps;
 *      the strip says when the picture is reduced.
 *   5. Stop, the hub's "ended"/"error", a dead socket or 15 s of silence: no more decodes, the
 *      summary is back (with a short message), DELETE /live/<sid> when the display ended it,
 *      both sockets closed. No reconnect.
 *   6. A session opened by a doorbell press also ends system.live.doorbell_s (60) seconds after
 *      its first frame, the same way as step 5 with DELETE; the strip's countdown shows that limit.
 *      Any touch on the live screen other than Stop makes it an ordinary session (to the hub's
 *      cap). blink_core's bc_live_limit_t holds the rule (PC-tested).
 *
 * While a session exists the stills are not fetched and nothing LVGL owns inside the video band
 * is invalidated (only the strip changes). The USB drive and the clip upload are not touched. */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#include "bc_hubmsg.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    LIVE_IDLE = 0,
    LIVE_REQUESTING,       /* POST /live in flight; still on the summary */
    LIVE_CONNECTING,       /* 201: live screen, sockets opening */
    LIVE_STARTING,         /* video socket up, no frame yet ("Waking the camera...") */
    LIVE_STREAMING,        /* frames are shown */
    LIVE_STOPPING,         /* back on the summary, DELETE and socket teardown */
} live_state_t;

typedef enum {
    LIVE_EV_VIDEO_UP = 1,
    LIVE_EV_VIDEO_DOWN,    /* a = live_down_t, b = HTTP status of the upgrade or the close code */
    LIVE_EV_VIDEO_TEXT,    /* text = a hub message (heap, freed by the session) */
    LIVE_EV_FIRST_FRAME,
    LIVE_EV_AUDIO_UP,
    LIVE_EV_AUDIO_DOWN,
} live_ev_t;

typedef enum {
    LIVE_DOWN_ERROR = 1,   /* transport error or connect failure */
    LIVE_DOWN_CLOSED,      /* the hub closed the socket */
    LIVE_DOWN_REJECTED,    /* the upgrade was answered with another status than 101 */
} live_down_t;

/* Boot step 8, on the worker: buffers, tasks, the codec (opened once). Not in safe mode. */
esp_err_t live_init(void);
bool live_available(void);

/* Ask for a session (non-blocking, any task including LVGL callbacks). False when one exists or
 * live view cannot start now; *why (if given) is a short reason for the screen. */
bool live_open(const char *camera_id, const char *name, const char **why);
/* Leave the session (non-blocking). */
void live_stop(void);
/* A session exists: from the tap until the summary is back (status heartbeat "live.active"). */
bool live_active(void);

/* Hub task: device.live of each configuration applied. */
void live_set_config(const bc_livecfg_t *cfg);
/* Hub task: a doorbell event; opens live view when auto_open_doorbell is on and nothing runs. That
 * session ends by itself after system.live.doorbell_s seconds of picture unless the screen is touched. */
void live_on_doorbell(const char *camera_id, const char *name);
/* LVGL task: the live screen was touched (anything but Stop): a doorbell session becomes ordinary.
 * Non-blocking. */
void live_touch(void);

/* The sockets and the video task report here. text: heap memory, owned by the session after
 * the call (also when it is dropped). */
void live_session_post(live_ev_t ev, uint32_t gen, int a, int b, char *text);

typedef struct {
    live_state_t state;
    char         camera[BC_ID_MAX];
    char         name[BC_LABEL_MAX];
    int32_t      remaining_s;      /* the sooner of the hub's figure (counted down locally) and the
                                      doorbell limit; -1 unknown */
    bool         doorbell;         /* opened by a doorbell press and not touched: ends at the limit */
    uint16_t     doorbell_s;       /* that limit, seconds */
    bool         audio_up;         /* the audio socket is connected */
    bool         audio_heard;      /* at least one audio frame arrived */
    bool         reduced;          /* the ladder asks for less than the configuration */
    unsigned     q, fps;           /* what was last asked for */
    uint32_t     shown_fps10;      /* frames shown per second x10, last window */
    uint32_t     kbit_s;           /* video bit rate, last window */
    uint32_t     sessions, failed;
    char         last_end[96];     /* the message the last session ended with */
} live_status_t;

void live_get_status(live_status_t *out);
const char *live_state_str(live_state_t s);
void live_print_status(void);

#ifdef __cplusplus
}
#endif
