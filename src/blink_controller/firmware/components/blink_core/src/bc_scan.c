/*
 * blink_core: the clip scan.
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <string.h>

#include "bc_scan.h"

#define DAY_F_PARTIAL 0x01u   /* a file of this day could not be tracked, or its folder not listed */
#define DAY_F_SEALED  0x02u   /* sealed and unchanged */
#define DAY_F_BLOCKED 0x04u   /* has a clip that is not archived yet */

/* Per-month bookkeeping while one <root>/YY-MM folder is walked. Index = day. */
typedef struct {
    uint8_t  yy, mm;
    uint32_t day_dirs;        /* bit d: the day folder YY-MM-DD exists */
    uint32_t has;             /* bit d: day d has a folder or month-layout files */
    uint32_t files[32];
    uint32_t fp[32];
    uint8_t  flags[32];
} month_ctx_t;

typedef struct {
    month_ctx_t *m;
    unsigned dd;
} day_arg_t;

typedef void (*entry_fn)(bc_scan_t *s, const bc_dirent_t *e, void *arg);

void bc_scan_cfg_default(bc_scan_cfg_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->ready.min_size = 65536;
    cfg->ready.stable_ms = 10000;
    cfg->quarantine_ms = 600000;
    cfg->bad_recheck_ms = 30000;
    cfg->max_dir_entries = 50000;
    cfg->archive_backup = false;
    cfg->backup_max_pct = 75;
}

void bc_scan_init(bc_scan_t *s, bc_fs_t fs, bc_cliptab_t *tab, const bc_journal_t *journal,
                  const bc_scan_cfg_t *cfg)
{
    memset(s, 0, sizeof(*s));
    s->fs = fs;
    s->tab = tab;
    s->journal = journal;
    if (cfg != NULL) {
        s->cfg = *cfg;
    } else {
        bc_scan_cfg_default(&s->cfg);
    }
}

void bc_scan_set_abort(bc_scan_t *s, bool (*abort)(void *ctx), void *ctx)
{
    s->abort = abort;
    s->abort_ctx = ctx;
}

void bc_scan_set_backup(bc_scan_t *s, bool on)
{
    s->cfg.archive_backup = on;
}

/* The host wrote since the scan began, or the caller wants out. */
static bool should_stop(bc_scan_t *s)
{
    if (!s->stop) {
        if ((s->journal != NULL && bc_journal_any_since(s->journal, s->mark)) ||
            (s->abort != NULL && s->abort(s->abort_ctx))) {
            s->stop = true;
        }
    }
    return s->stop;
}

static void walk_error(bc_scan_t *s, bc_err_t err)
{
    if (err == BC_ERR_ABORTED) {
        s->stop = true;
    } else if (err == BC_ERR_IO) {
        s->fatal = BC_ERR_IO;
        s->stop = true;
    } else {
        /* Vanished folder, torn entry, over-long directory: not this time. */
        s->roots[s->root].incomplete = true;
        s->res->transient_errors++;
    }
}

static bc_err_t list_dir(bc_scan_t *s, const char *path, entry_fn fn, void *arg)
{
    bc_err_t err = s->fs.ops->dir_open(s->fs.ctx, path);
    if (err != BC_OK) {
        return err;
    }
    uint32_t n = 0;
    for (;;) {
        if ((n & 63u) == 0 && should_stop(s)) {
            err = BC_ERR_ABORTED;
            break;
        }
        err = s->fs.ops->dir_read(s->fs.ctx, &s->ent);
        if (err != BC_OK || s->ent.name[0] == '\0') {
            break;
        }
        if (++n > s->cfg.max_dir_entries) {
            err = BC_ERR_TRANSIENT;          /* a directory this long is a loop or garbage */
            break;
        }
        fn(s, &s->ent, arg);
    }
    s->fs.ops->dir_close(s->fs.ctx);
    return err;
}

/* Order-independent contribution of one file to its day's fingerprint. */
static uint32_t file_fp(const char *name, uint64_t size, uint8_t layout)
{
    return bc_hash_str(name) ^ ((uint32_t)size * 2654435761u) ^ (uint32_t)(size >> 32) ^ layout;
}

