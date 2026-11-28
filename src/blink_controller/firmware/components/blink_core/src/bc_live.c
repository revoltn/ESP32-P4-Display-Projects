/*
 * blink_core: live view frame headers, the JPEG contract check, the audio jitter buffer and the
 * picture ladder. See bc_live.h.
 * SPDX-License-Identifier: MIT
 */
#include <string.h>

#include "bc_live.h"

/* ---- frame headers ---------------------------------------------------------------------- */

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

bool bc_live_parse_vhdr(const uint8_t *p, size_t len, bc_vhdr_t *out)
{
    if (p == NULL || out == NULL || len < BC_LIVE_VHDR_LEN || p[0] != 'B' || p[1] != 'J') {
        return false;
    }
    out->ver = p[2];
    out->flags = p[3];
    out->seq = le32(p + 4);
    out->pts_ms = le32(p + 8);
    out->w = le16(p + 12);
    out->h = le16(p + 14);
    return true;
}

bool bc_live_parse_ahdr(const uint8_t *p, size_t len, uint8_t *type, uint16_t *seq)
{
    if (p == NULL || len < BC_LIVE_AHDR_LEN) {
        return false;
    }
    if (type != NULL) {
        *type = p[0];
    }
    if (seq != NULL) {
        *seq = le16(p + 2);
    }
    return true;
}

/* ---- JPEG contract check (spike S4's jpeg_check, with the size as a parameter) ------------ */

const char *bc_live_jpeg_check(const uint8_t *p, size_t n, unsigned w, unsigned h)
{
    if (p == NULL || n < 128 || n > BC_LIVE_JPEG_MAX) {
        return "size";
    }
    if (p[0] != 0xFF || p[1] != 0xD8) {
        return "no_soi";
    }
    if (p[n - 2] != 0xFF || p[n - 1] != 0xD9) {
        return "no_eoi";
    }
    bool sof = false, dht = false, sos = false;
    size_t pos = 2;
    while (pos + 4 <= n) {
        if (p[pos] != 0xFF) {
            return "marker";
        }
        uint8_t m = p[pos + 1];
        if (m == 0xFF) {                     /* fill byte */
            pos++;
            continue;
        }
        size_t seg = ((size_t)p[pos + 2] << 8) | p[pos + 3];
        if (seg < 2 || pos + 2 + seg > n) {
            return "segment";
        }
        const uint8_t *b = p + pos + 4;
        if (m == 0xC0) {
            /* P, Y, X, Nf, then Nf x (id, HV, Tq): 3 components are 17 bytes with the length */
            if (seg < 17) {
                return "sof0";
            }
            if (b[0] != 8) {
                return "precision";
            }
            unsigned fh = ((unsigned)b[1] << 8) | b[2];
            unsigned fw = ((unsigned)b[3] << 8) | b[4];
            if (fw != w || fh != h) {
                return "wrong_size";
            }
            if (b[5] != 3 || b[7] != 0x22 || b[10] != 0x11 || b[13] != 0x11) {
                return "not_420";
            }
            sof = true;
        } else if (m >= 0xC1 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
            return "not_baseline";           /* progressive, lossless, arithmetic, ... */
        } else if (m == 0xC4) {
            dht = true;
        } else if (m == 0xDD) {
            if (seg >= 4 && (b[0] | b[1]) != 0) {
                return "restart_interval";
            }
        } else if (m == 0xDA) {
            sos = true;
            break;
        }
        pos += 2 + seg;
    }
    if (!sof || !sos) {
        return "no_sof0";
    }
    if (!dht) {
        return "no_huffman_tables";
    }
    return NULL;
}

/* ---- audio jitter buffer ------------------------------------------------------------------ */

bool bc_jitter_init(bc_jitter_t *j, uint8_t *mem, unsigned slots, unsigned start_frames,
                    unsigned high_frames, unsigned max_frames, uint32_t trim_ms)
{
    if (j == NULL) {
        return false;
    }
    memset(j, 0, sizeof(*j));
    if (mem == NULL || start_frames == 0 || start_frames > high_frames || high_frames >= max_frames ||
        max_frames > slots) {
        return false;
    }
    j->mem = mem;
    j->slots = slots;
    j->start_frames = start_frames;
    j->high_frames = high_frames;
    j->max_frames = max_frames;
    j->trim_ms = trim_ms;
    return true;
}

