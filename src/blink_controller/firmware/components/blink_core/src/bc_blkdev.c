/*
 * blink_core: MBR parsing and volume identification.
 * SPDX-License-Identifier: MIT
 *
 * Field offsets are from the FAT specification (Microsoft, 2000) and the exFAT
 * specification (Microsoft, 2019). The "is this a FAT boot sector" test follows
 * the same checks FatFs makes, so that a volume this code accepts is one FatFs
 * will mount.
 */
#include <string.h>

#include "bc_blkdev.h"

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static bool has_boot_signature(const uint8_t *s)
{
    return s[510] == 0x55 && s[511] == 0xAA;
}

static bool is_pow2(uint32_t v)
{
    return v != 0 && (v & (v - 1)) == 0;
}

bool bc_mbr_parse(const uint8_t sector[BC_SECTOR_SIZE], bc_mbr_entry_t out[4])
{
    memset(out, 0, 4 * sizeof(out[0]));
    if (!has_boot_signature(sector)) {
        return false;
    }
    for (int i = 0; i < 4; i++) {
        const uint8_t *e = sector + 446 + 16 * i;
        out[i].boot = e[0];
        out[i].type = e[4];
        out[i].start_lba = rd32(e + 8);
        out[i].sector_count = rd32(e + 12);
    }
    return true;
}

static bool parse_exfat(const uint8_t *s, bc_vbr_info_t *out)
{
    static const uint8_t magic[11] = { 0xEB, 0x76, 0x90, 'E', 'X', 'F', 'A', 'T', ' ', ' ', ' ' };
    if (memcmp(s, magic, sizeof(magic)) != 0) {
        return false;
    }
    for (int i = 11; i < 64; i++) {       /* "MustBeZero" area, where a FAT BPB would be */
        if (s[i] != 0) {
            return false;
        }
    }
    if (rd16(s + 104) != 0x0100) {        /* file system revision 1.00 */
        return false;
    }
    uint8_t bps_shift = s[108];
    uint8_t spc_shift = s[109];
    if (bps_shift != 9 || spc_shift > 16) { /* 512-byte sectors only; clusters up to 32 MiB */
        return false;
    }
    uint64_t vol_len = rd64(s + 72);
    uint32_t fat_ofs = rd32(s + 80);
    uint32_t heap_ofs = rd32(s + 88);
    uint32_t clusters = rd32(s + 92);
    uint32_t root = rd32(s + 96);
    if (fat_ofs < 24 || heap_ofs <= fat_ofs || clusters == 0 || root < 2 || s[110] != 1) {
        return false;
    }
    uint64_t need = (uint64_t)heap_ofs + ((uint64_t)clusters << spc_shift);
    if (vol_len < need || (uint64_t)root - 2 >= clusters) {
        return false;
    }
    out->fs_type = BC_FS_EXFAT;
    out->serial = rd32(s + 100);
    out->sectors_per_cluster = (uint32_t)1 << spc_shift;
    out->cluster_count = clusters;
    out->volume_sectors = vol_len > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)vol_len;
    out->fat_lba = fat_ofs;
    out->data_lba = heap_ofs;
    out->root_cluster = root;
    return true;
}

static bool parse_fat(const uint8_t *s, bc_vbr_info_t *out)
{
    uint8_t jmp = s[0];
    if (jmp != 0xEB && jmp != 0xE9 && jmp != 0xE8) {
        return false;
    }
    uint32_t bps = rd16(s + 11);
    uint32_t spc = s[13];
    uint32_t rsvd = rd16(s + 14);
    uint32_t nfats = s[16];
    uint32_t root_ent = rd16(s + 17);
    uint32_t tot = rd16(s + 19);
    uint32_t fatsz = rd16(s + 22);
    bool fat32_layout = false;

    if (tot == 0) {
        tot = rd32(s + 32);
    }
    if (fatsz == 0) {
        fatsz = rd32(s + 36);
        fat32_layout = true;
    }
    if (bps != BC_SECTOR_SIZE || !is_pow2(spc) || rsvd == 0 || nfats < 1 || nfats > 2 ||
        fatsz == 0 || tot < 128) {
        return false;
    }
    uint64_t root_secs = ((uint64_t)root_ent * 32 + (BC_SECTOR_SIZE - 1)) / BC_SECTOR_SIZE;
    uint64_t data = (uint64_t)rsvd + (uint64_t)nfats * fatsz + root_secs;
    if (data >= tot) {
        return false;
    }
    uint32_t clusters = (uint32_t)((tot - data) / spc);
    if (clusters == 0) {
        return false;
    }
    bc_fs_type_t type;
    if (clusters <= 0xFF5u) {
        type = BC_FS_FAT12;
    } else if (clusters <= 0xFFF5u) {
        type = BC_FS_FAT16;
    } else {
        type = BC_FS_FAT32;
    }
    /* FAT32 keeps its root directory in a cluster chain and has no 16-bit FAT
     * size; FAT12/16 are the other way round. Anything else is not a volume. */
    if (type == BC_FS_FAT32) {
        if (!fat32_layout || root_ent != 0) {
            return false;
        }
    } else if (fat32_layout || root_ent == 0) {
        return false;
    }
    out->fs_type = type;
    out->serial = rd32(s + (type == BC_FS_FAT32 ? 67 : 39));
    out->sectors_per_cluster = spc;
    out->cluster_count = clusters;
    out->volume_sectors = tot;
    out->fat_lba = rsvd;
    out->data_lba = (uint32_t)data;
    out->root_cluster = type == BC_FS_FAT32 ? rd32(s + 44) : 0;
    return true;
}

