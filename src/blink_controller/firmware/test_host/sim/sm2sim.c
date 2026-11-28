/*
 * PC test bed: a stand-in for the Sync Module 2 as a USB host.
 * SPDX-License-Identifier: MIT
 *
 * TEST BED ONLY. This is the one place in the project that calls f_mkfs() and
 * the FatFs writing functions. It is never compiled into firmware.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "diskio_impl.h"

#include "bc_blkdev.h"
#include "ff_port_host.h"
#include "sm2sim.h"

static sm2sim_t *s_sim[FF_VOLUMES];

/* ---- the host's disk driver: reads and writes go to the cache view -------- */

static DSTATUS h_init(unsigned char pdrv)
{
    return (pdrv < FF_VOLUMES && s_sim[pdrv] != NULL) ? 0 : STA_NOINIT;
}

static DRESULT h_read(unsigned char pdrv, unsigned char *buff, uint32_t sector, unsigned count)
{
    sm2sim_t *s = s_sim[pdrv];
    if ((uint64_t)sector + count > s->part_sectors) {
        return RES_PARERR;
    }
    return simdisk_host_read(s->disk, s->part_start + sector, count, buff) == 0 ? RES_OK : RES_ERROR;
}

static DRESULT h_write(unsigned char pdrv, const unsigned char *buff, uint32_t sector, unsigned count)
{
    sm2sim_t *s = s_sim[pdrv];
    if ((uint64_t)sector + count > s->part_sectors) {
        return RES_PARERR;
    }
    return simdisk_host_write(s->disk, s->part_start + sector, count, buff) == 0 ? RES_OK : RES_ERROR;
}

static DRESULT h_ioctl(unsigned char pdrv, unsigned char cmd, void *buff)
{
    sm2sim_t *s = s_sim[pdrv];
    switch (cmd) {
    case CTRL_SYNC:
    case CTRL_TRIM:
        return RES_OK;
    case GET_SECTOR_COUNT:
        *(LBA_t *)buff = (LBA_t)s->part_sectors;
        return RES_OK;
    case GET_SECTOR_SIZE:
        *(WORD *)buff = (WORD)BC_SECTOR_SIZE;
        return RES_OK;
    case GET_BLOCK_SIZE:
        *(DWORD *)buff = 1;
        return RES_OK;
    default:
        return RES_PARERR;
    }
}

static void full_path(const sm2sim_t *s, const char *rel, char *out, size_t n)
{
    (void)snprintf(out, n, "%u:/%s", (unsigned)s->pdrv, rel);
}

static void drive(const sm2sim_t *s, char out[4])
{
    out[0] = (char)('0' + s->pdrv);
    out[1] = ':';
    out[2] = '\0';
}

/* ---- lifetime ----------------------------------------------------------- */

void sm2_format_default(sm2_format_t *f)
{
    memset(f, 0, sizeof(*f));
    f->fs = SM2_FS_EXFAT;
    f->part_start = 32;
    f->au_bytes = 0;
    f->fattime = ff_port_fattime(2026, 4, 1, 12, 0, 0);
    f->skeleton = true;
}

int sm2_attach(sm2sim_t *s, simdisk_t *disk)
{
    static const ff_diskio_impl_t impl = {
        .init = h_init,
        .status = h_init,
        .read = h_read,
        .write = h_write,
        .ioctl = h_ioctl,
    };
    BYTE pdrv = FF_DRV_NOT_USED;

    memset(s, 0, sizeof(*s));
    if (ff_diskio_get_drive(&pdrv) != ESP_OK) {
        return -1;
    }
    s->disk = disk;
    s->pdrv = pdrv;
    s->part_start = 0;
    s->part_sectors = disk->sectors;
    s->attached = true;
    s_sim[pdrv] = s;
    ff_diskio_register(pdrv, &impl);
    return 0;
}

void sm2_unmount(sm2sim_t *s)
{
    if (s->mounted) {
        char drv[4];
        drive(s, drv);
        (void)f_mount(NULL, drv, 0);
        s->mounted = false;
    }
}

void sm2_detach(sm2sim_t *s)
{
    if (!s->attached) {
        return;
    }
    sm2_unmount(s);
    ff_diskio_register(s->pdrv, NULL);
    s_sim[s->pdrv] = NULL;
    s->attached = false;
}

static int mount_now(sm2sim_t *s)
{
    char drv[4];
    drive(s, drv);
    FRESULT fr = f_mount(&s->fs, drv, 1);
    if (fr != FR_OK) {
        (void)f_mount(NULL, drv, 0);
        return (int)fr;
    }
    s->mounted = true;
    return FR_OK;
}