/* A clip file was listed: update its table entry. No filesystem calls here. */
static void note_file(bc_scan_t *s, month_ctx_t *m, unsigned dd, uint8_t layout, const bc_dirent_t *e)
{
    bc_cliptab_t *t = s->tab;
    uint8_t root = s->root;
    uint32_t key = BC_DAY_KEY(m->yy, m->mm, dd);
    uint32_t min_size = s->cfg.ready.min_size;

    s->res->clips++;
    if (root == BC_ROOT_BACKUP) {
        s->res->backup_clips++;
    }
    m->files[dd]++;
    m->fp[dd] += file_fp(e->name, e->size, layout);

    if (strlen(e->name) >= BC_CLIP_NAME_MAX) {
        s->res->long_names++;
        return;
    }

    bc_lock(&t->lock);
    if (bc_cliptab_sealed_find_locked(t, root, key) != NULL) {
        bc_unlock(&t->lock);
        return;                              /* archived day: only its fingerprint is checked */
    }
    bc_clip_t *c = bc_cliptab_find_locked(t, root, key, layout, e->name);
    if (c == NULL) {
        /* blink_backup/ may fill only its share of the table: blink/ keeps the rest. */
        if (root != BC_ROOT_BACKUP || t->root_used[BC_ROOT_BACKUP] < s->backup_cap) {
            c = bc_cliptab_add_locked(t, root, key, layout, e->name);
        }
        if (c == NULL) {
            s->res->table_full = true;
            m->flags[dd] |= DAY_F_PARTIAL;
            bc_unlock(&t->lock);
            return;
        }
        bc_sm2_name_t nm;
        bool parsed = layout == BC_SM2_LAYOUT_DAY ? bc_sm2_parse_day_layout_name(e->name, &nm)
                                                  : bc_sm2_parse_month_layout_name(e->name, &nm);
        if (parsed) {
            c->epoch_s = bc_utc_to_epoch(2000u + m->yy, m->mm, dd, nm.hour, nm.minute, nm.second);
            c->flags |= BC_CLIP_F_NAME_PARSED;
        } else {
            c->epoch_s = bc_utc_to_epoch(2000u + m->yy, m->mm, dd, 0, 0, 0);
        }
        c->size = e->size;
        c->touched_scan = s->scan_id;
    } else if (c->size != e->size) {
        bc_clip_reset_observation(t, c);
        c->size = e->size;
        c->rejects = 0;                      /* different content: a fresh start with the hub */
        c->state = BC_CLIP_PENDING;
        c->why = BC_WHY_SIZE_CHANGED;
        c->touched_scan = s->scan_id;
    }
    c->seen_scan = s->scan_id;

    if (c->size < min_size) {
        if (c->state != BC_CLIP_SMALL) {
            bc_clip_reset_observation(t, c);
            c->state = BC_CLIP_SMALL;
            c->why = BC_WHY_TOO_SMALL;
            c->touched_scan = s->scan_id;
        }
    } else if (c->state == BC_CLIP_SMALL) {
        c->state = BC_CLIP_PENDING;
        c->why = BC_WHY_FIRST_SIGHTING;
        c->touched_scan = s->scan_id;
    }
    bc_unlock(&t->lock);
}

/* ---- directory callbacks ------------------------------------------------ */

static void root_entry(bc_scan_t *s, const bc_dirent_t *e, void *arg)
{
    uint32_t *n_months = (uint32_t *)arg;
    uint8_t yy, mm;

    if (!e->is_dir) {
        s->res->ignored++;
        return;
    }
    if (bc_sm2_is_skipped_dir(e->name)) {
        s->res->skipped_dirs++;              /* blink/.tmp: recordings in progress; .recs */
        return;
    }
    if (!bc_sm2_parse_month_dir(e->name, &yy, &mm)) {
        s->res->ignored++;
        return;
    }
    uint16_t key = BC_MONTH_KEY(yy, mm);
    uint32_t cursor = s->walk_cursor;
    if (cursor != 0 && key < BC_MONTH_KEY(BC_DAY_KEY_YY(cursor), BC_DAY_KEY_MM(cursor))) {
        return;                              /* wholly before the cursor */
    }
    /* Keep the newest BC_SCAN_MAX_MONTHS, sorted newest first. */
    uint32_t n = *n_months;
    uint32_t pos = 0;
    while (pos < n && s->months[pos] > key) {
        pos++;
    }
    if (pos < n && s->months[pos] == key) {
        return;
    }
    if (n == BC_SCAN_MAX_MONTHS) {
        s->roots[s->root].truncated = true;
        if (pos == n) {
            return;
        }
        n--;
    }
    memmove(&s->months[pos + 1], &s->months[pos], (n - pos) * sizeof(s->months[0]));
    s->months[pos] = key;
    *n_months = n + 1;
}

