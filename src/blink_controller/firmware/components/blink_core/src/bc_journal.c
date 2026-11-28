/*
 * blink_core: write journal and idle timer.
 * SPDX-License-Identifier: MIT
 */
#include <string.h>

#include "bc_journal.h"

/* How many of the newest entries a write may be merged into. The host tends to
 * alternate between file data and a few metadata sectors, so looking back a
 * little keeps both runs compact. */
#define MERGE_LOOKBACK 4u

void bc_journal_init(bc_journal_t *j, bc_jentry_t *storage, uint32_t capacity,
                     const bc_lock_t *lock, bc_ms_t now)
{
    memset(j, 0, sizeof(*j));
    j->ring = storage;
    j->capacity = storage != NULL ? capacity : 0;
    j->merge_window_ms = BC_JOURNAL_MERGE_WINDOW_MS;
    j->t_start = now;
    j->t_last_write = now;
    if (lock != NULL) {
        j->lock = *lock;
    }
    if (j->capacity > 0) {
        memset(storage, 0, (size_t)capacity * sizeof(storage[0]));
    }
}

void bc_journal_note_write(bc_journal_t *j, uint32_t lba, uint32_t count, bc_ms_t now)
{
    if (count == 0) {
        return;
    }
    bc_lock(&j->lock);

    j->seq++;
    j->t_last_write = now;
    j->sectors_written += count;

    uint64_t w_end = (uint64_t)lba + count;
    bool merged = false;
    uint32_t look = j->used < MERGE_LOOKBACK ? j->used : MERGE_LOOKBACK;
    for (uint32_t k = 1; k <= look && !merged; k++) {
        bc_jentry_t *e = &j->ring[(j->head + j->capacity - k) % j->capacity];
        bc_ms_t age = now >= e->t_last ? now - e->t_last : 0;
        if (age > j->merge_window_ms) {
            continue;
        }
        uint64_t e_end = (uint64_t)e->lba + e->count;
        if (lba == e_end && w_end - e->lba <= 0xFFFFFFFFu) {
            e->count += count;                 /* continues the run */
            merged = true;
        } else if (lba >= e->lba && w_end <= e_end) {
            merged = true;                     /* rewrites sectors already covered */
        }
        if (merged) {
            e->seq_last = j->seq;
            e->t_last = now;
        }
    }

    if (!merged) {
        if (j->capacity == 0) {
            j->lost_upto = j->seq;             /* no storage: nothing is remembered */
        } else {
            bc_jentry_t *e = &j->ring[j->head];
            if (j->used == j->capacity) {
                if (e->seq_last > j->lost_upto) {
                    j->lost_upto = e->seq_last; /* the oldest entry is dropped */
                }
            } else {
                j->used++;
            }
            e->lba = lba;
            e->count = count;
            e->seq_first = j->seq;
            e->seq_last = j->seq;
            e->t_last = now;
            j->head = (j->head + 1) % j->capacity;
        }
    }

    bc_unlock(&j->lock);
}

uint32_t bc_journal_mark(const bc_journal_t *j)
{
    bc_lock(&j->lock);
    uint32_t m = j->seq;
    bc_unlock(&j->lock);
    return m;
}

bool bc_journal_any_since(const bc_journal_t *j, uint32_t mark)
{
    return bc_journal_mark(j) != mark;
}

bc_jverdict_t bc_journal_written_since(const bc_journal_t *j, uint32_t mark,
                                       const bc_extent_t *ext, unsigned n)
{
    bc_jverdict_t v = BC_J_CLEAN;

    bc_lock(&j->lock);
    if (j->seq != mark) {
        if (mark < j->lost_upto) {
            v = BC_J_UNKNOWN;
        }
        for (uint32_t i = 0; i < j->used && v != BC_J_WRITTEN; i++) {
            const bc_jentry_t *e = &j->ring[i];
            /* An entry whose newest write is not after the mark is history.
             * One that straddles the mark is counted in full: that can only
             * report a write that did not happen, never hide one that did. */
            if (e->seq_last <= mark) {
                continue;
            }
            uint64_t e_end = (uint64_t)e->lba + e->count;
            for (unsigned k = 0; k < n; k++) {
                uint64_t x_end = (uint64_t)ext[k].lba + ext[k].count;
                if (ext[k].count != 0 && e->lba < x_end && ext[k].lba < e_end) {
                    v = BC_J_WRITTEN;
                    break;
                }
            }
        }
    }
    bc_unlock(&j->lock);
    return v;
}

bc_ms_t bc_journal_idle_ms(const bc_journal_t *j, bc_ms_t now)
{
    bc_lock(&j->lock);
    bc_ms_t ref = j->seq == 0 ? j->t_start : j->t_last_write;
    bc_unlock(&j->lock);
    return now >= ref ? now - ref : 0;
}

bool bc_journal_last_write(const bc_journal_t *j, bc_ms_t *t)
{
    bc_lock(&j->lock);
    bool any = j->seq != 0;
    if (any && t != NULL) {
        *t = j->t_last_write;
    }
    bc_unlock(&j->lock);
    return any;
}