void bc_jitter_reset(bc_jitter_t *j)
{
    j->head = 0;
    j->count = 0;
    j->playing = false;
    j->above_since = 0;
    j->have_seq = false;
}

static void drop_oldest(bc_jitter_t *j)
{
    if (j->count > 0) {
        j->head = (j->head + 1) % j->slots;
        j->count--;
    }
}

void bc_jitter_push(bc_jitter_t *j, uint16_t seq, const uint8_t *pcm, bc_ms_t now)
{
    (void)now;
    if (j->mem == NULL || pcm == NULL) {
        return;
    }
    if (j->have_seq) {
        int16_t d = (int16_t)(uint16_t)(seq - j->last_seq);
        if (d <= 0) {
            j->dropped_late++;              /* a repeat or an older frame */
            return;
        }
        if (d > 1) {
            j->gaps += (uint32_t)(d - 1);
        }
    }
    j->have_seq = true;
    j->last_seq = seq;
    if (j->count >= j->max_frames) {
        drop_oldest(j);                     /* above 200 ms: the oldest goes */
        j->dropped_full++;
    }
    unsigned tail = (j->head + j->count) % j->slots;
    memcpy(j->mem + (size_t)tail * BC_LIVE_PCM_BYTES, pcm, BC_LIVE_PCM_BYTES);
    j->count++;
    j->pushed++;
}

bool bc_jitter_pop(bc_jitter_t *j, uint8_t *out, bc_ms_t now)
{
    if (j->mem == NULL) {
        return false;
    }
    if (!j->playing) {
        if (j->count < j->start_frames) {
            j->silence++;
            return false;                   /* priming */
        }
        j->playing = true;
        j->above_since = 0;
    }
    if (j->count == 0) {
        j->playing = false;                 /* underrun: silence, then wait for start_frames */
        j->underruns++;
        j->silence++;
        return false;
    }
    if (j->count > j->high_frames) {
        if (j->above_since == 0) {
            j->above_since = now != 0 ? now : 1;
        } else if (now - j->above_since >= j->trim_ms) {
            drop_oldest(j);                 /* drift back towards 60-120 ms, one frame at a time */
            j->dropped_trim++;
            j->above_since = now != 0 ? now : 1;
        }
    } else {
        j->above_since = 0;
    }
    if (j->count == 0) {
        j->silence++;
        return false;
    }
    if (out != NULL) {
        memcpy(out, j->mem + (size_t)j->head * BC_LIVE_PCM_BYTES, BC_LIVE_PCM_BYTES);
    }
    drop_oldest(j);
    j->played++;
    return true;
}

/* ---- picture ladder ------------------------------------------------------------------------ */

#define RATE_BAD_REPLACED_PCT  25u
#define RATE_BAD_BUSY_PM       850u
#define RATE_GOOD_REPLACED_PCT 5u
#define RATE_GOOD_BUSY_PM      500u
#define RATE_BAD_RUN           2u
#define RATE_GOOD_RUN          6u
#define RATE_MIN_FRAMES        3u

static unsigned umin(unsigned a, unsigned b)
{
    return a < b ? a : b;
}

void bc_rate_init(bc_rate_t *r, unsigned q_max, unsigned fps_max)
{
    memset(r, 0, sizeof(*r));
    r->q_max = q_max < 30 ? 30 : (q_max > 90 ? 90 : q_max);
    r->fps_max = fps_max < 1 ? 1 : (fps_max > 15 ? 15 : fps_max);
}

void bc_rate_at(const bc_rate_t *r, unsigned step, unsigned *q, unsigned *fps)
{
    static const struct {
        unsigned q, fps;                    /* caps; 0 = the configured value */
    } s_steps[BC_RATE_STEPS] = {
        { 0, 0 },
        { 50, 0 },
        { 40, 10 },
        { 30, 6 },
        { 30, 3 },
    };
    if (step >= BC_RATE_STEPS) {
        step = BC_RATE_STEPS - 1;
    }
    unsigned sq = s_steps[step].q != 0 ? umin(r->q_max, s_steps[step].q) : r->q_max;
    unsigned sf = s_steps[step].fps != 0 ? umin(r->fps_max, s_steps[step].fps) : r->fps_max;
    if (q != NULL) {
        *q = sq;
    }
    if (fps != NULL) {
        *fps = sf;
    }
}