static void month_entry(bc_scan_t *s, const bc_dirent_t *e, void *arg)
{
    month_ctx_t *m = (month_ctx_t *)arg;
    uint32_t cursor = s->walk_cursor;

    if (e->is_dir) {
        uint8_t yy, mm, dd;
        if (bc_sm2_parse_day_dir(e->name, &yy, &mm, &dd) && yy == m->yy && mm == m->mm) {
            if (BC_DAY_KEY(yy, mm, dd) >= cursor) {
                m->day_dirs |= 1u << dd;
                m->has |= 1u << dd;
            }
        } else if (bc_sm2_is_skipped_dir(e->name)) {
            s->res->skipped_dirs++;
        } else {
            s->res->ignored++;
        }
        return;
    }
    /* A file directly in the month folder is a clip only in the month-folder
     * layout, where the day is the first field of its name. The rest of the
     * name is the hub's to judge: an .mp4 starting with a real day is sent. */
    uint8_t day;
    if (bc_sm2_month_file_day(e->name, &day) && bc_date_valid(2000u + m->yy, m->mm, day)) {
        if (BC_DAY_KEY(m->yy, m->mm, day) >= cursor) {
            m->has |= 1u << day;
            note_file(s, m, day, BC_SM2_LAYOUT_MONTH, e);
        }
    } else {
        s->res->ignored++;
    }
}

static void day_entry(bc_scan_t *s, const bc_dirent_t *e, void *arg)
{
    day_arg_t *a = (day_arg_t *)arg;

    if (!e->is_dir && bc_sm2_is_mp4_name(e->name)) {
        note_file(s, a->m, a->dd, BC_SM2_LAYOUT_DAY, e);
    } else if (e->is_dir && bc_sm2_is_skipped_dir(e->name)) {
        s->res->skipped_dirs++;
    } else {
        s->res->ignored++;
    }
}

static void walk_month(bc_scan_t *s, uint16_t mkey)
{
    bc_cliptab_t *t = s->tab;
    bc_scan_root_t *rs = &s->roots[s->root];
    const char *rdir = bc_sm2_root_dir((bc_root_t)s->root);
    month_ctx_t m;

    if (s->n_days >= BC_SCAN_MAX_DAYS) {
        rs->truncated = true;
        return;
    }
    memset(&m, 0, sizeof(m));
    m.yy = (uint8_t)(mkey / 100u);
    m.mm = (uint8_t)(mkey % 100u);

    (void)snprintf(s->path, sizeof(s->path), "%s/%02u-%02u", rdir, (unsigned)m.yy, (unsigned)m.mm);
    bc_err_t err = list_dir(s, s->path, month_entry, &m);
    if (err != BC_OK) {
        walk_error(s, err);
        return;
    }
    s->res->months++;

    for (unsigned dd = 31; dd >= 1; dd--) {
        if ((m.day_dirs & (1u << dd)) == 0) {
            continue;
        }
        if (should_stop(s)) {
            return;
        }
        day_arg_t a = { &m, dd };
        (void)snprintf(s->path, sizeof(s->path), "%s/%02u-%02u/%02u-%02u-%02u", rdir,
                       (unsigned)m.yy, (unsigned)m.mm, (unsigned)m.yy, (unsigned)m.mm, dd);
        err = list_dir(s, s->path, day_entry, &a);
        if (err != BC_OK) {
            walk_error(s, err);
            if (s->stop) {
                return;
            }
            m.flags[dd] |= DAY_F_PARTIAL;
        }
    }

    /* Record the days of this month, newest first. */
    for (unsigned dd = 31; dd >= 1; dd--) {
        if ((m.has & (1u << dd)) == 0) {
            continue;
        }
        if (s->n_days >= BC_SCAN_MAX_DAYS) {
            rs->truncated = true;
            break;
        }
        bc_scan_day_t *d = &s->days[s->n_days++];
        d->day_key = BC_DAY_KEY(m.yy, m.mm, dd);
        d->files = m.files[dd];
        d->fingerprint = m.fp[dd];
        d->flags = m.flags[dd];
        d->root = s->root;
        s->res->days++;

        bc_lock(&t->lock);
        bc_sealed_day_t *sd = bc_cliptab_sealed_find_locked(t, d->root, d->day_key);
        if (sd != NULL) {
            if ((d->flags & DAY_F_PARTIAL) == 0 && sd->files == d->files && sd->fingerprint == d->fingerprint) {
                d->flags |= DAY_F_SEALED;
                s->res->sealed_days++;
            } else if ((d->flags & DAY_F_PARTIAL) == 0) {
                /* Something in an archived day changed: load it again next scan. */
                bc_cliptab_sealed_remove_locked(t, d->root, d->day_key);
                d->flags |= DAY_F_PARTIAL;
                s->unsealed = true;
            }
        }
        bc_unlock(&t->lock);
    }
}

