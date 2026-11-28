/*
 * blink_core: the clip scan.
 * SPDX-License-Identifier: MIT
 *
 * One call to bc_scan_run() mounts the volume read-only, walks blink/ from the
 * newest day back to the cursor, updates the clip table and applies the
 * readiness rule. It never looks inside .tmp or .recs, and it has no way to
 * write.
 *
 * blink_backup/ (the Sync Module's daily backup while a plan or trial is
 * active) is walked too when bc_scan_set_backup() switched it on, which the
 * firmware does from the hub's system.card.archive_backup_folder. Its clips go
 * through the same layout parsing and readiness rule as those of blink/ and
 * are uploaded under their own paths ("blink_backup/..."). Switched off, the
 * folder is not opened and every entry from it is forgotten at the next scan
 * (or at once with bc_cliptab_drop_root()).
 *
 * blink_backup/ has no cursor. A backup is written in one go, a day after the
 * clips it holds, with their dates; those dates are at or before the cursor of
 * blink/, and nothing is known about the order in which the module writes the
 * days of a backup, or whether it adds to an older day later. Any cursor could
 * therefore hide a clip. Every day folder of it is listed on every scan
 * instead; finished days are kept as summaries (sealed, as in blink/), so the
 * table holds entries only for the newest two days and for days with work
 * left. After a restart its clips are proven and asked about again (the hub
 * answers "held" for each). Backup entries may take at most backup_max_pct of
 * the table, so a large backup cannot crowd out new clips of blink/.
 *
 * A scan during which the host writes anything is thrown away: observations it
 * made are forgotten and nothing becomes ready because of it.
 */
#ifndef BC_SCAN_H
#define BC_SCAN_H

#include "bc_clips.h"
#include "bc_drive.h"
#include "bc_fs.h"
#include "bc_journal.h"
#include "bc_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Days (day folders, or days inside a month folder) one scan keeps track of,
 * both roots together (blink/ is walked first). With more than this on the
 * card the oldest are left for later scans. */
#ifndef BC_SCAN_MAX_DAYS
#define BC_SCAN_MAX_DAYS 400
#endif

typedef struct {
    bc_ready_cfg_t ready;         /* minimum size and stability interval */
    uint32_t quarantine_ms;       /* stable but never a valid MP4 for this long: give up (10 min) */
    uint32_t bad_recheck_ms;      /* how often to look again at such a file meanwhile (30 s) */
    uint32_t max_dir_entries;     /* entries read from one directory before giving up (50000) */
    bool     archive_backup;      /* walk blink_backup/ too (false; bc_scan_set_backup) */
    uint8_t  backup_max_pct;      /* share of the table blink_backup/ may use (75) */
} bc_scan_cfg_t;

typedef struct {
    bc_err_t status;              /* BC_OK            walked (see complete)
                                     BC_ERR_NO_FS     no FAT/exFAT volume on the card
                                     BC_ERR_NOT_FOUND volume mounted but it has no blink/ folder
                                     BC_ERR_ABORTED   the host wrote (or the abort hook fired): discarded
                                     BC_ERR_IO        the card failed
                                     BC_ERR_TRANSIENT the structures did not make sense this time */
    bool     complete;            /* every folder from the cursor on was listed without error
                                     (and all of blink_backup/ when it is walked) */
    bool     volume_changed;      /* different volume than the table knew: table and cursor were reset */
    bool     table_full;          /* some files found no free entry (or blink_backup/ reached its share) */
    bool     cursor_moved;        /* persist the cursor record */
    bool     backup_on;           /* blink_backup/ was part of this scan */
    bool     backup_found;        /* ... and the folder exists */
    bc_volume_t vol;              /* what was found on the card */
    uint32_t cursor_day;          /* of blink/ */
    uint32_t months, days, sealed_days;   /* both roots */
    uint32_t clips;               /* .mp4 files seen in dated folders, both roots */
    uint32_t backup_clips;        /* ... of which under blink_backup/ */
    uint32_t backup_dropped;      /* entries forgotten because blink_backup/ is switched off */
    uint32_t ignored;             /* entries that are neither a dated folder nor a clip */
    uint32_t skipped_dirs;        /* .tmp and the like, never entered */
    uint32_t long_names;          /* clips skipped because the name does not fit BC_CLIP_NAME_MAX */
    uint32_t opened;              /* files opened for a close look */
    uint32_t mp4_checks;
    uint32_t transient_errors;
    uint32_t newly_ready;
    uint32_t removed;             /* entries dropped because the file is gone */
    uint32_t recheck_in_ms;       /* 0, or when the next scan would be useful */
    bc_clip_counts_t counts;      /* the table after this scan */
} bc_scan_result_t;

