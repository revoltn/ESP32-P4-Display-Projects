/*
 * blink_core: the Sync Module 2's folder and file naming.
 * SPDX-License-Identifier: MIT
 *
 * Two layouts are known (research findings 2.2):
 *
 *   day folders    blink/YY-MM/YY-MM-DD/HH-MM-SS_<camera>_<seq>.mp4     seen in 2026
 *   month folders  blink/YY-MM/DD-HH-MM-SS_<camera>_<cameraID>.mp4     Blink's own page
 *
 * All times are UTC. The camera name is whatever the Blink app holds with
 * spaces removed; it may contain underscores, so a name is parsed by anchoring
 * on the leading time and on the trailing "_<digits>.mp4".
 *
 * While a Blink plan or trial is active the Sync Module writes no clip to
 * blink/; once a day it writes a backup of the day's clips into blink_backup/
 * at the volume root, with the same folders and names (research findings 2.3,
 * Blink's "Clip Backup" page). The hub accepts those paths when its
 * system.card.archive_backup_folder is on (hub/blink_hub/sm2.py, ingest.py).
 * The SM2 also keeps blink/.tmp/ (recordings in progress) and blink/.recs/
 * (seen in spike S2); neither is ever walked.
 *
 * The layout knowledge and the file-name pattern are adapted from BlinkPi's
 * sm2.py (MIT, github.com/OVR92/BlinkPi, commit 0e5d5e2), which uses the regular
 * expression ^(\d{2})-(\d{2})-(\d{2})_(.+)_(\d+)\.mp4$ case-insensitively.
 */
#ifndef BC_SM2PATH_H
#define BC_SM2PATH_H

#include "bc_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BC_SM2_ROOT_DIR   "blink"
#define BC_SM2_TMP_DIR    ".tmp"
#define BC_SM2_RECS_DIR   ".recs"
#define BC_SM2_BACKUP_DIR "blink_backup"

/* The folders at the volume root that hold clips. */
typedef enum {
    BC_ROOT_BLINK = 0,        /* blink/: each clip as it is recorded */
    BC_ROOT_BACKUP = 1,       /* blink_backup/: the daily backup of a plan or trial */
    BC_ROOT_COUNT
} bc_root_t;

/* "blink" or "blink_backup": the first component of the root's paths. */
const char *bc_sm2_root_dir(bc_root_t root);

/* A short tag for the console and the screen: "blink" or "backup". */
const char *bc_sm2_root_tag(bc_root_t root);

typedef enum {
    BC_SM2_LAYOUT_NONE = 0,
    BC_SM2_LAYOUT_DAY = 1,    /* blink/YY-MM/YY-MM-DD/<file> */
    BC_SM2_LAYOUT_MONTH = 2   /* blink/YY-MM/<file> with the day in the file name */
} bc_sm2_layout_t;

/* Fields of a clip's file name. */
typedef struct {
    uint8_t  day;             /* month-folder layout only, else 0 */
    uint8_t  hour, minute, second;
    uint64_t seq;             /* sequence number (day layout) or camera id (month layout) */
    uint16_t camera_off;      /* camera name: offset and length inside the file name */
    uint16_t camera_len;
} bc_sm2_name_t;

/* A fully parsed clip path. */
typedef struct {
    bc_sm2_layout_t layout;
    uint8_t  root;            /* bc_root_t: blink/ or blink_backup/ */
    uint16_t year;            /* 2000..2099 */
    uint8_t  month, day, hour, minute, second;   /* UTC */
    int64_t  epoch_s;         /* seconds since 1970-01-01T00:00:00Z */
    uint32_t day_key;         /* yy*10000 + mm*100 + dd, e.g. 260428 */
    uint64_t seq;
    uint16_t camera_off;      /* camera name: offset and length inside the path */
    uint16_t camera_len;
} bc_sm2_clip_t;

/* day_key helpers: 260428 = 28 April 2026. */
#define BC_DAY_KEY(yy, mm, dd) ((uint32_t)(yy) * 10000u + (uint32_t)(mm) * 100u + (uint32_t)(dd))
#define BC_DAY_KEY_YY(k) ((uint8_t)((k) / 10000u))
#define BC_DAY_KEY_MM(k) ((uint8_t)(((k) / 100u) % 100u))
#define BC_DAY_KEY_DD(k) ((uint8_t)((k) % 100u))
#define BC_MONTH_KEY(yy, mm) ((uint16_t)((yy) * 100u + (mm)))    /* 2604 */

/* True for a calendar date that exists (leap years included). */
bool bc_date_valid(unsigned year, unsigned month, unsigned day);

/* UTC calendar time to seconds since the Unix epoch. No validation. */
int64_t bc_utc_to_epoch(unsigned year, unsigned month, unsigned day,
                        unsigned hour, unsigned minute, unsigned second);

/* "YY-MM" with a month of 01..12. */
bool bc_sm2_parse_month_dir(const char *name, uint8_t *yy, uint8_t *mm);

/* "YY-MM-DD" naming a real date. */
bool bc_sm2_parse_day_dir(const char *name, uint8_t *yy, uint8_t *mm, uint8_t *dd);

/* Ends in ".mp4" (any case) with at least one character before it. */
bool bc_sm2_is_mp4_name(const char *name);

/* Folder names never entered inside a root: ".tmp", ".recs" and "blink_backup"
 * (any case, because exFAT and FAT compare names without case). The roots
 * themselves are listed by name from the volume root, never found this way. */
bool bc_sm2_is_skipped_dir(const char *name);

/* Case-insensitive ASCII comparison, as the filesystems themselves do. */
bool bc_sm2_name_equal(const char *a, const char *b);

/* "HH-MM-SS_<camera>_<seq>.mp4" */
bool bc_sm2_parse_day_layout_name(const char *name, bc_sm2_name_t *out);

/* "DD-HH-MM-SS_<camera>_<id>.mp4", id letters or digits (seq = its value if all digits, else 0) */
bool bc_sm2_parse_month_layout_name(const char *name, bc_sm2_name_t *out);

/* The scan's looser test for a file directly in a month folder: "DD-...mp4"
 * with DD 01..31. The device does not judge names (the hub does); it only
 * needs the day to book the file under. */
bool bc_sm2_month_file_day(const char *name, uint8_t *dd);

/*
 * Parse a path relative to the volume root, for example
 * "blink/26-04/26-04-28/04-38-40_front_door_001.mp4" or the same under
 * "blink_backup/" (out->root says which, as the hub's sm2.parse() flags
 * backup=True). A leading "/" is accepted. Returns false for anything that is
 * not a clip in one of the two layouts, including everything under ".tmp" and
 * ".recs". Whether a backup clip is wanted is the caller's decision.
 */
bool bc_sm2_parse_path(const char *path, bc_sm2_clip_t *out);

/*
 * Copy a camera name replacing every byte outside [A-Za-z0-9._-] with '_'
 * (BlinkPi's rule for names used in destination paths). Returns the number of
 * bytes written, not counting the NUL; the result is truncated to fit.
 */
size_t bc_sm2_sanitize(const char *src, size_t src_len, char *dst, size_t dst_size);

#ifdef __cplusplus
}
#endif

#endif /* BC_SM2PATH_H */