/* ---- the close look at one file ----------------------------------------- */

static int mp4_read_cb(void *ctx, uint64_t offset, void *buf, uint32_t len)
{
    bc_scan_t *s = (bc_scan_t *)ctx;
    bc_err_t err = s->fs.ops->file_read(s->fs.ctx, offset, buf, len);
    if (err != BC_OK) {
        s->read_err = err;
        return -1;
    }
    return 0;
}

static bool same_extents(const bc_clip_t *c, const bc_extent_t *ext, unsigned n, bool bounding)
{
    if (c->n_ext != n || ((c->flags & BC_CLIP_F_EXT_BOUNDING) != 0) != bounding) {
        return false;
    }
    for (unsigned i = 0; i < n; i++) {
        if (c->ext[i].lba != ext[i].lba || c->ext[i].count != ext[i].count) {
            return false;
        }
    }
    return true;
}

static void look_at(bc_scan_t *s, uint32_t index, const bc_clip_t *snap)
{
    bc_cliptab_t *t = s->tab;
    bc_file_info_t info;
    bc_extent_t ext[BC_CLIP_MAX_EXT];
    unsigned n_ext = 0;
    bool bounding = false;
    bc_mp4_result_t mp4 = BC_MP4_NOT_CHECKED;
    bc_why_t why = BC_WHY_OPEN_FAILED;

    if (bc_clip_path(snap, s->path, sizeof(s->path)) == 0) {
        return;
    }
    memset(&info, 0, sizeof(info));
    s->res->opened++;
    bc_err_t err = s->fs.ops->file_open(s->fs.ctx, s->path, &info);
    if (err == BC_OK) {
        err = s->fs.ops->file_extents(s->fs.ctx, ext, BC_CLIP_MAX_EXT, &n_ext, &bounding);
    }

    if (err == BC_OK) {
        bc_ready_in_t in;
        memset(&in, 0, sizeof(in));
        in.dated_mp4 = true;                 /* the walk only reaches such files */
        in.size = info.size;
        in.start_cluster = info.start_cluster;
        in.have_prev = (snap->flags & BC_CLIP_F_OBSERVED) != 0;
        in.prev_size = snap->size;
        in.prev_cluster = snap->start_cluster;
        in.prev_ms = snap->obs_ms;
        in.now_ms = s->now;
        in.journal = BC_J_CLEAN;
        if (in.have_prev && s->journal != NULL) {
            in.journal = bc_journal_written_since(s->journal, snap->obs_mark, snap->ext, snap->n_ext);
        }
        why = bc_ready_decide(&s->cfg.ready, &in);
        if ((why == BC_WHY_SETTLING || why == BC_WHY_NEED_MP4_CHECK) &&
            !same_extents(snap, ext, n_ext, bounding)) {
            why = BC_WHY_MOVED;              /* same first cluster, different chain */
        }
        if (why == BC_WHY_NEED_MP4_CHECK) {
            s->res->mp4_checks++;
            s->read_err = BC_OK;
            mp4 = bc_mp4_check(mp4_read_cb, s, info.size, NULL);
            if (mp4 == BC_MP4_IO_ERROR) {
                err = s->read_err != BC_OK ? s->read_err : BC_ERR_TRANSIENT;
            } else {
                in.mp4_checked = true;
                in.mp4 = mp4;
                why = bc_ready_decide(&s->cfg.ready, &in);
            }
        }
    }
    s->fs.ops->file_close(s->fs.ctx);

    if (err != BC_OK) {
        why = BC_WHY_OPEN_FAILED;
        if (err == BC_ERR_IO) {
            s->fatal = BC_ERR_IO;
            s->stop = true;
        } else {
            s->res->transient_errors++;
        }
    }

    bc_lock(&t->lock);
    bc_clip_t *c = &t->clips[index];
    if (c->state != BC_CLIP_PENDING || c->gen != snap->gen) {
        bc_unlock(&t->lock);
        return;                              /* changed while we were reading */
    }
    c->touched_scan = s->scan_id;
    switch (why) {
    case BC_WHY_FIRST_SIGHTING:
    case BC_WHY_SIZE_CHANGED:
    case BC_WHY_MOVED:
    case BC_WHY_HOST_WROTE:
    case BC_WHY_JOURNAL_LOST:
        /* Start a new observation with what was just seen. */
        bc_clip_reset_observation(t, c);
        c->size = info.size;
        c->start_cluster = info.start_cluster;
        c->n_ext = (uint8_t)n_ext;
        memcpy(c->ext, ext, n_ext * sizeof(ext[0]));
        c->flags |= BC_CLIP_F_OBSERVED;
        if (bounding) {
            c->flags |= BC_CLIP_F_EXT_BOUNDING;
        }
        c->obs_ms = s->now;
        c->obs_mark = s->mark;
        break;
    case BC_WHY_TOO_SMALL:
        bc_clip_reset_observation(t, c);
        c->size = info.size;
        c->state = BC_CLIP_SMALL;
        break;
    case BC_WHY_NONE:
        c->state = BC_CLIP_READY;
        c->mp4 = BC_MP4_OK;
        c->flags = (uint8_t)(c->flags & ~BC_CLIP_F_STABLE_BAD);
        c->obs_mark = s->mark;               /* clean up to here */
        s->res->newly_ready++;
        break;
    case BC_WHY_MP4_INVALID:
        c->mp4 = (uint8_t)mp4;
        c->obs_mark = s->mark;
        if ((c->flags & BC_CLIP_F_STABLE_BAD) == 0) {
            c->flags |= BC_CLIP_F_STABLE_BAD;
            c->bad_since_ms = s->now;
        } else if (s->now - c->bad_since_ms >= s->cfg.quarantine_ms) {
            c->state = BC_CLIP_QUARANTINED;
        }
        break;
    case BC_WHY_OPEN_FAILED:
        bc_clip_reset_observation(t, c);     /* needs two fresh sightings */
        break;
    default:
        break;
    }
    c->why = (uint8_t)why;
    bc_unlock(&t->lock);
}

