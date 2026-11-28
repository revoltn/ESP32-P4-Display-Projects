/*
 * blink_core: the readiness rule and the clip table.
 * SPDX-License-Identifier: MIT
 *
 * bc_ready_decide() is the rule "when is a clip ready" from design section
 * 3.6 as one pure function. The clip table is the device's working memory:
 * one entry per .mp4 file in the folders still being walked. It lives in RAM
 * (PSRAM on the device); nothing about it is written to the card, and the hub
 * stays the source of truth for what has been archived.
 *
 * A "day" is a day folder (blink/YY-MM/YY-MM-DD) or, in the month-folder
 * layout, the files of one day inside blink/YY-MM. Days are identified by
 * day_key = yymmdd in decimal, which sorts in date order, together with the
 * root they are under (bc_root_t): blink/26-04/26-04-28 and
 * blink_backup/26-04/26-04-28 are two different days with the same day_key.
 */
#ifndef BC_CLIPS_H
#define BC_CLIPS_H

#include "bc_blkdev.h"
#include "bc_journal.h"
#include "bc_mp4.h"
#include "bc_sm2path.h"
#include "bc_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- the readiness rule ------------------------------------------------ */

/* Why a clip is not ready. BC_WHY_NONE means it is. */
typedef enum {
    BC_WHY_NONE = 0,
    BC_WHY_NOT_CLIP,        /* rule 1: not an .mp4 in a dated folder of blink/ (or blink_backup/) */
    BC_WHY_TOO_SMALL,       /* rule 2: under the minimum size */
    BC_WHY_FIRST_SIGHTING,  /* rule 3: no earlier observation to compare with */
    BC_WHY_SIZE_CHANGED,    /* rule 3 */
    BC_WHY_MOVED,           /* rule 3: the first cluster changed */
    BC_WHY_HOST_WROTE,      /* rule 4: the journal shows a write into the file */
    BC_WHY_JOURNAL_LOST,    /* rule 4: the journal cannot prove there was none */
    BC_WHY_SETTLING,        /* rule 3: unchanged, but not yet for long enough */
    BC_WHY_NEED_MP4_CHECK,  /* rules 1-4 hold; rule 5 has not been evaluated yet */
    BC_WHY_MP4_INVALID,     /* rule 5: the boxes do not tile, or one is missing */
    BC_WHY_OPEN_FAILED,     /* the file could not be opened or read this scan */
    BC_WHY_SCAN_DISCARDED,  /* the host wrote during the scan that looked at it */
    BC_WHY_HUB_REFUSED,     /* the hub will not take this file as it is (query "rejected",
                               a final 422, 400, 413); tried again only if the file changes */
    BC_WHY__COUNT
} bc_why_t;

typedef struct {
    uint32_t min_size;      /* rule 2: 65536 (A5) */
    uint32_t stable_ms;     /* rule 3: 10000 (A6, A17) */
} bc_ready_cfg_t;

typedef struct {
    bool     dated_mp4;     /* rule 1, decided by where the scan found the file */
    uint64_t size;          /* this observation */
    uint32_t start_cluster;
    bool     have_prev;     /* an earlier observation exists */
    uint64_t prev_size;
    uint32_t prev_cluster;
    bc_ms_t  prev_ms;       /* when it was made */
    bc_ms_t  now_ms;
    bc_jverdict_t journal;  /* writes into the file's sectors since then */
    bool     mp4_checked;   /* rule 5 has been evaluated */
    bc_mp4_result_t mp4;
} bc_ready_in_t;

/*
 * The rule. Returns the first reason the clip is not ready, in rule order, or
 * BC_WHY_NONE. BC_WHY_NEED_MP4_CHECK means: everything cheap holds, read the
 * box headers and ask again with mp4_checked set.
 */
bc_why_t bc_ready_decide(const bc_ready_cfg_t *cfg, const bc_ready_in_t *in);

const char *bc_why_str(bc_why_t why);

/* ---- the clip table ---------------------------------------------------- */

typedef enum {
    BC_CLIP_FREE = 0,
    BC_CLIP_PENDING,        /* seen, not yet proven complete */
    BC_CLIP_READY,          /* passes the readiness rule; the hub has not been asked */
    BC_CLIP_QUEUED,         /* the hub wants it, from upload_offset on */
    BC_CLIP_UPLOADING,      /* handed to the uploader */
    BC_CLIP_DONE,           /* the hub holds it */
    BC_CLIP_SMALL,          /* under the minimum size: ignored unless it grows */
    BC_CLIP_QUARANTINED     /* stable for a long time but never a valid MP4 */
} bc_clip_state_t;

#define BC_CLIP_F_EXT_BOUNDING 0x01u   /* ext[0] is a bounding range, not exact runs */
#define BC_CLIP_F_NAME_PARSED  0x02u   /* epoch_s comes from the file name */
#define BC_CLIP_F_OBSERVED     0x04u   /* size and start_cluster are a valid earlier observation */
#define BC_CLIP_F_STABLE_BAD   0x08u   /* stable but MP4-invalid since bad_since_ms */
#define BC_CLIP_F_CRC_VALID    0x10u   /* crc32 is the CRC of the file as validated (this gen) */

