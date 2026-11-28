/*
 * blink_core: the readiness rule and the clip table.
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <string.h>

#include "bc_clips.h"

/* ---- the readiness rule ------------------------------------------------ */

bc_why_t bc_ready_decide(const bc_ready_cfg_t *cfg, const bc_ready_in_t *in)
{
    /* 1. Under a dated folder of blink/ and named *.mp4. */
    if (!in->dated_mp4) {
        return BC_WHY_NOT_CLIP;
    }
    /* 2. Big enough to be a recording. */
    if (in->size < cfg->min_size) {
        return BC_WHY_TOO_SMALL;
    }
    /* 3. Same size and same first cluster in two scans ... */
    if (!in->have_prev) {
        return BC_WHY_FIRST_SIGHTING;
    }
    if (in->size != in->prev_size) {
        return BC_WHY_SIZE_CHANGED;
    }
    if (in->start_cluster != in->prev_cluster) {
        return BC_WHY_MOVED;
    }
    /* 4. ... with no host write into the file between them. Checked before
     * the interval, because a write restarts the observation. */
    if (in->journal == BC_J_WRITTEN) {
        return BC_WHY_HOST_WROTE;
    }
    if (in->journal != BC_J_CLEAN) {
        return BC_WHY_JOURNAL_LOST;
    }
    /* 3. ... at least stable_ms apart. */
    if (in->now_ms < in->prev_ms || in->now_ms - in->prev_ms < cfg->stable_ms) {
        return BC_WHY_SETTLING;
    }
    /* 5. A whole MP4 file. */
    if (!in->mp4_checked) {
        return BC_WHY_NEED_MP4_CHECK;
    }
    if (in->mp4 != BC_MP4_OK) {
        return BC_WHY_MP4_INVALID;
    }
    return BC_WHY_NONE;
}

const char *bc_why_str(bc_why_t why)
{
    switch (why) {
    case BC_WHY_NONE:           return "ready";
    case BC_WHY_NOT_CLIP:       return "not a clip in a dated folder";
    case BC_WHY_TOO_SMALL:      return "under the minimum size";
    case BC_WHY_FIRST_SIGHTING: return "first sighting";
    case BC_WHY_SIZE_CHANGED:   return "size changed";
    case BC_WHY_MOVED:          return "first cluster changed";
    case BC_WHY_HOST_WROTE:     return "host wrote into the file";
    case BC_WHY_JOURNAL_LOST:   return "journal overflowed";
    case BC_WHY_SETTLING:       return "unchanged, waiting out the interval";
    case BC_WHY_NEED_MP4_CHECK: return "box check not run";
    case BC_WHY_MP4_INVALID:    return "not a whole MP4";
    case BC_WHY_OPEN_FAILED:    return "could not be opened";
    case BC_WHY_SCAN_DISCARDED: return "scan discarded";
    case BC_WHY_HUB_REFUSED:    return "refused by the hub";
    default:                    return "unknown";
    }
}

/* ---- the clip table ---------------------------------------------------- */

uint32_t bc_hash_str(const char *s)
{
    uint32_t h = 2166136261u;
    while (*s != '\0') {
        h ^= (uint8_t)*s++;
        h *= 16777619u;
    }
    return h;
}

void bc_cliptab_init(bc_cliptab_t *t, bc_clip_t *clips, uint32_t capacity,
                     bc_sealed_day_t *sealed, uint32_t sealed_capacity, const bc_lock_t *lock)
{
    memset(t, 0, sizeof(*t));
    t->clips = clips;
    t->capacity = clips != NULL ? capacity : 0;
    t->sealed = sealed;
    t->sealed_capacity = sealed != NULL ? sealed_capacity : 0;
    if (lock != NULL) {
        t->lock = *lock;
    }
    if (t->capacity > 0) {
        memset(clips, 0, (size_t)capacity * sizeof(clips[0]));
    }
}

