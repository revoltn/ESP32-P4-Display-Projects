/* SPDX-License-Identifier: MIT
 *
 * Spike S4: the per-session video WebSocket (technical_approach_v01.md 4) and the
 * video task that decodes and acknowledges.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    STREAM_DOWN_ERROR = 1,      /* transport error, connect failure */
    STREAM_DOWN_CLOSED,         /* the sender closed the WebSocket */
    STREAM_DOWN_REJECTED,       /* HTTP status other than 101 on the upgrade */
} stream_down_t;

/* Receive buffers, the frame queue and the video task. Call once. */
esp_err_t stream_init(void);

/* Control task only. */
esp_err_t stream_open(const char *host, uint16_t port, const char *key);
void stream_close(void);
esp_err_t stream_send_hello(int quality, int fps);
esp_err_t stream_send_set(int quality, int fps);

bool stream_is_connected(void);
uint32_t stream_ms_since_last_frame(void);
/* Changes at every open and close. Events posted by a session carry the value they
 * were posted under; the control task ignores those of a session that is over. */
uint32_t stream_generation(void);

/* Any task. Dropped silently when no session is connected. */
int stream_send_text(const char *text, int len);

/* Decode the embedded test card `count` times through the same path as network
 * frames (no network needed). fps 0 = back to back. */
esp_err_t stream_local_card(int count, int fps);
void stream_local_abort(void);

#ifdef __cplusplus
}
#endif