typedef struct {
    uint32_t day_key;
    uint32_t files;
    uint32_t fingerprint;
    uint8_t  flags;
    uint8_t  root;                /* bc_root_t */
} bc_scan_day_t;

/* What one scan learned about one root. */
typedef struct {
    bool     walked;              /* part of this scan */
    bool     found;               /* the root folder exists */
    bool     incomplete;          /* a listing under it failed */
    bool     truncated;           /* more months or days than the workspace holds */
    uint32_t first_day;           /* its days: days[first_day .. first_day + n_days), newest first */
    uint32_t n_days;
} bc_scan_root_t;

/* Scan context: about 9 KiB. Keep it in static or heap memory. */
typedef struct {
    bc_fs_t        fs;
    bc_cliptab_t  *tab;
    const bc_journal_t *journal;  /* may be NULL: rule 4 then always holds */
    bc_scan_cfg_t  cfg;
    bool         (*abort)(void *ctx);   /* optional extra reason to stop */
    void          *abort_ctx;
    /* workspace */
    bc_dirent_t    ent;
    char           path[BC_PATH_MAX];
    uint16_t       months[BC_SCAN_MAX_MONTHS];
    bc_scan_day_t  days[BC_SCAN_MAX_DAYS];
    uint32_t       n_days;
    uint32_t       scan_id;
    uint32_t       mark;
    bc_ms_t        now;
    bc_scan_root_t roots[BC_ROOT_COUNT];
    uint8_t        root;          /* the root being walked */
    uint32_t       walk_cursor;   /* its cursor: blink/'s, or 0 for blink_backup/ */
    uint32_t       backup_cap;    /* entries blink_backup/ may hold */
    bool           stop;          /* a reason to stop walking has been seen */
    bool           unsealed;      /* an archived day changed and was reopened */
    bc_err_t       fatal;
    bc_err_t       read_err;
    bc_scan_result_t *res;
} bc_scan_t;

/* Design values: 64 KiB, 10 s, 10 minutes, 30 s, 50000 entries; blink_backup/
 * off, at most 75 % of the table when on. */
void bc_scan_cfg_default(bc_scan_cfg_t *cfg);

/* cfg NULL = defaults. journal may be NULL. */
void bc_scan_init(bc_scan_t *s, bc_fs_t fs, bc_cliptab_t *tab, const bc_journal_t *journal,
                  const bc_scan_cfg_t *cfg);

/* Optional: a function polled during the scan; returning true abandons it. */
void bc_scan_set_abort(bc_scan_t *s, bool (*abort)(void *ctx), void *ctx);

/* Walk blink_backup/ from the next scan on (or stop doing so). Call it from
 * the task that runs the scans, between two of them. */
void bc_scan_set_backup(bc_scan_t *s, bool on);

/* Run one scan. now is the time taken as "when this scan looked". */
void bc_scan_run(bc_scan_t *s, bc_ms_t now, bc_scan_result_t *res);

/* How the drive state machine should be told the scan ended. */
bc_scan_end_t bc_scan_end_kind(const bc_scan_result_t *res);

#ifdef __cplusplus
}
#endif

#endif /* BC_SCAN_H */
