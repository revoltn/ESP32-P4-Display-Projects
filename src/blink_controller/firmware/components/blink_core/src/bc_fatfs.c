/*
 * blink_core: FatFs binding, a read-only disk driver plus bc_fs_t on top of it.
 * SPDX-License-Identifier: MIT
 *
 * No function in this file writes to the card, and none of the FatFs functions
 * it calls can: f_mount, f_opendir, f_readdir, f_closedir, f_open(FA_READ),
 * f_lseek, f_read, f_close.
 */
#include <string.h>

#include "bc_fatfs.h"

/* The build must be using the project's fatfs component (exFAT on), with long
 * file names and UTF-8 paths. Stopping here is better than a firmware that
 * cannot read the Sync Module's volume. */
#if !FF_FS_EXFAT
#error "blink_core needs FatFs with FF_FS_EXFAT=1: firmware/components/fatfs must override the IDF component"
#endif
#if !FF_USE_LFN
#error "blink_core needs long file names: set CONFIG_FATFS_LFN_HEAP=y"
#endif
#if FF_LFN_UNICODE != 2
#error "blink_core needs UTF-8 path names: set CONFIG_FATFS_API_ENCODING_UTF_8=y"
#endif
#if FF_VOLUMES > 10
#error "FF_VOLUMES above 10 is not supported by the one-digit drive prefix used here"
#endif

static bc_fatvol_t *s_slot[FF_VOLUMES];

/* Faults seen by the disk driver during the current filesystem call. They let
 * a FatFs "disk error" be told apart: a read that failed on the card is an I/O
 * error, a read FatFs asked for outside the card is a torn structure. */
static bool s_fault_dev[FF_VOLUMES];
static bool s_fault_range[FF_VOLUMES];

static bc_fatvol_t *slot(BYTE pdrv)
{
    return pdrv < FF_VOLUMES ? s_slot[pdrv] : NULL;
}

/* ---- FatFs disk driver ------------------------------------------------- */

DSTATUS bc_fatdisk_initialize(BYTE pdrv)
{
    return bc_fatdisk_status(pdrv);
}

DSTATUS bc_fatdisk_status(BYTE pdrv)
{
    bc_fatvol_t *v = slot(pdrv);
    if (v == NULL || v->dev == NULL) {
        return STA_NOINIT;
    }
    return STA_PROTECT;
}

DRESULT bc_fatdisk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count)
{
    bc_fatvol_t *v = slot(pdrv);
    if (v == NULL || v->dev == NULL) {
        return RES_NOTRDY;
    }
    /* FatFs sees the partition as a bare volume: its sector 0 is the volume's
     * boot sector. */
    uint64_t first = (uint64_t)v->vol.part_start + (uint64_t)sector;
    if (count == 0 || first + count > v->dev->sector_count) {
        s_fault_range[pdrv] = true;
        return RES_PARERR;
    }
    v->stats.read_calls++;
    v->stats.sectors_read += count;
    if (v->dev->read(v->dev->ctx, (uint32_t)first, (uint32_t)count, buff) != 0) {
        v->stats.read_errors++;
        s_fault_dev[pdrv] = true;
        return RES_ERROR;
    }
    return RES_OK;
}

DRESULT bc_fatdisk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count)
{
    bc_fatvol_t *v = slot(pdrv);
    (void)buff;
    (void)sector;
    (void)count;
    if (v != NULL) {
        v->stats.write_attempts++;
    }
    return RES_WRPRT;
}

DRESULT bc_fatdisk_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
    bc_fatvol_t *v = slot(pdrv);
    if (v == NULL || v->dev == NULL) {
        return RES_NOTRDY;
    }
    switch (cmd) {
    case CTRL_SYNC:
        return RES_OK;                       /* nothing is ever pending */
    case GET_SECTOR_COUNT:
        *(LBA_t *)buff = (LBA_t)(v->dev->sector_count - v->vol.part_start);
        return RES_OK;
    case GET_SECTOR_SIZE:
        *(WORD *)buff = (WORD)BC_SECTOR_SIZE;
        return RES_OK;
    case GET_BLOCK_SIZE:
        *(DWORD *)buff = 1;
        return RES_OK;
    case CTRL_TRIM:
        v->stats.write_attempts++;
        return RES_WRPRT;
    default:
        return RES_PARERR;
    }
}

