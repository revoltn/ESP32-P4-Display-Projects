/*
 * blink_core: the read-only view of a volume that the clip scan works through.
 * SPDX-License-Identifier: MIT
 *
 * There is no operation here that changes the volume. bc_fatfs.c implements
 * the interface on top of FatFs; a purpose-built exFAT reader (the design's
 * fallback) or a test double can implement it just as well.
 *
 * Paths are relative to the volume root, use '/' and have no leading slash:
 * "blink/26-04/26-04-28/04-38-40_garage_001.mp4".
 *
 * At most one directory and one file are open at a time per instance.
 */
#ifndef BC_FS_H
#define BC_FS_H

#include "bc_blkdev.h"
#include "bc_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char     name[BC_NAME_MAX];   /* UTF-8; empty at the end of the directory */
    uint64_t size;
    bool     is_dir;
} bc_dirent_t;

typedef struct {
    uint64_t size;
    uint32_t start_cluster;       /* 0 for an empty file */
} bc_file_info_t;

typedef struct {
    /*
     * Read the volume afresh. Everything cached from an earlier mount is
     * dropped, because the Sync Module changes the card underneath (rule A8).
     *   BC_OK            mounted; *vol describes the volume
     *   BC_ERR_NO_FS     the card holds no FAT/exFAT volume (*vol->scheme says more)
     *   BC_ERR_IO        the card could not be read
     *   BC_ERR_TRANSIENT the structures did not make sense this time
     */
    bc_err_t (*mount)(void *ctx, bc_volume_t *vol);
    void     (*unmount)(void *ctx);

    /* BC_ERR_NOT_FOUND if the path does not exist or is not a directory. */
    bc_err_t (*dir_open)(void *ctx, const char *path);
    /* Next entry; out->name[0] == 0 at the end. "." and ".." are not returned. */
    bc_err_t (*dir_read)(void *ctx, bc_dirent_t *out);
    void     (*dir_close)(void *ctx);

    /* BC_ERR_NOT_FOUND if the path does not exist or is a directory. */
    bc_err_t (*file_open)(void *ctx, const char *path, bc_file_info_t *out);
    /*
     * Where the open file's data lies on the card, as runs of absolute LBAs.
     * If the file has more than max runs, one run covering all of them is
     * returned and *bounding is set: a superset, which is safe for "was this
     * written to".
     */
    bc_err_t (*file_extents)(void *ctx, bc_extent_t *ext, unsigned max, unsigned *n, bool *bounding);
    /* Read exactly len bytes at offset of the open file. */
    bc_err_t (*file_read)(void *ctx, uint64_t offset, void *buf, uint32_t len);
    void     (*file_close)(void *ctx);
} bc_fs_ops_t;

typedef struct {
    const bc_fs_ops_t *ops;
    void *ctx;
} bc_fs_t;

#ifdef __cplusplus
}
#endif

#endif /* BC_FS_H */