static void close_looks(bc_scan_t *s)
{
    bc_cliptab_t *t = s->tab;

    for (uint32_t i = 0; i < t->capacity; i++) {
        bc_clip_t snap;
        bool open = false;

        if (should_stop(s)) {
            return;
        }
        bc_lock(&t->lock);
        bc_clip_t *c = &t->clips[i];
        if (c->state == BC_CLIP_FREE || c->seen_scan != s->scan_id) {
            bc_unlock(&t->lock);
            continue;
        }
        /* A clip that already passed (or was given up on) is watched through
         * the journal alone: a write into it sends it back to the start. */
        if (c->state == BC_CLIP_READY || c->state == BC_CLIP_QUEUED ||
            c->state == BC_CLIP_UPLOADING || c->state == BC_CLIP_QUARANTINED) {
            bc_jverdict_t v = s->journal != NULL
                                  ? bc_journal_written_since(s->journal, c->obs_mark, c->ext, c->n_ext)
                                  : BC_J_CLEAN;
            if (v == BC_J_CLEAN) {
                c->obs_mark = s->mark;
            } else {
                bc_clip_reset_observation(t, c);
                c->state = BC_CLIP_PENDING;
                c->why = (uint8_t)(v == BC_J_WRITTEN ? BC_WHY_HOST_WROTE : BC_WHY_JOURNAL_LOST);
                c->touched_scan = s->scan_id;
            }
        }
        if (c->state == BC_CLIP_PENDING) {
            open = true;
            if ((c->flags & BC_CLIP_F_OBSERVED) != 0 && (c->flags & BC_CLIP_F_STABLE_BAD) == 0) {
                bc_jverdict_t v = s->journal != NULL
                                      ? bc_journal_written_since(s->journal, c->obs_mark, c->ext, c->n_ext)
                                      : BC_J_CLEAN;
                if (v == BC_J_CLEAN && s->now >= c->obs_ms &&
                    s->now - c->obs_ms < s->cfg.ready.stable_ms) {
                    c->why = BC_WHY_SETTLING; /* nothing to learn yet: no I/O */
                    open = false;
                }
            }
            if (open) {
                snap = *c;
            }
        }
        bc_unlock(&t->lock);
        if (open) {
            look_at(s, i, &snap);
        }
    }
}