/* ---- helpers ----------------------------------------------------------- */

static void clear_faults(const bc_fatvol_t *v)
{
    s_fault_dev[v->pdrv] = false;
    s_fault_range[v->pdrv] = false;
}

static bc_err_t map_fr(const bc_fatvol_t *v, FRESULT fr)
{
    switch (fr) {
    case FR_OK:
        return BC_OK;
    case FR_NO_FILE:
    case FR_NO_PATH:
        return BC_ERR_NOT_FOUND;
    case FR_INVALID_NAME:
        return BC_ERR_ARG;
    case FR_NO_FILESYSTEM:
        return BC_ERR_NO_FS;
    case FR_DISK_ERR:
    case FR_NOT_READY:
        /* Only a failure of the card itself is an I/O error. */
        return s_fault_dev[v->pdrv] ? BC_ERR_IO : BC_ERR_TRANSIENT;
    case FR_INT_ERR:
    case FR_INVALID_OBJECT:
    case FR_TIMEOUT:
        return BC_ERR_TRANSIENT;
    case FR_DENIED:
    case FR_EXIST:
    case FR_WRITE_PROTECTED:
    case FR_LOCKED:
        return BC_ERR_DENIED;
    case FR_NOT_ENOUGH_CORE:
    case FR_TOO_MANY_OPEN_FILES:
        return BC_ERR_NO_SPACE;
    default:
        return BC_ERR_STATE;
    }
}

static void drive_prefix(const bc_fatvol_t *v, char out[4])
{
    out[0] = (char)('0' + v->pdrv);
    out[1] = ':';
    out[2] = '\0';
}

static bool make_path(const bc_fatvol_t *v, const char *rel, char *out, size_t out_size)
{
    size_t len = strlen(rel);
    if (len + 4 > out_size) {
        return false;
    }
    out[0] = (char)('0' + v->pdrv);
    out[1] = ':';
    out[2] = '/';
    memcpy(out + 3, rel, len + 1);
    return true;
}

/* ---- bc_fs_ops_t ------------------------------------------------------- */

static void fs_file_close(void *ctx)
{
    bc_fatvol_t *v = (bc_fatvol_t *)ctx;
    if (v->file_open) {
        (void)f_close(&v->fil);              /* opened read-only: closing writes nothing */
        v->file_open = false;
    }
}

static void fs_dir_close(void *ctx)
{
    bc_fatvol_t *v = (bc_fatvol_t *)ctx;
    if (v->dir_open) {
        (void)f_closedir(&v->dir);
        v->dir_open = false;
    }
}

static void fs_unmount(void *ctx)
{
    bc_fatvol_t *v = (bc_fatvol_t *)ctx;
    char drv[4];

    fs_file_close(ctx);
    fs_dir_close(ctx);
    if (v->mounted) {
        drive_prefix(v, drv);
        (void)f_mount(NULL, drv, 0);
        v->mounted = false;
    }
}

static bc_err_t fs_mount(void *ctx, bc_volume_t *vol)
{
    bc_fatvol_t *v = (bc_fatvol_t *)ctx;
    bc_volume_t probed;
    char drv[4];

    if (!v->bound) {
        return BC_ERR_STATE;
    }
    fs_unmount(ctx);

    /* Look at the partition table every time: the Sync Module may have
     * reformatted the card since the last scan. */
    bc_err_t err = bc_volume_probe(v->dev, &probed);
    if (vol != NULL) {
        *vol = probed;
    }
    if (err != BC_OK) {
        return err;
    }
    if (probed.vbr.fs_type == BC_FS_NONE) {
        return BC_ERR_NO_FS;
    }
    v->vol = probed;

    clear_faults(v);
    drive_prefix(v, drv);
    memset(&v->fs, 0, sizeof(v->fs));
    FRESULT fr = f_mount(&v->fs, drv, 1);
    if (fr != FR_OK) {
        (void)f_mount(NULL, drv, 0);         /* leave no stale object registered */
        return map_fr(v, fr);
    }
    v->mounted = true;
    v->stats.mounts++;

    /* FatFs and our own reading of the boot sector must agree, or the extent
     * arithmetic below would be wrong. */
    bool exfat = v->fs.fs_type == FS_EXFAT;
    if (exfat != (probed.vbr.fs_type == BC_FS_EXFAT) ||
        v->fs.csize != probed.vbr.sectors_per_cluster ||
        v->fs.database != probed.vbr.data_lba ||
        v->fs.n_fatent != probed.vbr.cluster_count + 2) {
        fs_unmount(ctx);
        return BC_ERR_TRANSIENT;
    }
    return BC_OK;
}

