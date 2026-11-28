/*
 * blink_core: ESP-IDF glue for the FatFs binding.
 * SPDX-License-Identifier: MIT
 */
#include <stdint.h>

#include "diskio_impl.h"

#include "bc_fatfs_idf.h"

/* ff_diskio_impl_t spells its parameter types out instead of using FatFs's
 * BYTE/LBA_t/UINT, so thin adapters keep the function pointer types exact. */

static DSTATUS idf_init(unsigned char pdrv)
{
    return bc_fatdisk_initialize(pdrv);
}

static DSTATUS idf_status(unsigned char pdrv)
{
    return bc_fatdisk_status(pdrv);
}

static DRESULT idf_read(unsigned char pdrv, unsigned char *buff, uint32_t sector, unsigned count)
{
    return bc_fatdisk_read(pdrv, buff, sector, count);
}

static DRESULT idf_write(unsigned char pdrv, const unsigned char *buff, uint32_t sector, unsigned count)
{
    return bc_fatdisk_write(pdrv, buff, sector, count);   /* always RES_WRPRT */
}

static DRESULT idf_ioctl(unsigned char pdrv, unsigned char cmd, void *buff)
{
    return bc_fatdisk_ioctl(pdrv, cmd, buff);
}

bc_err_t bc_fatfs_idf_attach(bc_fatvol_t *v, const bc_blkdev_t *dev)
{
    static const ff_diskio_impl_t impl = {
        .init = idf_init,
        .status = idf_status,
        .read = idf_read,
        .write = idf_write,
        .ioctl = idf_ioctl,
    };
    BYTE pdrv = FF_DRV_NOT_USED;

    if (ff_diskio_get_drive(&pdrv) != 0 || pdrv == FF_DRV_NOT_USED) {
        return BC_ERR_NO_SPACE;
    }
    bc_err_t err = bc_fatvol_init(v, dev, pdrv);
    if (err != BC_OK) {
        return err;
    }
    ff_diskio_register(pdrv, &impl);
    return BC_OK;
}

void bc_fatfs_idf_detach(bc_fatvol_t *v)
{
    if (v == NULL || !v->bound) {
        return;
    }
    BYTE pdrv = v->pdrv;
    bc_fatvol_deinit(v);
    ff_diskio_register(pdrv, NULL);
}
