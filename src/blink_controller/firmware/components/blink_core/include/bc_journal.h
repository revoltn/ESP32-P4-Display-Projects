/*
 * blink_core: write journal and idle timer.
 * SPDX-License-Identifier: MIT
 *
 * The SD transaction wrapper reports every write the USB host makes. The
 * journal keeps the most recent ones in a ring so that the clip scan can ask
 * "was anything written into this file since I last looked?" (readiness rule 4)
 * and the drive state machine can ask "how long has the host been quiet?".
 *
 * Every noted write gets a sequence number. A "mark" is simply the sequence
 * number of the newest write at some moment; questions are asked relative to a
 * mark. When the ring has dropped writes newer than the mark, the answer is
 * BC_J_UNKNOWN and the caller must assume the worst.
 *
 * Sequential writes are merged into one entry, so a clip written in 8 KiB
 * chunks takes a handful of entries, not hundreds.
 */
#ifndef BC_JOURNAL_H
#define BC_JOURNAL_H

#include "bc_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t lba;
    uint32_t count;       /* sectors; 0 marks an unused slot */
    uint32_t seq_first;   /* sequence number of the first write merged in */
    uint32_t seq_last;    /* ... and of the last one */
    bc_ms_t  t_last;      /* time of the last write merged in */
} bc_jentry_t;

typedef struct {
    bc_jentry_t *ring;
    uint32_t capacity;
    uint32_t head;            /* slot the next new entry goes into */
    uint32_t used;            /* slots holding an entry */
    uint32_t seq;             /* sequence number of the newest write, 0 = none yet */
    uint32_t lost_upto;       /* writes with seq <= this may have been dropped */
    uint32_t merge_window_ms; /* merge only into entries touched this recently */
    bc_ms_t  t_start;         /* when the journal was created */
    bc_ms_t  t_last_write;
    uint64_t sectors_written;
    bc_lock_t lock;
} bc_journal_t;

typedef enum {
    BC_J_CLEAN = 0,    /* no write into the given sectors since the mark */
    BC_J_WRITTEN = 1,  /* at least one write overlaps them */
    BC_J_UNKNOWN = 2   /* the ring no longer covers everything since the mark */
} bc_jverdict_t;

/* Default for merge_window_ms. It must stay below the "host is quiet"
 * threshold (5 s), so that an entry never straddles a mark taken by a scan. */
#define BC_JOURNAL_MERGE_WINDOW_MS 2000u

/*
 * storage: capacity entries owned by the caller (256 is plenty; 24 bytes each).
 * lock:    hooks for a short critical section, or NULL for single-threaded use.
 *          note_write() is called from the USB I/O task, the queries from the
 *          scan and upload tasks.
 */
void bc_journal_init(bc_journal_t *j, bc_jentry_t *storage, uint32_t capacity,
                     const bc_lock_t *lock, bc_ms_t now);

/* Record a host write of count sectors at lba. */
void bc_journal_note_write(bc_journal_t *j, uint32_t lba, uint32_t count, bc_ms_t now);

/* The mark for "now": pass it later to the *_since() calls. */
uint32_t bc_journal_mark(const bc_journal_t *j);

/* True if any write has been noted after the mark was taken. */
bool bc_journal_any_since(const bc_journal_t *j, uint32_t mark);

/* Did a write after the mark touch any of the n extents? */
bc_jverdict_t bc_journal_written_since(const bc_journal_t *j, uint32_t mark,
                                       const bc_extent_t *ext, unsigned n);

/* Milliseconds since the host's last write; since bc_journal_init() if it has
 * not written at all. */
bc_ms_t bc_journal_idle_ms(const bc_journal_t *j, bc_ms_t now);

/* Time of the last write. Returns false if there has been none. */
bool bc_journal_last_write(const bc_journal_t *j, bc_ms_t *t);

#ifdef __cplusplus
}
#endif

#endif /* BC_JOURNAL_H */
