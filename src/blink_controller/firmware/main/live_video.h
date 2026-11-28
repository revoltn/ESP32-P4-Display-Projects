/* Live view: the per-session video WebSocket and the video task that decodes each frame straight
 * into the panel's video band (technical approach 3.8 and 4.1-4.4).
 * SPDX-License-Identifier: MIT
 *
 * Ported from spike S4 (spikes/s4_mjpeg/main/stream_client.c and video_sink.c, MIT, same
 * author). What it keeps from S4:
 *   - two 256 KB receive buffers in PSRAM: the hub keeps at most two frames unacknowledged and
 *     replaces the waiting one with the newest, so two are always enough (a third frame is
 *     dropped and counted as a broken credit rule);
 *   - the WebSocket task only copies; the video task checks, decodes, frees the buffer and then
 *     acknowledges, in that order, so the buffer is free before the hub can send into it;
 *   - every frame is refused before decoding unless it is exactly 800x1120 4:2:0 baseline with
 *     Huffman tables and no restart interval (bc_live_jpeg_check): the decoder writes whole
 *     16x16 blocks, and any other size would overrun the band;
 *   - the decode runs under the 2D-DMA arbiter (CONFIG_BLINK_LIVE_ARBITER) and a timed-out
 *     decoder is deleted only after two more timeout periods (media_jpeg.c);
 *   - "decode in place" when the band is cache-line aligned (checked at boot), else a PSRAM
 *     buffer and a copy (S4's blit fallback); optional vsync-aligned start (CONFIG_BLINK_LIVE_VSYNC);
 *   - TCP_NODELAY on the socket, so an acknowledgement is not held back by Nagle.
 * What changed: the URL and session come from POST /live; the hub's text messages go to the
 * session task; no hello, test card, statistics module or flip sink. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t received;        /* frames that arrived complete */
    uint32_t replaced;        /* holes in seq: frames the hub replaced before sending */
    uint32_t busy_ms;         /* time the socket spent receiving frames */
    uint32_t shown;
    uint64_t bytes;
    uint32_t elapsed_ms;      /* length of the window */
} live_video_window_t;

typedef struct {
    uint32_t shown, refused, nobuf, decode_errors, decode_timeouts, gaps, acks_failed;
    uint32_t dec_last_ms, dec_max_ms, dec_avg_ms10;   /* avg x10 over the session */
    bool     in_place;        /* false: decoded into a PSRAM buffer and copied */
} live_video_stats_t;

/* Boot step 8: receive buffers, queue, the video task. */
esp_err_t live_video_init(void);

/* Session task. uri = ws://host:port/api/v1/live/<sid>/video; headers = the X-Device-Id and
 * X-Api-Key lines (copied by the client); hub_port: to find the socket for TCP_NODELAY.
 * Events go to live_session_post() tagged with gen. */
esp_err_t live_video_open(const char *uri, const char *headers, uint16_t hub_port, uint32_t gen);
/* Session task: accept no more frames and wait (bounded) until no decode is running, so the
 * band can be handed back to LVGL. */
void live_video_stop_frames(void);
/* Session task: close and destroy the socket (after live_video_stop_frames). */
void live_video_close(void);

/* Any task. -1 when no session is connected. */
int live_video_send_text(const char *text, size_t len);
bool live_video_connected(void);
/* Milliseconds since the socket last delivered anything (frame or text). */
uint32_t live_video_ms_since_rx(void);

/* The figures since the last call (the picture ladder's window), then reset. */
void live_video_take_window(live_video_window_t *out);
void live_video_get_stats(live_video_stats_t *out);

#ifdef __cplusplus
}
#endif