bool bc_vbr_parse(const uint8_t sector[BC_SECTOR_SIZE], bc_vbr_info_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!has_boot_signature(sector)) {
        return false;
    }
    if (parse_exfat(sector, out) || parse_fat(sector, out)) {
        return true;
    }
    memset(out, 0, sizeof(*out));
    return false;
}

bc_err_t bc_volume_probe(const bc_blkdev_t *dev, bc_volume_t *out)
{
    uint8_t sec[BC_SECTOR_SIZE];

    if (dev == NULL || out == NULL || dev->read == NULL) {
        return BC_ERR_ARG;
    }
    memset(out, 0, sizeof(*out));
    out->part_index = -1;
    if (dev->sector_count == 0) {
        return BC_ERR_ARG;
    }
    if (dev->read(dev->ctx, 0, 1, sec) != 0) {
        return BC_ERR_IO;
    }
    if (!has_boot_signature(sec)) {
        out->scheme = BC_PT_NONE;
        return BC_OK;
    }
    if (bc_vbr_parse(sec, &out->vbr)) {
        out->scheme = BC_PT_SUPERFLOPPY;
        out->part_start = 0;
        out->part_sectors = out->vbr.volume_sectors < dev->sector_count ? out->vbr.volume_sectors
                                                                       : dev->sector_count;
        return BC_OK;
    }

    (void)bc_mbr_parse(sec, out->mbr);
    out->scheme = BC_PT_MBR;
    for (int i = 0; i < 4; i++) {
        if (out->mbr[i].type == 0xEE) {   /* protective MBR of a GPT disk */
            out->scheme = BC_PT_GPT;
            return BC_OK;
        }
    }
    for (int i = 0; i < 4; i++) {
        const bc_mbr_entry_t *e = &out->mbr[i];
        if (e->type == 0 || e->start_lba == 0 || e->start_lba >= dev->sector_count) {
            continue;
        }
        if (dev->read(dev->ctx, e->start_lba, 1, sec) != 0) {
            return BC_ERR_IO;
        }
        if (bc_vbr_parse(sec, &out->vbr)) {
            uint32_t room = dev->sector_count - e->start_lba;
            out->part_index = (int8_t)i;
            out->part_start = e->start_lba;
            out->part_sectors = (e->sector_count == 0 || e->sector_count > room) ? room : e->sector_count;
            return BC_OK;
        }
    }
    memset(&out->vbr, 0, sizeof(out->vbr));
    return BC_OK;
}

bool bc_volume_same(const bc_volume_t *a, const bc_volume_t *b)
{
    return a->vbr.fs_type == b->vbr.fs_type &&
           a->vbr.serial == b->vbr.serial &&
           a->part_start == b->part_start &&
           a->part_sectors == b->part_sectors &&
           a->vbr.sectors_per_cluster == b->vbr.sectors_per_cluster &&
           a->vbr.cluster_count == b->vbr.cluster_count;
}

uint32_t bc_volume_cluster_lba(const bc_volume_t *vol, uint32_t cluster)
{
    if (vol->vbr.fs_type == BC_FS_NONE || cluster < 2 || cluster - 2 >= vol->vbr.cluster_count) {
        return 0;
    }
    uint64_t lba = (uint64_t)vol->part_start + vol->vbr.data_lba +
                   (uint64_t)(cluster - 2) * vol->vbr.sectors_per_cluster;
    return lba > 0xFFFFFFFFu ? 0 : (uint32_t)lba;
}

const char *bc_fs_type_str(bc_fs_type_t t)
{
    switch (t) {
    case BC_FS_FAT12: return "fat12";
    case BC_FS_FAT16: return "fat16";
    case BC_FS_FAT32: return "fat32";
    case BC_FS_EXFAT: return "exfat";
    default:          return "none";
    }
}

const char *bc_pt_scheme_str(bc_pt_scheme_t s)
{
    switch (s) {
    case BC_PT_SUPERFLOPPY: return "superfloppy";
    case BC_PT_MBR:         return "mbr";
    case BC_PT_GPT:         return "gpt";
    default:                return "none";
    }
}