typedef struct {
    uint8_t  state;          /* bc_clip_state_t */
    uint8_t  layout;         /* bc_sm2_layout_t */
    uint8_t  why;            /* bc_why_t: last reason it was not ready */
    uint8_t  mp4;            /* bc_mp4_result_t of the last box check */
    uint8_t  flags;          /* BC_CLIP_F_* */
    uint8_t  n_ext;
    uint8_t  attempts;       /* failed upload attempts in a row (drives the back-off) */
    uint8_t  rejects;        /* times the hub rejected this file's content */
    uint8_t  root;           /* bc_root_t: found under blink/ or blink_backup/ */
    uint32_t gen;            /* bumped whenever the entry's file identity is reset */
    uint32_t day_key;        /* yymmdd */
    uint32_t name_hash;
    uint32_t start_cluster;
    uint32_t obs_mark;       /* journal mark of the scan that began the observation */
    uint32_t seen_scan;      /* id of the last scan that listed the file */
    uint32_t touched_scan;   /* id of the last scan that changed the entry */
    uint32_t crc32;          /* valid with BC_CLIP_F_CRC_VALID */
    uint64_t size;
    uint64_t upload_offset;
    int64_t  epoch_s;        /* UTC time used for newest-first ordering */
    bc_ms_t  obs_ms;         /* start of the current observation */
    bc_ms_t  bad_since_ms;   /* first time it was stable but MP4-invalid */
    bc_ms_t  retry_at_ms;    /* earliest next upload attempt */
    bc_extent_t ext[BC_CLIP_MAX_EXT];
    char     name[BC_CLIP_NAME_MAX];
} bc_clip_t;

/* A day whose clips are all archived and which is not one of the two newest:
 * its entries are dropped and only this summary is kept, so that a long
 * backlog does not need a table entry per file. The fingerprint notices files
 * that appear, disappear or change size later. */
typedef struct {
    uint32_t day_key;
    uint32_t files;
    uint32_t fingerprint;
    uint8_t  root;           /* bc_root_t */
} bc_sealed_day_t;

typedef struct {
    uint32_t pending, ready, queued, uploading, done, small, quarantined;
    uint32_t backup;         /* entries (any state above) found under blink_backup/ */
    uint32_t backup_done;    /* ... of which the hub holds */
} bc_clip_counts_t;

typedef struct {
    bc_clip_t *clips;
    uint32_t   capacity;
    uint32_t   used;
    bc_sealed_day_t *sealed;
    uint32_t   sealed_capacity;
    uint32_t   sealed_used;
    uint32_t   root_used[BC_ROOT_COUNT];   /* entries in use per root */
    bc_volume_t vol;          /* the volume the entries belong to */
    bool       vol_valid;
    uint32_t   cursor_day;    /* blink/ only: every day before this one is complete; 0 = none yet.
                                 blink_backup/ has no cursor (bc_scan.h) */
    uint32_t   scan_id;       /* id of the last scan */
    uint32_t   gen_counter;
    bc_lock_t  lock;          /* guards every field; taken by the functions below */
} bc_cliptab_t;

/*
 * clips / capacity: entry storage owned by the caller (about 230 bytes each).
 * sealed / sealed_capacity: storage for day summaries (12 bytes each); may be
 * NULL / 0, in which case days are never sealed.
 * lock: hooks, or NULL when one task does everything.
 */
void bc_cliptab_init(bc_cliptab_t *t, bc_clip_t *clips, uint32_t capacity,
                     bc_sealed_day_t *sealed, uint32_t sealed_capacity, const bc_lock_t *lock);

/* Forget every clip and day (new volume). cursor_day: where the walk of blink/ starts, 0 = everywhere. */
void bc_cliptab_reset(bc_cliptab_t *t, const bc_volume_t *vol, uint32_t cursor_day);

/* Forget every clip and day summary of one root (blink_backup/ when its
 * archiving is switched off). An upload in flight for one of them is void
 * (bc_upload_finish ignores it). Returns the number of entries dropped. */
unsigned bc_cliptab_drop_root(bc_cliptab_t *t, bc_root_t root);

void bc_cliptab_counts(bc_cliptab_t *t, bc_clip_counts_t *out);

/* Copy of the entry in slot index (0 .. capacity-1). False if the slot is free.
 * For status pages and tests. */
bool bc_cliptab_get(bc_cliptab_t *t, uint32_t index, bc_clip_t *out);

/* Find by volume-relative path and copy. For tests and tools. */
bool bc_cliptab_find_path(bc_cliptab_t *t, const char *path, bc_clip_t *out);

/* Build the volume-relative path of an entry. Returns its length, 0 if it does not fit. */
size_t bc_clip_path(const bc_clip_t *c, char *buf, size_t buf_size);

const char *bc_clip_state_str(bc_clip_state_t s);

/* FNV-1a, the hash used for names and day fingerprints. */
uint32_t bc_hash_str(const char *s);

/* ---- internal to bc_scan.c and bc_upload.c: call with the lock held ----- */
bc_clip_t *bc_cliptab_find_locked(bc_cliptab_t *t, uint8_t root, uint32_t day_key, uint8_t layout,
                                  const char *name);
bc_clip_t *bc_cliptab_add_locked(bc_cliptab_t *t, uint8_t root, uint32_t day_key, uint8_t layout,
                                 const char *name);
void       bc_cliptab_remove_locked(bc_cliptab_t *t, bc_clip_t *c);
/* Start a new observation of the file: it must be seen unchanged again later. */
void       bc_clip_reset_observation(bc_cliptab_t *t, bc_clip_t *c);
bc_sealed_day_t *bc_cliptab_sealed_find_locked(bc_cliptab_t *t, uint8_t root, uint32_t day_key);
void       bc_cliptab_sealed_remove_locked(bc_cliptab_t *t, uint8_t root, uint32_t day_key);

#ifdef __cplusplus
}
#endif

#endif /* BC_CLIPS_H */
