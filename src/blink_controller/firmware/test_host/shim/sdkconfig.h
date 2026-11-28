/*
 * PC stand-in for the sdkconfig.h that idf.py generates. SPDX-License-Identifier: MIT
 *
 * It carries the FatFs options the firmware is planned to use (technical
 * approach 3.11), so that the component's own ffconf.h is compiled unchanged
 * on the PC. As in a real sdkconfig.h, a switched-off boolean option is simply
 * not defined.
 */
#ifndef BLINK_HOST_SDKCONFIG_H
#define BLINK_HOST_SDKCONFIG_H

/* IDF's default is 2. The firmware needs 3: esp_tinyusb's SD storage registers a FatFs drive of
 * its own, and blink_core's scan and clip reader each mount the card on one. The test bed uses
 * 4: the SM2 stand-in's read-write volume, the scan's, the reader's and a spare. */
#define CONFIG_FATFS_VOLUME_COUNT 4
#define CONFIG_FATFS_LFN_HEAP 1              /* CONFIG_FATFS_LFN_HEAP=y */
#define CONFIG_FATFS_MAX_LFN 255             /* CONFIG_FATFS_MAX_LFN=255 */
#define CONFIG_FATFS_API_ENCODING_UTF_8 1    /* CONFIG_FATFS_API_ENCODING_UTF_8=y */
#define CONFIG_FATFS_CODEPAGE 437            /* IDF default */
#define CONFIG_FATFS_FS_LOCK 0               /* IDF default */
#define CONFIG_FATFS_TIMEOUT_MS 10000        /* IDF default */
#define CONFIG_FATFS_PER_FILE_CACHE 1        /* IDF default (y) */
#define CONFIG_FATFS_DONT_TRUST_FREE_CLUSTER_CNT 0
#define CONFIG_FATFS_DONT_TRUST_LAST_ALLOC 0
#define CONFIG_WL_SECTOR_SIZE 512            /* CONFIG_WL_SECTOR_SIZE_512=y */
/* not set: CONFIG_FATFS_USE_FASTSEEK, CONFIG_FATFS_USE_LABEL,
 *          CONFIG_FATFS_USE_DYN_BUFFERS, CONFIG_FATFS_USE_STRFUNC_*, CONFIG_FATFS_PRINT_* */

#endif