void bc_cliptab_reset(bc_cliptab_t *t, const bc_volume_t *vol, uint32_t cursor_day)
{
    bc_lock(&t->lock);
    if (t->capacity > 0) {
        memset(t->clips, 0, (size_t)t->capacity * sizeof(t->clips[0]));
    }
    t->used = 0;
    memset(t->root_used, 0, sizeof(t->root_used));
    t->sealed_used = 0;
    t->cursor_day = cursor_day;
    if (vol != NULL) {
        t->vol = *vol;
        t->vol_valid = true;
    } else {
        memset(&t->vol, 0, sizeof(t->vol));
        t->vol_valid = false;
    }
    bc_unlock(&t->lock);
}

unsigned bc_cliptab_drop_root(bc_cliptab_t *t, bc_root_t root)
{
    unsigned dropped = 0;

    bc_lock(&t->lock);
    for (uint32_t i = 0; i < t->capacity; i++) {
        bc_clip_t *c = &t->clips[i];
        if (c->state != BC_CLIP_FREE && c->root == (uint8_t)root) {
            bc_cliptab_remove_locked(t, c);
            dropped++;
        }
    }
    for (uint32_t i = 0; i < t->sealed_used;) {
        if (t->sealed[i].root == (uint8_t)root) {
            bc_cliptab_sealed_remove_locked(t, (uint8_t)root, t->sealed[i].day_key);
        } else {
            i++;
        }
    }
    bc_unlock(&t->lock);
    return dropped;
}

void bc_cliptab_counts(bc_cliptab_t *t, bc_clip_counts_t *out)
{
    memset(out, 0, sizeof(*out));
    bc_lock(&t->lock);
    for (uint32_t i = 0; i < t->capacity; i++) {
        if (t->clips[i].state != BC_CLIP_FREE && t->clips[i].root == BC_ROOT_BACKUP) {
            out->backup++;
            if (t->clips[i].state == BC_CLIP_DONE) {
                out->backup_done++;
            }
        }
        switch (t->clips[i].state) {
        case BC_CLIP_PENDING:     out->pending++; break;
        case BC_CLIP_READY:       out->ready++; break;
        case BC_CLIP_QUEUED:      out->queued++; break;
        case BC_CLIP_UPLOADING:   out->uploading++; break;
        case BC_CLIP_DONE:        out->done++; break;
        case BC_CLIP_SMALL:       out->small++; break;
        case BC_CLIP_QUARANTINED: out->quarantined++; break;
        default: break;
        }
    }
    bc_unlock(&t->lock);
}

bool bc_cliptab_get(bc_cliptab_t *t, uint32_t index, bc_clip_t *out)
{
    bool ok = false;
    bc_lock(&t->lock);
    if (index < t->capacity && t->clips[index].state != BC_CLIP_FREE) {
        *out = t->clips[index];
        ok = true;
    }
    bc_unlock(&t->lock);
    return ok;
}

size_t bc_clip_path(const bc_clip_t *c, char *buf, size_t buf_size)
{
    unsigned yy = BC_DAY_KEY_YY(c->day_key);
    unsigned mm = BC_DAY_KEY_MM(c->day_key);
    unsigned dd = BC_DAY_KEY_DD(c->day_key);
    const char *root = bc_sm2_root_dir((bc_root_t)c->root);
    int n;

    if (c->layout == BC_SM2_LAYOUT_DAY) {
        n = snprintf(buf, buf_size, "%s/%02u-%02u/%02u-%02u-%02u/%s", root, yy, mm, yy, mm, dd, c->name);
    } else {
        n = snprintf(buf, buf_size, "%s/%02u-%02u/%s", root, yy, mm, c->name);
    }
    if (n < 0 || (size_t)n >= buf_size) {
        if (buf_size > 0) {
            buf[0] = '\0';
        }
        return 0;
    }
    return (size_t)n;
}

bool bc_cliptab_find_path(bc_cliptab_t *t, const char *path, bc_clip_t *out)
{
    char buf[BC_PATH_MAX];
    bool ok = false;

    if (path != NULL && path[0] == '/') {
        path++;
    }
    bc_lock(&t->lock);
    for (uint32_t i = 0; i < t->capacity && !ok && path != NULL; i++) {
        const bc_clip_t *c = &t->clips[i];
        if (c->state != BC_CLIP_FREE && bc_clip_path(c, buf, sizeof(buf)) != 0 &&
            bc_sm2_name_equal(buf, path)) {
            if (out != NULL) {
                *out = *c;
            }
            ok = true;
        }
    }
    bc_unlock(&t->lock);
    return ok;
}

