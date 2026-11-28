/*
 * PC test bed: a raw disk-image file as a read-only bc_blkdev_t.
 * SPDX-License-Identifier: MIT
 */
#if !defined(_MSC_VER) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L          /* fseeko/ftello under -std=c11 */
#endif
#include <string.h>

#include "imgfile.h"

#if defined(_MSC_VER)
#define SEEK64(f, off) _fseeki64((f), (__int64)(off), SEEK_SET)
#define TELL64(f) ((uint64_t)_ftelli64(f))
#define SEEKEND64(f) _fseeki64((f), 0, SEEK_END)
#else
#define SEEK64(f, off) fseeko((f), (off_t)(off), SEEK_SET)
#define TELL64(f) ((uint64_t)ftello(f))
#define SEEKEND64(f) fseeko((f), 0, SEEK_END)
#endif

static int img_read(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    imgfile_t *img = (imgfile_t *)ctx;
    uint64_t off = (uint64_t)lba * BC_SECTOR_SIZE;
    size_t len = (size_t)count * BC_SECTOR_SIZE;

    img->reads++;
    if ((uint64_t)lba + count > img->dev.sector_count || SEEK64(img->f, off) != 0) {
        return -1;
    }
    if (fread(buf, 1, len, img->f) != len) {
        return -1;
    }
    img->sectors_read += count;
    return 0;
}

int imgfile_open(imgfile_t *img, const char *path)
{
    memset(img, 0, sizeof(*img));
    img->f = fopen(path, "rb");
    if (img->f == NULL) {
        return -1;
    }
    if (SEEKEND64(img->f) != 0) {
        fclose(img->f);
        img->f = NULL;
        return -1;
    }
    img->bytes = TELL64(img->f);
    uint64_t sectors = img->bytes / BC_SECTOR_SIZE;
    img->dev.ctx = img;
    img->dev.sector_count = sectors > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)sectors;
    img->dev.read = img_read;
    return 0;
}

void imgfile_close(imgfile_t *img)
{
    if (img->f != NULL) {
        fclose(img->f);
    }
    memset(img, 0, sizeof(*img));
}