static bc_err_t fs_dir_open(void *ctx, const char *path)
{
    bc_fatvol_t *v = (bc_fatvol_t *)ctx;
    char full[BC_PATH_MAX + 4];

    if (!v->mounted) {
        return BC_ERR_STATE;
    }
    fs_dir_close(ctx);
    if (!make_path(v, path, full, sizeof(full))) {
        return BC_ERR_ARG;
    }
    clear_faults(v);
    FRESULT fr = f_opendir(&v->dir, full);
    if (fr != FR_OK) {
        return map_fr(v, fr);
    }
    v->dir_open = true;
    return BC_OK;
}

static bc_err_t fs_dir_read(void *ctx, bc_dirent_t *out)
{
    bc_fatvol_t *v = (bc_fatvol_t *)ctx;

    if (!v->dir_open) {
        return BC_ERR_STATE;
    }
    clear_faults(v);
    FRESULT fr = f_readdir(&v->dir, &v->fno);
    if (fr != FR_OK) {
        return map_fr(v, fr);
    }
    size_t len = strlen(v->fno.fname);
    if (len >= sizeof(out->name)) {
        len = sizeof(out->name) - 1;
    }
    memcpy(out->name, v->fno.fname, len);
    out->name[len] = '\0';
    out->size = (uint64_t)v->fno.fsize;
    out->is_dir = (v->fno.fattrib & AM_DIR) != 0;
    return BC_OK;
}

static bc_err_t fs_file_open(void *ctx, const char *path, bc_file_info_t *out)
{
    bc_fatvol_t *v = (bc_fatvol_t *)ctx;
    char full[BC_PATH_MAX + 4];

    if (!v->mounted) {
        return BC_ERR_STATE;
    }
    fs_file_close(ctx);
    if (!make_path(v, path, full, sizeof(full))) {
        return BC_ERR_ARG;
    }
    clear_faults(v);
    FRESULT fr = f_open(&v->fil, full, FA_READ);
    if (fr != FR_OK) {
        return map_fr(v, fr);
    }
    v->file_open = true;
    if (out != NULL) {
        out->size = (uint64_t)f_size(&v->fil);
        out->start_cluster = (uint32_t)v->fil.obj.sclust;
    }
    return BC_OK;
}