/* ---- end of scan --------------------------------------------------------- */

/* The host wrote during the scan (or the card failed): forget what it learned. */
static void discard(bc_scan_t *s)
{
    bc_cliptab_t *t = s->tab;

    bc_lock(&t->lock);
    for (uint32_t i = 0; i < t->capacity; i++) {
        bc_clip_t *c = &t->clips[i];
        if (c->touched_scan != s->scan_id) {
            continue;
        }
        if (c->state == BC_CLIP_PENDING || c->state == BC_CLIP_READY) {
            bc_clip_reset_observation(t, c);
            c->state = BC_CLIP_PENDING;
            c->why = BC_WHY_SCAN_DISCARDED;
        }
    }
    bc_unlock(&t->lock);
}

/* A day of one root among the days this scan recorded. */
static bc_scan_day_t *find_day(bc_scan_t *s, const bc_scan_root_t *rs, uint32_t key)
{
    for (uint32_t i = rs->first_day; i < rs->first_day + rs->n_days; i++) {
        if (s->days[i].day_key == key) {
            return &s->days[i];
        }
    }
    return NULL;
}

static bool day_complete(const bc_scan_day_t *d)
{
    if ((d->flags & DAY_F_SEALED) != 0) {
        return true;
    }
    return (d->flags & (DAY_F_PARTIAL | DAY_F_BLOCKED)) == 0;
}

/* Steps 1-5 of the end of a scan for one root that was walked. The days of
 * the root are days[rs->first_day ..], newest first. Only blink/ has a cursor
 * (see bc_scan.h); for blink_backup/ steps 3 and 4 do nothing. Called with the
 * table lock held. */
