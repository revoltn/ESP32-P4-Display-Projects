/*
 * blink_core: the alert chime, synthesised (N1b, FR-SUM-12).
 * SPDX-License-Identifier: MIT
 *
 * No audio file, no table, no libm: an integer phase accumulator drives a parabolic sine, shaped
 * by a decay envelope with a 2 ms attack and a 10 ms release, so every note starts and ends at
 * zero. Output is 16 kHz signed 16-bit mono in frames of 320 samples (20 ms), the live audio
 * frame size; the speaker task duplicates it to both channels. The result depends on nothing
 * but the pattern (same bytes every time).
 *
 *   pattern 1  BC_CHIME_RISING    two rising notes, 784 then 1175 Hz, 0.35 s each
 *   pattern 2  BC_CHIME_DINGDONG  a falling pair, 988 then 784 Hz, 0.35 s then 0.45 s
 *
 * The last frame is padded with zeros, so the chime ends on silence.
 */
#ifndef BC_CHIME_H
#define BC_CHIME_H

#include "bc_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BC_CHIME_RATE   16000u
#define BC_CHIME_FRAME  320u               /* samples per frame */
#define BC_CHIME_PEAK   24000              /* the loudest sample a note can reach (of 32767) */

typedef struct {
    uint8_t  pattern;                      /* 0 = not started or finished */
    uint8_t  note;
    uint32_t note_pos;                     /* samples into the current note */
    uint32_t phase, step;
    uint32_t env;                          /* Q30 */
    uint32_t frames_left;
} bc_chime_t;

/* False for a pattern that does not exist (the chime then renders nothing). */
bool bc_chime_start(bc_chime_t *c, int pattern);

/* Number of frames bc_chime_next() delivers for a pattern; 0 for an unknown one. */
unsigned bc_chime_frames(int pattern);

/* Fill out[BC_CHIME_FRAME] with the next 20 ms. True while that frame belongs to the chime;
 * false (and silence in out) once it is over. */
bool bc_chime_next(bc_chime_t *c, int16_t *out);

#ifdef __cplusplus
}
#endif

#endif /* BC_CHIME_H */
