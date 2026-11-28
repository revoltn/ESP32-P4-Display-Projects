/*
 * blink_core: FatFs binding, a read-only disk driver plus bc_fs_t on top of it.
 * SPDX-License-Identifier: MIT
 *
 * This is the only blink_core header that includes FatFs's ff.h (and with it
 * whatever the fatfs component's ffconf.h pulls in). Everything else in
 * blink_core is plain C.
 *
 * How the card stays unwritten here:
 *   - bc_fatdisk_write() returns RES_WRPRT and never reaches the block device;
 *     in the read-only build the block device has no write function to reach.
 *   - bc_fatdisk_status() reports STA_PROTECT, so FatFs refuses every
 *     write-mode open, unlink, rename and mkdir before touching a sector.
 *   - bc_fatfs.c calls no FatFs function that writes. On the device it shares
 *     the read-write FatFs that esp_tinyusb needs; on the PC the bc_scan tool
 *     links it against a FatFs built with FF_FS_READONLY=1, which has no
 *     writing function at all, so the build proves the point
 *     (firmware/test_host/CMakeLists.txt).
 *
 * FatFs is used directly, not through ESP-IDF's VFS layer. The volume is
 * re-mounted for every scan (bc_fs_ops_t.mount), because FatFs caches sectors
 * and the Sync Module changes them underneath.
 */
#ifndef BC_FATFS_H
#define BC_FATFS_H

#include "bc_blkdev.h"
#include "bc_fs.h"
#include "bc_types.h"

#include "ff.h"
#include "diskio.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t mounts;
    uint32_t read_calls;
    uint32_t sectors_read;
    uint32_t read_errors;
    uint32_t write_attempts;      /* calls to bc_fatdisk_write(): must stay 0 */
} bc_fatvol_stats_t;

/* One read-only FatFs volume on one block device. About 1.5 KiB with 512-byte
 * FatFs sectors; keep it in static or heap memory, not on a task stack. */
typedef struct bc_fatvol {
    const bc_blkdev_t *dev;
    uint8_t  pdrv;                /* FatFs drive number, physical == logical */
    bool     bound;
    bool     mounted;
    bool     dir_open;
    bool     file_open;
    bc_volume_t vol;              /* as probed at the last mount */
    bc_fatvol_stats_t stats;
    FATFS    fs;
    FF_DIR   dir;
    FIL      fil;
    FILINFO  fno;
} bc_fatvol_t;

/*
 * Bind a volume object to FatFs drive number pdrv (0 .. FF_VOLUMES-1) and to a
 * block device. On ESP-IDF, get pdrv from ff_diskio_get_drive() and register
 * the bc_fatdisk_* functions with ff_diskio_register(); bc_fatfs_idf.c does
 * both. Nothing is read from the card here.
 */
bc_err_t bc_fatvol_init(bc_fatvol_t *v, const bc_blkdev_t *dev, uint8_t pdrv);

/* Unmount and release the drive number. */
void bc_fatvol_deinit(bc_fatvol_t *v);

/* The volume as a bc_fs_t. */
bc_fs_t bc_fatvol_fs(bc_fatvol_t *v);

/* FatFs disk I/O functions for the drives bound with bc_fatvol_init(). */
DSTATUS bc_fatdisk_initialize(BYTE pdrv);
DSTATUS bc_fatdisk_status(BYTE pdrv);
DRESULT bc_fatdisk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count);
DRESULT bc_fatdisk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count);
DRESULT bc_fatdisk_ioctl(BYTE pdrv, BYTE cmd, void *buff);

#ifdef __cplusplus
}
#endif

#endif /* BC_FATFS_H */