int sm2_mount(sm2sim_t *s)
{
    uint8_t sec[BC_SECTOR_SIZE];
    bc_vbr_info_t vbr;
    bc_mbr_entry_t mbr[4];

    sm2_unmount(s);
    s->part_start = 0;
    s->part_sectors = s->disk->sectors;
    if (simdisk_host_read(s->disk, 0, 1, sec) != 0) {
        return FR_DISK_ERR;
    }
    if (!bc_vbr_parse(sec, &vbr) && bc_mbr_parse(sec, mbr)) {
        for (int i = 0; i < 4; i++) {
            if (mbr[i].type != 0 && mbr[i].start_lba != 0 && mbr[i].start_lba < s->disk->sectors) {
                s->part_start = mbr[i].start_lba;
                s->part_sectors = s->disk->sectors - mbr[i].start_lba;
                break;
            }
        }
    }
    return mount_now(s);
}

int sm2_format(sm2sim_t *s, const sm2_format_t *f)
{
    char drv[4];
    uint32_t total = s->disk->sectors;

    sm2_unmount(s);
    if (f->part_start > 0) {
        /* One primary partition, as the SM2 writes it. */
        uint8_t mbr[BC_SECTOR_SIZE];
        uint32_t count = total - f->part_start;
        memset(mbr, 0, sizeof(mbr));
        uint8_t *e = mbr + 446;
        e[1] = 0xFE; e[2] = 0xFF; e[3] = 0xFF;            /* CHS: not used */
        e[4] = f->fs == SM2_FS_EXFAT ? 0x07 : (f->fs == SM2_FS_FAT32 ? 0x0C : 0x0E);
        e[5] = 0xFE; e[6] = 0xFF; e[7] = 0xFF;
        e[8] = (uint8_t)f->part_start;
        e[9] = (uint8_t)(f->part_start >> 8);
        e[10] = (uint8_t)(f->part_start >> 16);
        e[11] = (uint8_t)(f->part_start >> 24);
        e[12] = (uint8_t)count;
        e[13] = (uint8_t)(count >> 8);
        e[14] = (uint8_t)(count >> 16);
        e[15] = (uint8_t)(count >> 24);
        mbr[510] = 0x55;
        mbr[511] = 0xAA;
        if (simdisk_host_write(s->disk, 0, 1, mbr) != 0) {
            return FR_DISK_ERR;
        }
        s->part_start = f->part_start;
        s->part_sectors = count;
    } else {
        s->part_start = 0;
        s->part_sectors = total;
    }

    ff_port_set_fattime(f->fattime);
    MKFS_PARM opt;
    memset(&opt, 0, sizeof(opt));
    BYTE kind = f->fs == SM2_FS_EXFAT ? FM_EXFAT : (f->fs == SM2_FS_FAT32 ? FM_FAT32 : FM_FAT);
    opt.fmt = (BYTE)(kind | FM_SFD);       /* the driver already starts at the partition */
    opt.n_fat = f->fs == SM2_FS_EXFAT ? 1 : 2;
    opt.au_size = f->au_bytes;
    const UINT work_len = 64 * 1024;
    void *work = malloc(work_len);
    if (work == NULL) {
        return FR_NOT_ENOUGH_CORE;
    }
    drive(s, drv);
    FRESULT fr = f_mkfs(drv, &opt, work, work_len);
    free(work);
    if (fr != FR_OK) {
        return (int)fr;
    }
    int rc = mount_now(s);
    if (rc != FR_OK) {
        return rc;
    }
    if (f->skeleton) {
        rc = sm2_mkdir(s, "blink/.tmp");
        if (rc == FR_OK) {
            rc = sm2_mkdir(s, "blink_backup");
        }
    }
    return rc;
}

/* ---- file operations ------------------------------------------------------ */

int sm2_mkdir(sm2sim_t *s, const char *path)
{
    char part[300];
    char full[328];          /* "N:/" + a path of up to 319 bytes */
    size_t len = strlen(path);

    if (len >= sizeof(part)) {
        return FR_INVALID_NAME;
    }
    for (size_t i = 1; i <= len; i++) {
        if (path[i] != '/' && path[i] != '\0') {
            continue;
        }
        memcpy(part, path, i);
        part[i] = '\0';
        full_path(s, part, full, sizeof(full));
        FRESULT fr = f_mkdir(full);
        if (fr != FR_OK && fr != FR_EXIST) {
            return (int)fr;
        }
    }
    return FR_OK;
}

