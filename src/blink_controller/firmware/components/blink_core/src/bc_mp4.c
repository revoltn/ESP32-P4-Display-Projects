/*
 * blink_core: structural check of an MP4 file's top-level boxes.
 * SPDX-License-Identifier: MIT
 */
#include <string.h>

#include "bc_mp4.h"

#define FOURCC(a, b, c, d) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t be64(const uint8_t *p)
{
    return ((uint64_t)be32(p) << 32) | (uint64_t)be32(p + 4);
}

static bool printable(uint8_t c)
{
    return c >= 0x20 && c <= 0x7E;
}

bc_mp4_result_t bc_mp4_check(bc_mp4_read_fn read, void *ctx, uint64_t file_size, bc_mp4_info_t *info)
{
    bc_mp4_info_t local;
    bc_mp4_info_t *in = info != NULL ? info : &local;
    uint64_t off = 0;

    memset(in, 0, sizeof(*in));
    if (read == NULL) {
        return BC_MP4_IO_ERROR;
    }

    while (off < file_size) {
        uint8_t hdr[16];
        uint64_t left = file_size - off;
        uint64_t box_size;
        uint32_t hdr_len = 8;

        in->fail_offset = off;
        if (left < 8) {
            return BC_MP4_TOO_SHORT;         /* trailing bytes that cannot be a box */
        }
        if (in->boxes >= BC_MP4_MAX_BOXES) {
            return BC_MP4_TOO_MANY_BOXES;
        }
        if (read(ctx, off, hdr, 8) != 0) {
            return BC_MP4_IO_ERROR;
        }
        uint32_t size32 = be32(hdr);
        uint32_t type = be32(hdr + 4);
        if (!printable(hdr[4]) || !printable(hdr[5]) || !printable(hdr[6]) || !printable(hdr[7])) {
            return BC_MP4_BAD_TYPE;
        }
        if (size32 == 1) {                   /* 64-bit size follows the type */
            if (left < 16) {
                return BC_MP4_TOO_SHORT;
            }
            if (read(ctx, off + 8, hdr + 8, 8) != 0) {
                return BC_MP4_IO_ERROR;
            }
            box_size = be64(hdr + 8);
            hdr_len = 16;
        } else if (size32 == 0) {            /* box runs to the end of the file */
            box_size = left;
        } else {
            box_size = size32;
        }
        if (box_size < hdr_len) {
            return BC_MP4_BAD_SIZE;
        }
        if (box_size > left) {
            return BC_MP4_OVERRUN;
        }

        if (type == FOURCC('f', 't', 'y', 'p')) {
            if (!in->has_ftyp && in->boxes == 0) {
                in->ftyp_first = true;
            }
            in->has_ftyp = true;
        } else if (type == FOURCC('m', 'o', 'o', 'v')) {
            if (!in->has_moov) {
                in->moov_offset = off;
                in->moov_size = box_size;
                in->moov_before_mdat = !in->has_mdat;
            }
            in->has_moov = true;
        } else if (type == FOURCC('m', 'd', 'a', 't')) {
            if (!in->has_mdat) {
                in->mdat_offset = off;
                in->mdat_size = box_size;
            }
            in->has_mdat = true;
        }
        in->boxes++;
        off += box_size;
    }

    in->fail_offset = 0;
    if (!in->has_ftyp) {
        return BC_MP4_NO_FTYP;
    }
    if (!in->has_moov) {
        return BC_MP4_NO_MOOV;
    }
    if (!in->has_mdat) {
        return BC_MP4_NO_MDAT;
    }
    return BC_MP4_OK;
}

const char *bc_mp4_result_str(bc_mp4_result_t r)
{
    switch (r) {
    case BC_MP4_OK:             return "ok";
    case BC_MP4_NOT_CHECKED:    return "not checked";
    case BC_MP4_IO_ERROR:       return "read error";
    case BC_MP4_TOO_SHORT:      return "trailing bytes are not a box";
    case BC_MP4_BAD_SIZE:       return "box size smaller than its header";
    case BC_MP4_BAD_TYPE:       return "box type is not printable";
    case BC_MP4_OVERRUN:        return "box runs past the end of the file";
    case BC_MP4_TOO_MANY_BOXES: return "too many boxes";
    case BC_MP4_NO_FTYP:        return "no ftyp box";
    case BC_MP4_NO_MOOV:        return "no moov box";
    case BC_MP4_NO_MDAT:        return "no mdat box";
    default:                    return "unknown";
    }
}
