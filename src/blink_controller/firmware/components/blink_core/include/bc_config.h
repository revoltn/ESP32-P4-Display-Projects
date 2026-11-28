/*
 * blink_core: hardware-independent core of the blink_controller firmware.
 * SPDX-License-Identifier: MIT
 *
 * Compile-time configuration. Everything here can be overridden with -D.
 */
#ifndef BC_CONFIG_H
#define BC_CONFIG_H

/*
 * BC_CARD_WRITE
 *   0 (default): the read-only build. The block-device interface has no write
 *                member, the write gate has no "device exclusive" branch and the
 *                drive state machine has no cleanup cycle. Code that could send a
 *                write to the card does not exist in the binary.
 *   1:           adds the pieces the cleanup window needs (design section 3.6,
 *                "Cleanup"). Nothing in this repository builds firmware with 1 yet.
 */
#ifndef BC_CARD_WRITE
#define BC_CARD_WRITE 0
#endif

/* The only sector size an SD card presents. */
#define BC_SECTOR_SIZE 512u

/* Longest directory-entry name handed out by the filesystem layer, in bytes,
 * including the terminating NUL. Matches FatFs FF_LFN_BUF + 1. */
#ifndef BC_NAME_MAX
#define BC_NAME_MAX 256
#endif

/* Longest clip file name kept in the clip table, including the NUL. Longer
 * names are counted and skipped. "HH-MM-SS_" + camera + "_NNN.mp4" leaves about
 * 100 bytes for the camera name. */
#ifndef BC_CLIP_NAME_MAX
#define BC_CLIP_NAME_MAX 128
#endif

/* Longest volume-relative path: "blink_backup/YY-MM/YY-MM-DD/" is 28 bytes
 * ("blink/YY-MM/YY-MM-DD/" 21). */
#define BC_PATH_MAX (32 + BC_CLIP_NAME_MAX)

/* Extents (runs of sectors) remembered per clip. A file with more fragments is
 * tracked by one bounding range, which is conservative. */
#ifndef BC_CLIP_MAX_EXT
#define BC_CLIP_MAX_EXT 4
#endif

/* Month folders considered in one scan (newest first). */
#ifndef BC_SCAN_MAX_MONTHS
#define BC_SCAN_MAX_MONTHS 64
#endif

/* Upper bound on top-level MP4 boxes walked before giving up. Fragmented MP4
 * has two boxes per fragment, so this is generous on purpose. */
#ifndef BC_MP4_MAX_BOXES
#define BC_MP4_MAX_BOXES 4096
#endif

#endif /* BC_CONFIG_H */
