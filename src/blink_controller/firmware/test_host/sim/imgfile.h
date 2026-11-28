/*
 * PC test bed: a raw disk-image file as a read-only bc_blkdev_t.
 * SPDX-License-Identifier: MIT
 *
 * The file is opened for reading only; there is no write path. This is how the bc_scan tool reads
 * images made by bc_mkimage, and images copied from a real card (dd, Win32 Disk Imager, ...).
 */
#ifndef IMGFILE_H
#define IMGFILE_H

#include <stdio.h>

#include "bc_blkdev.h"

typedef struct {
    FILE       *f;
    uint64_t    bytes;
    uint32_t    reads;
    uint64_t    sectors_read;
    bc_blkdev_t dev;
} imgfile_t;

/* 0 on success. A file whose size is not a multiple of 512 is read up to the last whole sector. */
int  imgfile_open(imgfile_t *img, const char *path);
void imgfile_close(imgfile_t *img);

#endif /* IMGFILE_H */
