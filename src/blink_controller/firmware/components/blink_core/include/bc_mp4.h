/*
 * blink_core: structural check of an MP4 file's top-level boxes.
 * SPDX-License-Identifier: MIT
 *
 * A complete clip is a sequence of boxes that covers the file exactly, with no
 * gap and nothing left over, and contains ftyp, moov and mdat (readiness rule 5
 * of the design). Only box headers are read: 8 or 16 bytes per box.
 * Box layout: ISO/IEC 14496-12, section 4.2.
 */
#ifndef BC_MP4_H
#define BC_MP4_H

#include "bc_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Read exactly len bytes at offset. Return 0 on success. */
typedef int (*bc_mp4_read_fn)(void *ctx, uint64_t offset, void *buf, uint32_t len);

typedef enum {
    BC_MP4_OK = 0,
    BC_MP4_NOT_CHECKED,      /* placeholder for "the check has not run" */
    BC_MP4_IO_ERROR,         /* the read callback failed */
    BC_MP4_TOO_SHORT,        /* fewer than 8 bytes where a box header must be */
    BC_MP4_BAD_SIZE,         /* a box size smaller than its own header */
    BC_MP4_BAD_TYPE,         /* a box type that is not four printable ASCII characters */
    BC_MP4_OVERRUN,          /* a box extends past the end of the file */
    BC_MP4_TOO_MANY_BOXES,   /* more than BC_MP4_MAX_BOXES top-level boxes */
    BC_MP4_NO_FTYP,
    BC_MP4_NO_MOOV,
    BC_MP4_NO_MDAT
} bc_mp4_result_t;

typedef struct {
    uint32_t boxes;          /* top-level boxes walked */
    bool     has_ftyp, has_moov, has_mdat;
    bool     ftyp_first;     /* ftyp is the first box */
    bool     moov_before_mdat;
    uint64_t moov_offset, moov_size;
    uint64_t mdat_offset, mdat_size;   /* first mdat */
    uint64_t fail_offset;    /* offset of the box that failed, when not OK */
} bc_mp4_info_t;

/*
 * Walk the top-level boxes of a file of file_size bytes.
 * info may be NULL. Returns BC_MP4_OK only if the boxes tile [0, file_size)
 * exactly and ftyp, moov and mdat are all present.
 */
bc_mp4_result_t bc_mp4_check(bc_mp4_read_fn read, void *ctx, uint64_t file_size, bc_mp4_info_t *info);

const char *bc_mp4_result_str(bc_mp4_result_t r);

#ifdef __cplusplus
}
#endif

#endif /* BC_MP4_H */
