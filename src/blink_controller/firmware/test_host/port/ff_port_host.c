/*
 * PC port of the pieces FatFs expects from its environment: the drive registry
 * with the same API as the ESP-IDF fatfs component (diskio_impl.h), memory,
 * the (single-threaded) volume lock and the clock.
 * SPDX-License-Identifier: MIT
 *
 * This replaces diskio/diskio.c and port/freertos/ffsystem.c of the component,
 * which need POSIX and FreeRTOS. ff.c, ffunicode.c, ff.h, ffconf.h and
 * diskio_impl.h are the component's own files.
 */
#include <stdlib.h>
#include <string.h>

#include "diskio_impl.h"
#include "ff.h"
#include "ff_port_host.h"

static ff_diskio_impl_t s_impl[FF_VOLUMES];
static unsigned char s_used[FF_VOLUMES];
static DWORD s_fattime = ((DWORD)(2026 - 1980) << 25) | ((DWORD)1 << 21) | ((DWORD)1 << 16);

#if FF_MULTI_PARTITION
/* Logical drive n is physical drive n, partition auto-detected: as in ESP-IDF. */
PARTITION VolToPart[FF_VOLUMES] = {
    { 0, 0 },
#if FF_VOLUMES > 1
    { 1, 0 },
#endif
#if FF_VOLUMES > 2
    { 2, 0 },
#endif
#if FF_VOLUMES > 3
    { 3, 0 },
#endif
};
#endif

#if FF_VOLUMES > 4
#error "the PC port supports at most 4 FatFs volumes"
#endif

esp_err_t ff_diskio_get_drive(BYTE *out_pdrv)
{
    for (BYTE i = 0; i < FF_VOLUMES; i++) {
        if (!s_used[i]) {
            *out_pdrv = i;
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND;
}

void ff_diskio_register(BYTE pdrv, const ff_diskio_impl_t *discio_impl)
{
    if (pdrv >= FF_VOLUMES) {
        abort();
    }
    if (discio_impl == NULL) {
        s_used[pdrv] = 0;
        memset(&s_impl[pdrv], 0, sizeof(s_impl[pdrv]));
        return;
    }
    s_impl[pdrv] = *discio_impl;
    s_used[pdrv] = 1;
}

DSTATUS ff_disk_initialize(BYTE pdrv)
{
    return (pdrv < FF_VOLUMES && s_used[pdrv]) ? s_impl[pdrv].init(pdrv) : STA_NOINIT;
}

DSTATUS ff_disk_status(BYTE pdrv)
{
    return (pdrv < FF_VOLUMES && s_used[pdrv]) ? s_impl[pdrv].status(pdrv) : STA_NOINIT;
}

DRESULT ff_disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count)
{
    return (pdrv < FF_VOLUMES && s_used[pdrv]) ? s_impl[pdrv].read(pdrv, buff, sector, count) : RES_NOTRDY;
}

/* FatFs does not call disk_write() in a read-only build, and this function is
 * then not compiled either: such a binary has no path to a driver's write. */
#if !FF_FS_READONLY
DRESULT ff_disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count)
{
    return (pdrv < FF_VOLUMES && s_used[pdrv]) ? s_impl[pdrv].write(pdrv, buff, sector, count) : RES_NOTRDY;
}
#endif

DRESULT ff_disk_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
    return (pdrv < FF_VOLUMES && s_used[pdrv]) ? s_impl[pdrv].ioctl(pdrv, cmd, buff) : RES_NOTRDY;
}

void ff_port_set_fattime(DWORD fattime)
{
    s_fattime = fattime;
}

DWORD ff_port_fattime(unsigned year, unsigned month, unsigned day,
                      unsigned hour, unsigned minute, unsigned second)
{
    return ((DWORD)(year - 1980) << 25) | ((DWORD)month << 21) | ((DWORD)day << 16) |
           ((DWORD)hour << 11) | ((DWORD)minute << 5) | ((DWORD)second >> 1);
}

DWORD get_fattime(void)
{
    return s_fattime;
}

void *ff_memalloc(UINT msize)
{
    return malloc(msize);
}

void ff_memfree(void *mblock)
{
    free(mblock);
}

/* The tests are single-threaded: the volume lock always succeeds. */
int ff_mutex_create(int vol)
{
    (void)vol;
    return 1;
}

void ff_mutex_delete(int vol)
{
    (void)vol;
}

int ff_mutex_take(int vol)
{
    (void)vol;
    return 1;
}

void ff_mutex_give(int vol)
{
    (void)vol;
}
