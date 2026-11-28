/*
 * blink_core: the alert chime. See bc_chime.h.
 * SPDX-License-Identifier: MIT
 */
#include <string.h>

#include "bc_chime.h"

#define NOTES        2u
#define ATTACK       32u                   /* samples: 2 ms */
#define RELEASE      160u                  /* samples: 10 ms */
#define DECAY_Q16    65482u                /* per sample: -40 dB over 0.35 s */

static const struct {
    uint16_t hz;
    uint16_t ms;
} k_notes[2][NOTES] = {
    { { 784, 350 }, { 1175, 350 } },       /* 1: rising pair */
    { { 988, 350 }, { 784, 450 } },        /* 2: ding-dong */
};

static uint32_t note_len(int pattern, unsigned note)
{
    return (uint32_t)k_notes[pattern - 1][note].ms * (BC_CHIME_RATE / 1000u);
}

static void note_begin(bc_chime_t *c)
{
    c->note_pos = 0;
    c->phase = 0;
    c->env = 1u << 30;
    c->step = (uint32_t)(((uint64_t)k_notes[c->pattern - 1][c->note].hz << 32) / BC_CHIME_RATE);
}

unsigned bc_chime_frames(int pattern)
{
    if (pattern < 1 || pattern > 2) {
        return 0;
    }
    uint32_t total = 0;
    for (unsigned n = 0; n < NOTES; n++) {
        total += note_len(pattern, n);
    }
    return (total + BC_CHIME_FRAME - 1u) / BC_CHIME_FRAME;
}

bool bc_chime_start(bc_chime_t *c, int pattern)
{
    memset(c, 0, sizeof(*c));
    if (pattern < 1 || pattern > 2) {
        return false;
    }
    c->pattern = (uint8_t)pattern;
    c->frames_left = bc_chime_frames(pattern);
    note_begin(c);
    return true;
}

/* One sample of the current note, then advance. */
static int16_t note_sample(bc_chime_t *c, uint32_t len)
{
    /* parabolic sine: s in [-1, 1) is the top 16 bits of the phase, y = 4 s (1 - |s|) */
    int32_t s = (int16_t)(c->phase >> 16);
    int32_t a = s < 0 ? -s : s;
    int32_t y = (s * (32768 - a)) >> 13;
    if (y > 32767) {
        y = 32767;
    } else if (y < -32767) {
        y = -32767;
    }
    int32_t v = (int32_t)(((int64_t)y * (int32_t)(c->env >> 15)) >> 15);
    if (c->note_pos < ATTACK) {
        v = (int32_t)(((int64_t)v * (int32_t)((c->note_pos << 15) / ATTACK)) >> 15);
    }
    uint32_t left = len - 1u - c->note_pos;
    if (left < RELEASE) {
        v = (int32_t)(((int64_t)v * (int32_t)((left << 15) / RELEASE)) >> 15);
    }
    v = (int32_t)(((int64_t)v * BC_CHIME_PEAK) >> 15);
    c->phase += c->step;
    c->env = (uint32_t)(((uint64_t)c->env * DECAY_Q16) >> 16);
    c->note_pos++;
    return (int16_t)v;
}

bool bc_chime_next(bc_chime_t *c, int16_t *out)
{
    memset(out, 0, BC_CHIME_FRAME * sizeof(out[0]));
    if (c->pattern == 0 || c->frames_left == 0) {
        c->pattern = 0;
        return false;
    }
    for (unsigned i = 0; i < BC_CHIME_FRAME && c->note < NOTES; i++) {
        uint32_t len = note_len(c->pattern, c->note);
        out[i] = note_sample(c, len);
        if (c->note_pos >= len) {
            c->note++;
            if (c->note < NOTES) {
                note_begin(c);
            }
        }
    }
    c->frames_left--;
    return true;
}
