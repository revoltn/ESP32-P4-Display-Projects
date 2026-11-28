/*
 * PC test bed: synthetic MP4-shaped files of an exact size.
 * SPDX-License-Identifier: MIT
 */
#include <stdlib.h>
#include <string.h>

#include "mp4gen.h"

static void be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void noise(uint8_t *p, uint32_t len, uint32_t *state)
{
    uint32_t x = *state != 0 ? *state : 0x9E3779B9u;
    for (uint32_t i = 0; i < len; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        p[i] = (uint8_t)(x >> 11);
    }
    *state = x;
}

/* Write a box header of `size` bytes total at p and return p + 8. */
static uint8_t *box(uint8_t *p, uint32_t size, const char *type)
{
    be32(p, size);
    memcpy(p + 4, type, 4);
    return p + 8;
}

static uint32_t put_ftyp(uint8_t *p)
{
    uint8_t *q = box(p, 24, "ftyp");
    memcpy(q, "isom", 4);
    be32(q + 4, 0x200);
    memcpy(q + 8, "isommp41", 8);
    return 24;
}

void mp4gen_fill(uint8_t *buf, uint32_t size, uint32_t seed, mp4_kind_t kind)
{
    uint32_t st = seed * 2654435761u + 1u;
    uint32_t off = 0;
    uint32_t moov = size / 16;

    if (moov < 64) {
        moov = 64;
    }
    if (moov > 8192) {
        moov = 8192;
    }
    noise(buf, size, &st);                 /* every payload byte is pseudo-random */

    switch (kind) {
    case MP4_ZEROS:
        memset(buf, 0, size);
        return;
    case MP4_GOOD:
    case MP4_TRUNCATED:
    case MP4_BAD_BOX_SIZE:
    default:
        off += put_ftyp(buf);
        box(buf + off, size - off - moov, "mdat");
        off = size - moov;
        box(buf + off, moov, "moov");
        if (kind == MP4_TRUNCATED) {
            be32(buf + off, moov + 4096);  /* the moov box runs past the end */
        } else if (kind == MP4_BAD_BOX_SIZE) {
            be32(buf + off, 4);
        }
        return;
    case MP4_MOOV_FIRST:
        off += put_ftyp(buf);
        box(buf + off, moov, "moov");
        off += moov;
        box(buf + off, size - off, "mdat");
        return;
    case MP4_WITH_FREE:
        off += put_ftyp(buf);
        box(buf + off, 40, "free");
        off += 40;
        box(buf + off, size - off - moov, "mdat");
        off = size - moov;
        box(buf + off, moov, "moov");
        return;
    case MP4_LARGESIZE_MDAT: {
        off += put_ftyp(buf);
        uint32_t mdat = size - off - moov;
        be32(buf + off, 1);                /* size 1: the real size follows the type */
        memcpy(buf + off + 4, "mdat", 4);
        be32(buf + off + 8, 0);
        be32(buf + off + 12, mdat);
        off = size - moov;
        box(buf + off, moov, "moov");
        return;
    }
    case MP4_MDAT_TO_EOF:
        off += put_ftyp(buf);
        box(buf + off, moov, "moov");
        off += moov;
        box(buf + off, 0, "mdat");         /* size 0: to the end of the file */
        return;
    case MP4_FRAGMENTED: {
        off += put_ftyp(buf);
        box(buf + off, moov, "moov");
        off += moov;
        uint32_t frag = (size - off) / 6;
        for (int i = 0; i < 6; i++) {
            uint32_t this_frag = i == 5 ? size - off : frag;
            box(buf + off, 48, "moof");
            box(buf + off + 48, this_frag - 48, "mdat");
            off += this_frag;
        }
        return;
    }
    case MP4_TRAILING_BYTES:
        off += put_ftyp(buf);
        box(buf + off, size - 5 - off - moov, "mdat");
        off = size - 5 - moov;
        box(buf + off, moov, "moov");
        return;
    case MP4_TRAILING_GARBAGE:
        off += put_ftyp(buf);
        box(buf + off, size - 64 - off - moov, "mdat");
        off = size - 64 - moov;
        box(buf + off, moov, "moov");
        memset(buf + size - 64, 0xFF, 64); /* neither a size nor a type */
        return;
    case MP4_NO_MOOV:
        off += put_ftyp(buf);
        box(buf + off, size - off, "mdat");
        return;
    case MP4_NO_MDAT:
        off += put_ftyp(buf);
        box(buf + off, size - off, "moov");
        return;
    case MP4_NO_FTYP:
        box(buf, size - moov, "mdat");
        box(buf + size - moov, moov, "moov");
        return;
    }
}

uint8_t *mp4gen_make(uint32_t size, uint32_t seed, mp4_kind_t kind)
{
    uint8_t *buf = (uint8_t *)malloc(size);
    if (buf != NULL) {
        mp4gen_fill(buf, size, seed, kind);
    }
    return buf;
}
