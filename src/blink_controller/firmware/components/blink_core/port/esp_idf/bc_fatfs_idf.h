/*
 * blink_core: ESP-IDF glue for the FatFs binding.
 * SPDX-License-Identifier: MIT
 *
 * The only file of blink_core that talks to an ESP-IDF API: the fatfs
 * component's drive registry (diskio_impl.h).
 */
#ifndef BC_FATFS_IDF_H
#define BC_FATFS_IDF_H

#include "bc_fatfs.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Take a free FatFs drive number, register blink_core's read-only disk driver
 * for it and bind v to dev. After this, bc_fatvol_fs(v) is ready for
 * bc_scan_init() or bc_clip_reader_open().
 *
 * BC_ERR_NO_SPACE  every FatFs drive number is taken (raise CONFIG_FATFS_VOLUME_COUNT)
 */
bc_err_t bc_fatfs_idf_attach(bc_fatvol_t *v, const bc_blkdev_t *dev);

/* Unmount, unregister the driver and free the drive number. */
void bc_fatfs_idf_detach(bc_fatvol_t *v);

#ifdef __cplusplus
}
#endif

#endif /* BC_FATFS_IDF_H */