const char *bc_clip_state_str(bc_clip_state_t s)
{
    switch (s) {
    case BC_CLIP_FREE:        return "free";
    case BC_CLIP_PENDING:     return "pending";
    case BC_CLIP_READY:       return "ready";
    case BC_CLIP_QUEUED:      return "queued";
    case BC_CLIP_UPLOADING:   return "uploading";
    case BC_CLIP_DONE:        return "done";
    case BC_CLIP_SMALL:       return "small";
    case BC_CLIP_QUARANTINED: return "quarantined";
    default:                  return "unknown";
    }
}

/* ---- locked helpers ---------------------------------------------------- */

bc_clip_t *bc_cliptab_find_locked(bc_cliptab_t *t, uint8_t root, uint32_t day_key, uint8_t layout,
                                  const char *name)
{
    uint32_t h = bc_hash_str(name);
    for (uint32_t i = 0; i < t->capacity; i++) {
        bc_clip_t *c = &t->clips[i];
        if (c->state != BC_CLIP_FREE && c->name_hash == h && c->day_key == day_key &&
            c->layout == layout && c->root == root && strcmp(c->name, name) == 0) {
            return c;
        }
    }
    return NULL;
}

bc_clip_t *bc_cliptab_add_locked(bc_cliptab_t *t, uint8_t root, uint32_t day_key, uint8_t layout,
                                 const char *name)
{
    size_t len = strlen(name);
    if (len >= BC_CLIP_NAME_MAX || root >= BC_ROOT_COUNT) {
        return NULL;
    }
    for (uint32_t i = 0; i < t->capacity; i++) {
        bc_clip_t *c = &t->clips[i];
        if (c->state == BC_CLIP_FREE) {
            memset(c, 0, sizeof(*c));
            c->state = BC_CLIP_PENDING;
            c->layout = layout;
            c->root = root;
            c->why = BC_WHY_FIRST_SIGHTING;
            c->mp4 = BC_MP4_NOT_CHECKED;
            c->day_key = day_key;
            c->name_hash = bc_hash_str(name);
            c->gen = ++t->gen_counter;
            memcpy(c->name, name, len + 1);
            t->used++;
            t->root_used[root]++;
            return c;
        }
    }
    return NULL;
}

void bc_cliptab_remove_locked(bc_cliptab_t *t, bc_clip_t *c)
{
    if (c->state != BC_CLIP_FREE) {
        c->state = BC_CLIP_FREE;
        c->name[0] = '\0';
        if (t->used > 0) {
            t->used--;
        }
        if (c->root < BC_ROOT_COUNT && t->root_used[c->root] > 0) {
            t->root_used[c->root]--;
        }
    }
}

void bc_clip_reset_observation(bc_cliptab_t *t, bc_clip_t *c)
{
    c->flags = (uint8_t)(c->flags & ~(BC_CLIP_F_OBSERVED | BC_CLIP_F_STABLE_BAD | BC_CLIP_F_EXT_BOUNDING |
                                      BC_CLIP_F_CRC_VALID));
    c->crc32 = 0;
    c->n_ext = 0;
    c->start_cluster = 0;
    c->mp4 = BC_MP4_NOT_CHECKED;
    c->upload_offset = 0;
    c->attempts = 0;
    c->retry_at_ms = 0;
    /* rejects is kept: it counts the hub's rejections of this file. */
    c->gen = ++t->gen_counter;
}

bc_sealed_day_t *bc_cliptab_sealed_find_locked(bc_cliptab_t *t, uint8_t root, uint32_t day_key)
{
    for (uint32_t i = 0; i < t->sealed_used; i++) {
        if (t->sealed[i].day_key == day_key && t->sealed[i].root == root) {
            return &t->sealed[i];
        }
    }
    return NULL;
}

void bc_cliptab_sealed_remove_locked(bc_cliptab_t *t, uint8_t root, uint32_t day_key)
{
    for (uint32_t i = 0; i < t->sealed_used; i++) {
        if (t->sealed[i].day_key == day_key && t->sealed[i].root == root) {
            t->sealed[i] = t->sealed[t->sealed_used - 1];
            t->sealed_used--;
            return;
        }
    }
}