static void finalize_root(bc_scan_t *s, uint8_t root)
{
    bc_cliptab_t *t = s->tab;
    const bc_scan_root_t *rs = &s->roots[root];
    bc_scan_day_t *days = &s->days[rs->first_day];
    uint32_t n = rs->n_days;
    bool has_cursor = root == BC_ROOT_BLINK;
    bool whole = !rs->incomplete && !rs->truncated;
    /* When the day list was cut short, only days at or after this one were walked. */
    uint32_t oldest_walked = (rs->truncated && n > 0) ? days[n - 1].day_key : 0;

    /* 1. Files that are gone. Only when every listing under this root worked. */
    if (!rs->incomplete) {
        for (uint32_t i = 0; i < t->capacity; i++) {
            bc_clip_t *c = &t->clips[i];
            if (c->state != BC_CLIP_FREE && c->root == root && c->seen_scan != s->scan_id &&
                (!rs->truncated || (n > 0 && c->day_key >= oldest_walked))) {
                bc_cliptab_remove_locked(t, c);
                s->res->removed++;
            }
        }
    }
    if (whole) {
        for (uint32_t i = 0; i < t->sealed_used;) {
            if (t->sealed[i].root == root && find_day(s, rs, t->sealed[i].day_key) == NULL) {
                bc_cliptab_sealed_remove_locked(t, root, t->sealed[i].day_key);   /* folder deleted */
            } else {
                i++;
            }
        }
    }

    /* 2. Which days still have work to do. */
    for (uint32_t i = 0; i < t->capacity; i++) {
        const bc_clip_t *c = &t->clips[i];
        if (c->root == root && (c->state == BC_CLIP_PENDING || c->state == BC_CLIP_READY ||
                                c->state == BC_CLIP_QUEUED || c->state == BC_CLIP_UPLOADING)) {
            bc_scan_day_t *d = find_day(s, rs, c->day_key);
            if (d != NULL) {
                d->flags |= DAY_F_BLOCKED;
            }
        }
    }

    /* 3. The cursor: the oldest day that is not complete, but never past the
     * second-newest day, so the last two days are always walked and checked
     * against the hub again after a restart. days[] is newest first. */
    if (has_cursor && whole && n > 0) {
        uint32_t cand = days[0].day_key;
        for (uint32_t i = n; i-- > 0;) {
            if (i <= 1 || !day_complete(&days[i])) {
                cand = days[i].day_key;
                break;
            }
        }
        if (cand > t->cursor_day) {
            t->cursor_day = cand;
            s->res->cursor_moved = true;
        }
    }

    /* 4. Nothing before the cursor is kept. */
    if (has_cursor) {
        for (uint32_t i = 0; i < t->capacity; i++) {
            bc_clip_t *c = &t->clips[i];
            if (c->state != BC_CLIP_FREE && c->root == root && c->day_key < t->cursor_day) {
                bc_cliptab_remove_locked(t, c);
            }
        }
        for (uint32_t i = 0; i < t->sealed_used;) {
            if (t->sealed[i].root == root && t->sealed[i].day_key < t->cursor_day) {
                bc_cliptab_sealed_remove_locked(t, root, t->sealed[i].day_key);
            } else {
                i++;
            }
        }
    }

    /* 5. Seal complete days other than the newest two (in blink/: days the
     * cursor cannot pass yet because an older day is still waiting): their
     * entries are replaced by a summary. */
    if (!rs->incomplete) {
        for (uint32_t i = 2; i < n; i++) {
            bc_scan_day_t *d = &days[i];
            if ((has_cursor && d->day_key < t->cursor_day) || (d->flags & DAY_F_SEALED) != 0 ||
                !day_complete(d) || t->sealed_used >= t->sealed_capacity) {
                continue;
            }
            bc_sealed_day_t *sd = &t->sealed[t->sealed_used++];
            sd->day_key = d->day_key;
            sd->files = d->files;
            sd->fingerprint = d->fingerprint;
            sd->root = root;
            for (uint32_t k = 0; k < t->capacity; k++) {
                bc_clip_t *c = &t->clips[k];
                if (c->state != BC_CLIP_FREE && c->root == root && c->day_key == d->day_key) {
                    bc_cliptab_remove_locked(t, c);
                }
            }
        }
    }
}

static void finalize(bc_scan_t *s)
{
    bc_cliptab_t *t = s->tab;
    bool incomplete = false;

    bc_lock(&t->lock);

    for (uint8_t root = 0; root < BC_ROOT_COUNT; root++) {
        if (s->roots[root].walked) {
            finalize_root(s, root);
            incomplete = incomplete || s->roots[root].incomplete;
        }
    }

    /* 6. When another look would be useful. */
    uint32_t want = 0;
    for (uint32_t i = 0; i < t->capacity; i++) {
        const bc_clip_t *c = &t->clips[i];
        uint32_t w;
        if (c->state != BC_CLIP_PENDING) {
            continue;
        }
        if ((c->flags & BC_CLIP_F_OBSERVED) == 0) {
            w = 1;
        } else if ((c->flags & BC_CLIP_F_STABLE_BAD) != 0) {
            w = s->cfg.bad_recheck_ms;
        } else {
            bc_ms_t due = c->obs_ms + s->cfg.ready.stable_ms;
            w = due > s->now ? (uint32_t)(due - s->now) : 1;
        }
        if (w != 0 && (want == 0 || w < want)) {
            want = w;
        }
    }
    if (incomplete || s->unsealed || s->res->table_full) {
        want = 1;
    }
    s->res->recheck_in_ms = want;

    bc_unlock(&t->lock);
}

/*
 * List one root and walk its month folders, newest first. blink/ starts at the
 * cursor; blink_backup/ has none. Returns the error of listing the root folder
 * itself (BC_ERR_NOT_FOUND: it does not exist); errors further down are
 * recorded through walk_error().
 */