static bc_err_t fs_file_extents(void *ctx, bc_extent_t *ext, unsigned max, unsigned *n, bool *bounding)
{
    bc_fatvol_t *v = (bc_fatvol_t *)ctx;

    *n = 0;
    *bounding = false;
    if (!v->file_open) {
        return BC_ERR_STATE;
    }
    uint64_t size = (uint64_t)f_size(&v->fil);
    if (size == 0 || max == 0) {
        return BC_OK;
    }

    uint32_t spc = v->fs.csize;
    uint64_t bcs = (uint64_t)spc * BC_SECTOR_SIZE;
    uint64_t nclust = (size + bcs - 1) / bcs;
    uint64_t base = (uint64_t)v->vol.part_start + (uint64_t)v->fs.database;
    uint64_t lo = UINT64_MAX, hi = 0;
    uint32_t run_start = 0, run_len = 0;
    unsigned cnt = 0;
    bool overflow = false;
    bc_err_t err = BC_OK;

    clear_faults(v);
    /* Walk the cluster chain with forward seeks. Seeking to the end of
     * cluster k leaves FIL.clust on cluster k and reads no file data; for a
     * contiguous exFAT file FatFs does not even read the FAT. */
    for (uint64_t k = 0; k <= nclust; k++) {
        uint32_t cl = 0;
        if (k < nclust) {
            uint64_t target = (k + 1) * bcs;
            if (target > size) {
                target = size;
            }
            FRESULT fr = f_lseek(&v->fil, (FSIZE_t)target);
            if (fr != FR_OK) {
                err = map_fr(v, fr);
                break;
            }
            cl = (uint32_t)v->fil.clust;
            if (cl < 2 || cl >= v->fs.n_fatent) {
                err = BC_ERR_TRANSIENT;
                break;
            }
            if (run_len != 0 && cl == run_start + run_len) {
                run_len++;
                continue;
            }
        }
        if (run_len != 0) {                  /* close the current run */
            uint64_t lba = base + (uint64_t)(run_start - 2) * spc;
            uint64_t end = lba + (uint64_t)run_len * spc;
            if (end > 0xFFFFFFFFu) {
                err = BC_ERR_TRANSIENT;
                break;
            }
            if (lba < lo) {
                lo = lba;
            }
            if (end > hi) {
                hi = end;
            }
            if (cnt < max) {
                ext[cnt].lba = (uint32_t)lba;
                ext[cnt].count = (uint32_t)(end - lba);
                cnt++;
            } else {
                overflow = true;
            }
        }
        run_start = cl;
        run_len = 1;
    }

    FRESULT back = f_lseek(&v->fil, 0);
    if (err == BC_OK && back != FR_OK) {
        err = map_fr(v, back);
    }
    if (err != BC_OK) {
        return err;
    }
    if (overflow) {
        ext[0].lba = (uint32_t)lo;
        ext[0].count = (uint32_t)(hi - lo);
        *n = 1;
        *bounding = true;
    } else {
        *n = cnt;
    }
    return BC_OK;
}

static bc_err_t fs_file_read(void *ctx, uint64_t offset, void *buf, uint32_t len)
{
    bc_fatvol_t *v = (bc_fatvol_t *)ctx;
    UINT got = 0;

    if (!v->file_open) {
        return BC_ERR_STATE;
    }
    if (offset + len > (uint64_t)f_size(&v->fil)) {
        return BC_ERR_ARG;
    }
    clear_faults(v);
    if ((uint64_t)f_tell(&v->fil) != offset) {
        FRESULT fr = f_lseek(&v->fil, (FSIZE_t)offset);
        if (fr != FR_OK) {
            return map_fr(v, fr);
        }
    }
    FRESULT fr = f_read(&v->fil, buf, (UINT)len, &got);
    if (fr != FR_OK) {
        return map_fr(v, fr);
    }
    /* A short read inside the file means the cluster chain ended early. */
    return got == len ? BC_OK : BC_ERR_TRANSIENT;
}

static const bc_fs_ops_t s_ops = {
    .mount = fs_mount,
    .unmount = fs_unmount,
    .dir_open = fs_dir_open,
    .dir_read = fs_dir_read,
    .dir_close = fs_dir_close,
    .file_open = fs_file_open,
    .file_extents = fs_file_extents,
    .file_read = fs_file_read,
    .file_close = fs_file_close,
};

/* ---- lifetime ---------------------------------------------------------- */

bc_err_t bc_fatvol_init(bc_fatvol_t *v, const bc_blkdev_t *dev, uint8_t pdrv)
{
    if (v == NULL || dev == NULL || dev->read == NULL || pdrv >= FF_VOLUMES) {
        return BC_ERR_ARG;
    }
    if (s_slot[pdrv] != NULL && s_slot[pdrv] != v) {
        return BC_ERR_STATE;                 /* drive number already taken */
    }
    memset(v, 0, sizeof(*v));
    v->dev = dev;
    v->pdrv = pdrv;
    v->bound = true;
    s_slot[pdrv] = v;
    return BC_OK;
}

void bc_fatvol_deinit(bc_fatvol_t *v)
{
    if (v == NULL || !v->bound) {
        return;
    }
    fs_unmount(v);
    if (v->pdrv < FF_VOLUMES && s_slot[v->pdrv] == v) {
        s_slot[v->pdrv] = NULL;
    }
    v->bound = false;
}

bc_fs_t bc_fatvol_fs(bc_fatvol_t *v)
{
    bc_fs_t fs;
    fs.ops = &s_ops;
    fs.ctx = v;
    return fs;
}
