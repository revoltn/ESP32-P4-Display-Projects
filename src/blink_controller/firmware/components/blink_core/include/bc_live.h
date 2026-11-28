/*
 * blink_core: live view (milestone M3) on the wire and the two small algorithms around it,
 * without WebSocket, decoder or audio code.
 * SPDX-License-Identifier: MIT
 *
 *   - The binary frame headers of the two per-session sockets (technical approach 4.3):
 *       video  16 bytes '<2sBBIIHH': 'B','J', ver u8 (1), flags u8, seq u32, pts_ms u32, w u16, h u16
 *       audio   4 bytes '<BBH': type u8 (1 = PCM), flags u8, seq u16; then 640 bytes of
 *               16 kHz mono s16le (20 ms)
 *   - The JPEG contract check (3.8, prior-art rules C2/C3; spike S4's jpeg_check): baseline
 *     sequential, 8-bit, exactly WxH, YCbCr 4:2:0, Huffman tables present, no restart interval.
 *     The hardware decoder writes whole 16x16 blocks into the panel's frame buffer, so any other
 *     size would overrun the video band: such a frame is refused before the decoder sees it.
 *   - The audio jitter buffer (3.9): start playing at 60 ms, aim for 60-120 ms, drop the oldest
 *     above 200 ms, silence on underrun (then wait for 60 ms again).
 *   - The picture ladder: steps quality and rate down when the link cannot keep up (the hub had
 *     to replace frames, or the socket spends most of the time receiving), back up when it can.
 *
 * The messages (POST /live, the "live" text, ack and set) are in bc_hubmsg.h.
 */
#ifndef BC_LIVE_H
#define BC_LIVE_H

#include "bc_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BC_LIVE_VHDR_LEN   16u
#define BC_LIVE_AHDR_LEN   4u
#define BC_LIVE_PCM_BYTES  640u                 /* 20 ms of 16 kHz mono s16le */
#define BC_LIVE_JPEG_MAX   (256u * 1024u)       /* hard cap per frame (3.8) */

/* ---- frame headers ---------------------------------------------------------------------- */

typedef struct {
    uint8_t  ver;
    uint8_t  flags;
    uint32_t seq;
    uint32_t pts_ms;
    uint16_t w;
    uint16_t h;
} bc_vhdr_t;

/* False unless len >= 16 and the magic is 'B','J'. The version is returned, not checked. */
bool bc_live_parse_vhdr(const uint8_t *p, size_t len, bc_vhdr_t *out);

/* False unless len >= 4. */
bool bc_live_parse_ahdr(const uint8_t *p, size_t len, uint8_t *type, uint16_t *seq);

/* NULL when the JPEG is exactly what the band takes; otherwise a short word for the "err" of the
 * acknowledgement: size, no_soi, no_eoi, marker, segment, sof0, precision, wrong_size, not_420,
 * not_baseline, restart_interval, no_sof0, no_huffman_tables. */
const char *bc_live_jpeg_check(const uint8_t *p, size_t n, unsigned w, unsigned h);

/* ---- audio jitter buffer ---------------------------------------------------------------------
 * One producer (the socket) and one consumer (the speaker task) under the caller's lock. Frames
 * are BC_LIVE_PCM_BYTES each, in caller-provided memory of `slots` frames. */

typedef struct {
    uint8_t  *mem;
    unsigned  slots;            /* capacity of mem, in frames (>= max_frames) */
    unsigned  head;             /* oldest frame */
    unsigned  count;
    unsigned  start_frames;     /* begin playing at this level (3 = 60 ms) */
    unsigned  high_frames;      /* above this, trim one frame after trim_ms (6 = 120 ms) */
    unsigned  max_frames;       /* never hold more: the oldest is dropped (10 = 200 ms) */
    uint32_t  trim_ms;
    bool      playing;
    bc_ms_t   above_since;      /* 0 = not above high_frames */
    bool      have_seq;
    uint16_t  last_seq;
    /* counters (since init) */
    uint32_t  pushed, played, silence, underruns;
    uint32_t  dropped_full, dropped_trim, dropped_late, gaps;
} bc_jitter_t;

/* start/high/max in frames; returns false if the numbers do not fit together or in slots. */
bool bc_jitter_init(bc_jitter_t *j, uint8_t *mem, unsigned slots, unsigned start_frames,
                    unsigned high_frames, unsigned max_frames, uint32_t trim_ms);
/* Empty it and wait for start_frames again (a new session). Counters are kept. */
void bc_jitter_reset(bc_jitter_t *j);
/* One received frame. A frame whose seq is not after the last one is dropped (late). */
void bc_jitter_push(bc_jitter_t *j, uint16_t seq, const uint8_t *pcm, bc_ms_t now);
/* The next 20 ms to play: true with out filled, false = play silence (priming or underrun). */
bool bc_jitter_pop(bc_jitter_t *j, uint8_t *out, bc_ms_t now);
static inline unsigned bc_jitter_level(const bc_jitter_t *j)
{
    return j->count;
}

/* ---- picture ladder -----------------------------------------------------------------------
 * Step 0 is the configuration (device.live quality and fps_max); each later step lowers quality
 * and then the rate. A 5 s window is "bad" when at least 25 % of the frames were replaced by the
 * hub before sending, or the socket was busy receiving for at least 85 % of the window; two bad
 * windows in a row step down. It is "good" when at most 5 % were replaced and the socket was busy
 * at most 50 %; six good windows in a row (30 s) step back up. Anything in between, or a window
 * with fewer than 3 frames (nothing to judge), resets both runs. */

#define BC_RATE_STEPS 5u

typedef struct {
    unsigned q_max, fps_max;
    unsigned step;
    unsigned bad_run, good_run;
    uint32_t downs, ups;
} bc_rate_t;

void bc_rate_init(bc_rate_t *r, unsigned q_max, unsigned fps_max);
/* Quality and rate of a step (the current one: r->step). */
void bc_rate_at(const bc_rate_t *r, unsigned step, unsigned *q, unsigned *fps);
/* One window: frames received, frames the hub replaced (holes in seq), and how much of the
 * window the socket spent receiving frames, in per mille. True when the step changed (send a
 * "set" with bc_rate_at(r, r->step, ...)). */
bool bc_rate_window(bc_rate_t *r, uint32_t received, uint32_t replaced, uint32_t busy_permille);
/* The current step asks for less than the configuration. */
bool bc_rate_reduced(const bc_rate_t *r);

#ifdef __cplusplus
}
#endif

#endif /* BC_LIVE_H */