static int write_mode(sm2sim_t *s, const char *path, const void *data, uint32_t len, BYTE mode)
{
    char full[328];          /* "N:/" + a path of up to 319 bytes */
    UINT done = 0;

    full_path(s, path, full, sizeof(full));
    FRESULT fr = f_open(&s->fil, full, mode);
    if (fr != FR_OK) {
        return (int)fr;
    }
    if (len > 0) {
        fr = f_write(&s->fil, data, len, &done);
    }
    FRESULT fc = f_close(&s->fil);
    if (fr == FR_OK && done != len) {
        fr = FR_DENIED;                      /* volume full */
    }
    return (int)(fr != FR_OK ? fr : fc);
}

int sm2_write(sm2sim_t *s, const char *path, const void *data, uint32_t len)
{
    return write_mode(s, path, data, len, FA_WRITE | FA_CREATE_ALWAYS);
}

int sm2_append(sm2sim_t *s, const char *path, const void *data, uint32_t len)
{
    return write_mode(s, path, data, len, FA_WRITE | FA_OPEN_APPEND);
}

int sm2_rename(sm2sim_t *s, const char *from, const char *to)
{
    char a[328], b[328];
    full_path(s, from, a, sizeof(a));
    full_path(s, to, b, sizeof(b));
    return (int)f_rename(a, b);
}

int sm2_unlink(sm2sim_t *s, const char *path)
{
    char full[328];          /* "N:/" + a path of up to 319 bytes */
    full_path(s, path, full, sizeof(full));
    return (int)f_unlink(full);
}

int sm2_record_begin(sm2sim_t *s, const void *data, uint32_t len, char *tmp_path, size_t tmp_size)
{
    (void)snprintf(tmp_path, tmp_size, "blink/.tmp/%06u.mp4", (unsigned)++s->tmp_id);
    return sm2_write(s, tmp_path, data, len);
}

int sm2_record_finish(sm2sim_t *s, const char *tmp_path, const char *rel)
{
    char dst[320];
    char dir[320];

    (void)snprintf(dst, sizeof(dst), "blink/%s", rel);
    (void)snprintf(dir, sizeof(dir), "blink/%s", rel);
    char *slash = strrchr(dir, '/');
    if (slash != NULL) {
        *slash = '\0';
        int rc = sm2_mkdir(s, dir);
        if (rc != FR_OK) {
            return rc;
        }
    }
    return sm2_rename(s, tmp_path, dst);
}

int sm2_record(sm2sim_t *s, const char *rel, const void *data, uint32_t len)
{
    char tmp[48];
    int rc = sm2_record_begin(s, data, len, tmp, sizeof(tmp));
    if (rc != FR_OK) {
        return rc;
    }
    return sm2_record_finish(s, tmp, rel);
}

int sm2_extents(sm2sim_t *s, const char *path, bc_extent_t *ext, unsigned max, unsigned *n)
{
    char full[328];          /* "N:/" + a path of up to 319 bytes */

    *n = 0;
    full_path(s, path, full, sizeof(full));
    FRESULT fr = f_open(&s->fil, full, FA_READ);
    if (fr != FR_OK) {
        return (int)fr;
    }
    uint64_t size = (uint64_t)f_size(&s->fil);
    uint64_t bcs = (uint64_t)s->fs.csize * BC_SECTOR_SIZE;
    uint64_t nclust = (size + bcs - 1) / bcs;
    uint32_t run_start = 0, run_len = 0;

    for (uint64_t k = 0; k <= nclust && fr == FR_OK; k++) {
        uint32_t cl = 0;
        if (k < nclust) {
            uint64_t target = (k + 1) * bcs;
            if (target > size) {
                target = size;
            }
            fr = f_lseek(&s->fil, (FSIZE_t)target);
            if (fr != FR_OK) {
                break;
            }
            cl = (uint32_t)s->fil.clust;
            if (run_len != 0 && cl == run_start + run_len) {
                run_len++;
                continue;
            }
        }
        if (run_len != 0) {
            if (*n >= max) {
                fr = FR_NOT_ENOUGH_CORE;
                break;
            }
            ext[*n].lba = s->part_start + (uint32_t)s->fs.database + (run_start - 2) * s->fs.csize;
            ext[*n].count = run_len * s->fs.csize;
            (*n)++;
        }
        run_start = cl;
        run_len = 1;
    }
    (void)f_close(&s->fil);
    return (int)fr;
}
