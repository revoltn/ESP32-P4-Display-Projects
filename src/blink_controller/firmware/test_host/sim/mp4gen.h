/*
 * PC test bed: synthetic MP4-shaped files of an exact size.
 * SPDX-License-Identifier: MIT
 *
 * These are box skeletons with pseudo-random payload, enough to exercise the
 * structural check. They are not playable video.
 */
#ifndef MP4GEN_H
#define MP4GEN_H

#include <stdint.h>

typedef enum {
    MP4_GOOD = 0,          /* ftyp, mdat, moov: the usual order of a recorder */
    MP4_MOOV_FIRST,        /* ftyp, moov, mdat ("fast start") */
    MP4_WITH_FREE,         /* ftyp, free, mdat, moov */
    MP4_LARGESIZE_MDAT,    /* mdat with a 64-bit size field */
    MP4_MDAT_TO_EOF,       /* ftyp, moov, mdat with size 0 = "to the end of the file" */
    MP4_FRAGMENTED,        /* ftyp, moov, then moof+mdat pairs */
    /* broken ones */
    MP4_TRUNCATED,         /* good layout, but the last box claims more bytes than exist */
    MP4_TRAILING_BYTES,    /* good boxes followed by 5 stray bytes */
    MP4_TRAILING_GARBAGE,  /* good boxes followed by 64 random bytes */
    MP4_NO_MOOV,           /* ftyp and mdat only: recording never finalised */
    MP4_NO_MDAT,
    MP4_NO_FTYP,
    MP4_BAD_BOX_SIZE,      /* a box whose size field is 4 */
    MP4_ZEROS              /* all zero bytes: clusters allocated, nothing written */
} mp4_kind_t;

/* Fill buf with size bytes (size >= 256). The payload depends on seed only. */
void mp4gen_fill(uint8_t *buf, uint32_t size, uint32_t seed, mp4_kind_t kind);

/* malloc + fill. The caller frees. NULL if memory is short. */
uint8_t *mp4gen_make(uint32_t size, uint32_t seed, mp4_kind_t kind);

#endif /* MP4GEN_H */
