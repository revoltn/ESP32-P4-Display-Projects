/*
 * blink_core: block-device interface, MBR parsing and volume identification.
 * SPDX-License-Identifier: MIT
 *
 * The Sync Module 2 partitions its drive as MBR with one exFAT partition. The
 * start sector has been seen at 32 and at 62, so it is always read from the
 * partition table (rule A4 of the code study; the offset read mirrors
 * partition_offset() in BlinkPi's sm2.py, MIT, github.com/OVR92/BlinkPi).
 */
#ifndef BC_BLKDEV_H
#define BC_BLKDEV_H

#include "bc_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * A card (or a disk image) seen as 512-byte sectors.
 *
 * In the read-only build this structure has no write member at all, so no code
 * in blink_core can express a write to the card. On the device, read() calls
 * sdmmc_read_sectors().
 */
typedef struct bc_blkdev {
    void    *ctx;
    uint32_t sector_count;                                              /* total sectors */
    int    (*read)(void *ctx, uint32_t lba, uint32_t count, void *buf); /* 0 = success */
#if BC_CARD_WRITE
    int    (*write)(void *ctx, uint32_t lba, uint32_t count, const void *buf);
#endif
} bc_blkdev_t;

typedef enum {
    BC_FS_NONE = 0,
    BC_FS_FAT12,
    BC_FS_FAT16,
    BC_FS_FAT32,
    BC_FS_EXFAT
} bc_fs_type_t;

typedef enum {
    BC_PT_NONE = 0,     /* sector 0 has no boot signature: blank or unknown card */
    BC_PT_SUPERFLOPPY,  /* a FAT/exFAT volume starts at sector 0, no partition table */
    BC_PT_MBR,          /* classic partition table */
    BC_PT_GPT           /* protective MBR; GPT is not supported (the SM2 writes MBR) */
} bc_pt_scheme_t;

typedef struct {
    uint8_t  type;          /* partition type byte, 0 = unused entry */
    uint8_t  boot;          /* 0x80 = active */
    uint32_t start_lba;
    uint32_t sector_count;
} bc_mbr_entry_t;

/* What a FAT or exFAT boot sector says about its volume. LBAs are relative to
 * the start of the volume. */
typedef struct {
    bc_fs_type_t fs_type;
    uint32_t serial;               /* volume serial number */
    uint32_t sectors_per_cluster;
    uint32_t cluster_count;
    uint32_t volume_sectors;       /* 0xFFFFFFFF if larger */
    uint32_t fat_lba;
    uint32_t data_lba;             /* first sector of cluster 2 */
    uint32_t root_cluster;         /* exFAT and FAT32; 0 otherwise */
} bc_vbr_info_t;

/* The volume chosen on a card. */
typedef struct {
    bc_pt_scheme_t scheme;
    bc_mbr_entry_t mbr[4];         /* valid for BC_PT_MBR and BC_PT_GPT */
    int8_t         part_index;     /* 0..3 for MBR, -1 otherwise */
    uint32_t       part_start;     /* absolute LBA of the volume's boot sector */
    uint32_t       part_sectors;   /* length of the volume in sectors */
    bc_vbr_info_t  vbr;            /* fs_type == BC_FS_NONE: nothing usable found */
} bc_volume_t;

/* Parse a partition table. Returns false if the sector has no 0x55AA signature. */
bool bc_mbr_parse(const uint8_t sector[BC_SECTOR_SIZE], bc_mbr_entry_t out[4]);

/* Parse a FAT12/16/32 or exFAT boot sector. Returns false (fs_type NONE) if it is neither. */
bool bc_vbr_parse(const uint8_t sector[BC_SECTOR_SIZE], bc_vbr_info_t *out);

/*
 * Find the volume on a card: sector 0, then the boot sector of each partition.
 * The first partition holding FAT or exFAT wins.
 *
 * BC_OK         a volume was found, or the card was read and holds nothing
 *               usable (out->vbr.fs_type == BC_FS_NONE; out->scheme says why).
 * BC_ERR_IO     the card could not be read.
 * BC_ERR_ARG    bad device.
 */
bc_err_t bc_volume_probe(const bc_blkdev_t *dev, bc_volume_t *out);

/* Same volume? Compares filesystem type, serial number, start and length. A
 * reformat or a card swap makes this false (FR-USB-11). */
bool bc_volume_same(const bc_volume_t *a, const bc_volume_t *b);

/* Absolute LBA of the first sector of a cluster, or 0 if the cluster number is
 * outside the volume. */
uint32_t bc_volume_cluster_lba(const bc_volume_t *vol, uint32_t cluster);

const char *bc_fs_type_str(bc_fs_type_t t);
const char *bc_pt_scheme_str(bc_pt_scheme_t s);

#ifdef __cplusplus
}
#endif

#endif /* BC_BLKDEV_H */