static bc_err_t walk_root(bc_scan_t *s, bc_root_t root)
{
    bc_cliptab_t *t = s->tab;
    bc_scan_root_t *rs = &s->roots[root];
    uint32_t n_months = 0;

    s->root = (uint8_t)root;
    bc_lock(&t->lock);
    s->walk_cursor = root == BC_ROOT_BLINK ? t->cursor_day : 0;
    bc_unlock(&t->lock);
    rs->walked = true;
    rs->first_day = s->n_days;
    bc_err_t err = list_dir(s, bc_sm2_root_dir(root), root_entry, &n_months);
    if (err == BC_OK) {
        rs->found = true;
        for (uint32_t i = 0; i < n_months && !s->stop; i++) {
            walk_month(s, s->months[i]);
        }
    }
    rs->n_days = s->n_days - rs->first_day;
    return err;
}

void bc_scan_run(bc_scan_t *s, bc_ms_t now, bc_scan_result_t *res)
{
    bc_cliptab_t *t = s->tab;
    unsigned pct = s->cfg.backup_max_pct;

    memset(res, 0, sizeof(*res));
    memset(s->roots, 0, sizeof(s->roots));
    s->res = res;
    s->now = now;
    s->stop = false;
    s->unsealed = false;
    s->fatal = BC_OK;
    s->read_err = BC_OK;
    s->n_days = 0;
    s->root = BC_ROOT_BLINK;
    s->mark = s->journal != NULL ? bc_journal_mark(s->journal) : 0;
    if (pct == 0 || pct > 100) {
        pct = 100;
    }
    s->backup_cap = (uint32_t)(((uint64_t)t->capacity * pct) / 100u);

    bc_lock(&t->lock);
    s->scan_id = ++t->scan_id;
    bc_unlock(&t->lock);

    bc_err_t err = s->fs.ops->mount(s->fs.ctx, &res->vol);
    if (err == BC_OK) {
        bc_lock(&t->lock);
        bool same = t->vol_valid && bc_volume_same(&t->vol, &res->vol);
        bc_unlock(&t->lock);
        if (!same) {
            /* Reformatted or swapped card, or the first volume ever seen:
             * nothing remembered applies to it (FR-USB-11). */
            bc_cliptab_reset(t, &res->vol, 0);
            res->volume_changed = true;
        }
        if (!s->cfg.archive_backup) {
            /* Switched off: what was found there before is not to be sent. */
            res->backup_dropped = bc_cliptab_drop_root(t, BC_ROOT_BACKUP);
        }
        err = walk_root(s, BC_ROOT_BLINK);
    }

    if (err == BC_OK) {
        if (s->cfg.archive_backup && !s->stop) {
            res->backup_on = true;
            bc_err_t berr = walk_root(s, BC_ROOT_BACKUP);
            res->backup_found = berr != BC_ERR_NOT_FOUND;
            if (berr != BC_OK && berr != BC_ERR_NOT_FOUND) {
                walk_error(s, berr);         /* no blink_backup/ at all is not an error */
            }
        }
        if (!s->stop) {
            close_looks(s);
        }
        (void)should_stop(s);                /* a write during the last file counts too */
        if (s->fatal != BC_OK) {
            discard(s);
            res->status = s->fatal;
        } else if (s->stop) {
            discard(s);
            res->status = BC_ERR_ABORTED;
        } else {
            finalize(s);
            res->status = BC_OK;
            res->complete = true;
            for (unsigned r = 0; r < BC_ROOT_COUNT; r++) {
                if (s->roots[r].walked && (s->roots[r].incomplete || s->roots[r].truncated)) {
                    res->complete = false;
                }
            }
        }
    } else if (err == BC_ERR_ABORTED) {
        discard(s);
        res->status = BC_ERR_ABORTED;
    } else {
        res->status = err;                   /* no filesystem, no blink/ folder, or a failure */
    }

    s->fs.ops->unmount(s->fs.ctx);
    bc_cliptab_counts(t, &res->counts);
    bc_lock(&t->lock);
    res->cursor_day = t->cursor_day;
    bc_unlock(&t->lock);
    s->res = NULL;
}

bc_scan_end_t bc_scan_end_kind(const bc_scan_result_t *res)
{
    switch (res->status) {
    case BC_OK:            return BC_SCAN_END_OK;
    case BC_ERR_NO_FS:
    case BC_ERR_NOT_FOUND: return BC_SCAN_END_UNSUPPORTED;
    case BC_ERR_ABORTED:   return BC_SCAN_END_DISCARDED;
    default:               return BC_SCAN_END_FAILED;
    }
}