static bool same_step(const bc_rate_t *r, unsigned a, unsigned b)
{
    unsigned qa, fa, qb, fb;
    bc_rate_at(r, a, &qa, &fa);
    bc_rate_at(r, b, &qb, &fb);
    return qa == qb && fa == fb;
}

bool bc_rate_window(bc_rate_t *r, uint32_t received, uint32_t replaced, uint32_t busy_permille)
{
    uint64_t total = (uint64_t)received + replaced;
    if (total < RATE_MIN_FRAMES) {
        r->bad_run = r->good_run = 0;
        return false;
    }
    bool bad = (uint64_t)replaced * 100u >= total * RATE_BAD_REPLACED_PCT || busy_permille >= RATE_BAD_BUSY_PM;
    bool good = (uint64_t)replaced * 100u <= total * RATE_GOOD_REPLACED_PCT && busy_permille <= RATE_GOOD_BUSY_PM;
    if (bad) {
        r->good_run = 0;
        if (++r->bad_run < RATE_BAD_RUN) {
            return false;
        }
        r->bad_run = 0;
        /* the next step that actually asks for less */
        for (unsigned s = r->step + 1; s < BC_RATE_STEPS; s++) {
            if (!same_step(r, s, r->step)) {
                r->step = s;
                r->downs++;
                return true;
            }
        }
        return false;
    }
    if (good) {
        r->bad_run = 0;
        if (!bc_rate_reduced(r) || ++r->good_run < RATE_GOOD_RUN) {
            return false;
        }
        r->good_run = 0;
        /* the nearest step that asks for more, taken at its lowest index (the ladder never rises,
         * so equal neighbours collapse into one) */
        for (unsigned s = r->step; s-- > 0;) {
            if (!same_step(r, s, r->step)) {
                unsigned low = 0;
                while (low < s && !same_step(r, low, s)) {
                    low++;
                }
                r->step = low;
                r->ups++;
                return true;
            }
        }
        return false;
    }
    r->bad_run = r->good_run = 0;
    return false;
}

bool bc_rate_reduced(const bc_rate_t *r)
{
    return !same_step(r, r->step, 0);
}

/* ---- doorbell limit ---------------------------------------------------------------------------- */

void bc_live_limit_open(bc_live_limit_t *l, bool by_doorbell, unsigned doorbell_s)
{
    memset(l, 0, sizeof(*l));
    l->doorbell = by_doorbell;
    if (doorbell_s == 0) {
        doorbell_s = BC_DOORBELL_S_DEFAULT;
    }
    l->limit_s = (uint16_t)(doorbell_s < BC_DOORBELL_S_MIN ? BC_DOORBELL_S_MIN :
                            doorbell_s > BC_DOORBELL_S_MAX ? BC_DOORBELL_S_MAX : doorbell_s);
}

void bc_live_limit_picture(bc_live_limit_t *l, bc_ms_t now)
{
    if (!l->picture) {
        l->picture = true;
        l->picture_at = now;
    }
}

bool bc_live_limit_touch(bc_live_limit_t *l)
{
    if (!l->doorbell) {
        return false;
    }
    l->doorbell = false;
    l->touches++;
    return true;
}

int32_t bc_live_limit_left_s(const bc_live_limit_t *l, bc_ms_t now)
{
    if (!l->doorbell || !l->picture) {
        return -1;
    }
    bc_ms_t end = l->picture_at + (bc_ms_t)l->limit_s * 1000u;
    if (now >= end) {
        return 0;
    }
    return (int32_t)((end - now + 999u) / 1000u);
}

bool bc_live_limit_due(const bc_live_limit_t *l, bc_ms_t now)
{
    return bc_live_limit_left_s(l, now) == 0;
}

int32_t bc_live_countdown_s(int32_t hub_remaining_s, int32_t doorbell_left_s)
{
    if (hub_remaining_s < 0) {
        return doorbell_left_s < 0 ? -1 : doorbell_left_s;
    }
    if (doorbell_left_s < 0) {
        return hub_remaining_s;
    }
    return doorbell_left_s < hub_remaining_s ? doorbell_left_s : hub_remaining_s;
}
