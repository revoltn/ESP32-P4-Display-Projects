/*
 * PC test bed: a stand-in for the Sync Module 2 as a USB host.
 * SPDX-License-Identifier: MIT
 *
 * It formats a simulated card the way the SM2 is reported to (MBR, one exFAT
 * partition, the blink/ skeleton) and then writes to it through a read-write
 * FatFs volume of its own, which stays mounted, like a real host's. The device
 * under test reads the same card through blink_core's read-only driver on a
 * different FatFs volume. The two know nothing of each other, as in real life.
 *
 * THIS FILE AND f_mkfs() BELONG TO THE PC TEST BED ONLY. Nothing here is, or
 * may become, part of the firmware: the display never formats a card (FR-USB-03).
 *
 * What the real SM2 does in detail (cluster size, write order, flush delays)
 * is not known; spike S2 measures it. The layout facts used here come from
 * BlinkPi's sm2.py (MIT, github.com/OVR92/BlinkPi).
 */
#ifndef SM2SIM_H
#define SM2SIM_H

#include <stdbool.h>
#include <stdint.h>

#include "ff.h"
#include "simdisk.h"

typedef enum { SM2_FS_EXFAT = 0, SM2_FS_FAT32, SM2_FS_FAT /* FAT12/16 by size */ } sm2_fs_t;

typedef struct {
    sm2_fs_t fs;
    uint32_t part_start;      /* first sector of the partition; 0 = no partition table */
    uint32_t au_bytes;        /* cluster size, 0 = FatFs default for the size */
    DWORD    fattime;         /* clock at format time; decides the volume serial */
    bool     skeleton;        /* create blink/, blink/.tmp/ and blink_backup/ */
} sm2_format_t;

typedef struct sm2sim {
    simdisk_t *disk;
    uint32_t   part_start;
    uint32_t   part_sectors;
    BYTE       pdrv;
    bool       attached;
    bool       mounted;
    uint32_t   tmp_id;
    FATFS      fs;
    FIL        fil;
} sm2sim_t;

/* Sensible defaults: exFAT, partition at sector 32, skeleton created. */
void sm2_format_default(sm2_format_t *f);

/* Take a FatFs drive number and bind it to the disk. 0 = success. */
int  sm2_attach(sm2sim_t *s, simdisk_t *disk);
void sm2_detach(sm2sim_t *s);

/* Partition, format and mount. Returns a FatFs FRESULT (0 = FR_OK). */
int  sm2_format(sm2sim_t *s, const sm2_format_t *f);
/* Mount what is on the disk (partition start read from the MBR). */
int  sm2_mount(sm2sim_t *s);
void sm2_unmount(sm2sim_t *s);

/* Paths are relative to the volume root: "blink/26-04/26-04-28/x.mp4".
 * All return a FatFs FRESULT. */
int  sm2_mkdir(sm2sim_t *s, const char *path);          /* creates missing parents too */
int  sm2_write(sm2sim_t *s, const char *path, const void *data, uint32_t len);   /* create or replace */
int  sm2_append(sm2sim_t *s, const char *path, const void *data, uint32_t len);
int  sm2_rename(sm2sim_t *s, const char *from, const char *to);
int  sm2_unlink(sm2sim_t *s, const char *path);

/* Record a clip the way the SM2 is reported to: write blink/.tmp/<id>.mp4,
 * then rename it to blink/<rel>, creating the dated folders on the way.
 * rel is "26-04/26-04-28/04-38-40_cam_001.mp4" or "26-04/28-04-38-40_cam_7.mp4". */
int  sm2_record(sm2sim_t *s, const char *rel, const void *data, uint32_t len);
/* The two halves of sm2_record(), for tests that look in between. tmp_path
 * receives "blink/.tmp/<id>.mp4" (at least 40 bytes). */
int  sm2_record_begin(sm2sim_t *s, const void *data, uint32_t len, char *tmp_path, size_t tmp_size);
int  sm2_record_finish(sm2sim_t *s, const char *tmp_path, const char *rel);

/* Where a file's data lies on the card (absolute LBAs), for holding it back. */
int  sm2_extents(sm2sim_t *s, const char *path, bc_extent_t *ext, unsigned max, unsigned *n);

#endif /* SM2SIM_H */
