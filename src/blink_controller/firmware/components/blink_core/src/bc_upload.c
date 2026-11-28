/*
 * blink_core: the upload side that does not depend on HTTP.
 * SPDX-License-Identifier: MIT
 */
#include <string.h>

#include "bc_crc32.h"
#include "bc_json.h"
#include "bc_upload.h"

static const char TAG[] = "bc_upload";

/* ---- cursor record ------------------------------------------------------ */

#define CURSOR_VERSION 1u

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

bool bc_cursor_from_table(bc_cliptab_t *t, bc_cursor_rec_t *out)
{
    bool ok;

    memset(out, 0, sizeof(*out));
    bc_lock(&t->lock);
    ok = t->vol_valid;
    if (ok) {
        out->fs_type = (uint8_t)t->vol.vbr.fs_type;
        out->serial = t->vol.vbr.serial;
        out->part_start = t->vol.part_start;
        out->part_sectors = t->vol.part_sectors;
        out->sectors_per_cluster = t->vol.vbr.sectors_per_cluster;
        out->cluster_count = t->vol.vbr.cluster_count;
        out->cursor_day = t->cursor_day;
    }
    bc_unlock(&t->lock);
    return ok;
}

size_t bc_cursor_encode(const bc_cursor_rec_t *rec, uint8_t *buf, size_t buf_size)
{
    if (buf == NULL || buf_size < BC_CURSOR_BLOB_SIZE) {
        return 0;
    }
    buf[0] = 'B';
    buf[1] = 'C';
    buf[2] = 'C';
    buf[3] = 'U';
    wr16(buf + 4, CURSOR_VERSION);
    buf[6] = rec->fs_type;
    buf[7] = 0;
    wr32(buf + 8, rec->serial);
    wr32(buf + 12, rec->part_start);
    wr32(buf + 16, rec->part_sectors);
    wr32(buf + 20, rec->sectors_per_cluster);
    wr32(buf + 24, rec->cluster_count);
    wr32(buf + 28, rec->cursor_day);
    wr32(buf + 32, bc_crc32_update(0, buf, 32));
    return BC_CURSOR_BLOB_SIZE;
}

bool bc_cursor_decode(const uint8_t *buf, size_t len, bc_cursor_rec_t *out)
{
    if (buf == NULL || out == NULL || len != BC_CURSOR_BLOB_SIZE) {
        return false;
    }
    if (buf[0] != 'B' || buf[1] != 'C' || buf[2] != 'C' || buf[3] != 'U') {
        return false;
    }
    if ((uint32_t)(buf[4] | (buf[5] << 8)) != CURSOR_VERSION) {
        return false;
    }
    if (rd32(buf + 32) != bc_crc32_update(0, buf, 32)) {
        return false;
    }
    uint32_t day = rd32(buf + 28);
    if (day != 0 && !bc_date_valid(2000u + BC_DAY_KEY_YY(day), BC_DAY_KEY_MM(day), BC_DAY_KEY_DD(day))) {
        return false;
    }
    if (day > BC_DAY_KEY(99, 12, 31)) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->fs_type = buf[6];
    out->serial = rd32(buf + 8);
    out->part_start = rd32(buf + 12);
    out->part_sectors = rd32(buf + 16);
    out->sectors_per_cluster = rd32(buf + 20);
    out->cluster_count = rd32(buf + 24);
    out->cursor_day = day;
    return true;
}

void bc_cursor_apply(bc_cliptab_t *t, const bc_cursor_rec_t *rec)
{
    bc_volume_t vol;

    memset(&vol, 0, sizeof(vol));
    vol.part_index = -1;
    vol.part_start = rec->part_start;
    vol.part_sectors = rec->part_sectors;
    vol.vbr.fs_type = (bc_fs_type_t)rec->fs_type;
    vol.vbr.serial = rec->serial;
    vol.vbr.sectors_per_cluster = rec->sectors_per_cluster;
    vol.vbr.cluster_count = rec->cluster_count;
    bc_cliptab_reset(t, &vol, rec->cursor_day);
}

void bc_volume_serial_str(uint32_t serial, char buf[9])
{
    static const char hex[] = "0123456789ABCDEF";
    for (int i = 0; i < 8; i++) {
        buf[i] = hex[(serial >> (28 - 4 * i)) & 0xFu];
    }
    buf[8] = '\0';
}

/* ---- asking the hub ------------------------------------------------------ */

/*
 * Newest-first walk over entries in one state. Call with the lock held. Pass
 * *last = NULL to get the newest; then the previous result to get the next.
 * Ties on the time are broken by slot number so that every entry is visited.
 */
static bc_clip_t *next_newest(bc_cliptab_t *t, uint8_t state, bc_ms_t now, bool honour_retry,
                              const bc_clip_t *last)
{
    bc_clip_t *best = NULL;

    for (uint32_t i = 0; i < t->capacity; i++) {
        bc_clip_t *c = &t->clips[i];
        if (c->state != state || (honour_retry && c->retry_at_ms > now)) {
            continue;
        }
        if (last != NULL) {
            bool after = c->epoch_s < last->epoch_s || (c->epoch_s == last->epoch_s && c > last);
            if (!after) {
                continue;
            }
        }
        if (best == NULL || c->epoch_s > best->epoch_s) {
            best = c;
        }
    }
    return best;
}

unsigned bc_upload_query_batch(bc_cliptab_t *t, bc_query_item_t *out, unsigned max)
{
    unsigned n = 0;
    const bc_clip_t *last = NULL;

    bc_lock(&t->lock);
    while (n < max) {
        bc_clip_t *c = next_newest(t, BC_CLIP_READY, 0, false, last);
        if (c == NULL) {
            break;
        }
        last = c;
        if (bc_clip_path(c, out[n].path, sizeof(out[n].path)) == 0) {
            continue;
        }
        out[n].slot = (uint32_t)(c - t->clips);
        out[n].gen = c->gen;
        out[n].size = c->size;
        n++;
    }
    bc_unlock(&t->lock);
    return n;
}

bool bc_upload_query_answer(bc_cliptab_t *t, const bc_query_item_t *item, bc_hub_answer_t answer,
                            uint64_t offset)
{
    bool ok = false;

    bc_lock(&t->lock);
    if (item->slot < t->capacity) {
        bc_clip_t *c = &t->clips[item->slot];
        if (c->state == BC_CLIP_READY && c->gen == item->gen) {
            switch (answer) {
            case BC_HUB_HELD:
                c->state = BC_CLIP_DONE;
                break;
            case BC_HUB_PARTIAL:
                c->state = BC_CLIP_QUEUED;
                c->upload_offset = offset <= c->size ? offset : 0;
                break;
            case BC_HUB_REJECTED:
                /* The hub's parser or a final check refused it: do not send it,
                 * count it as failed. A change to the file reopens it. */
                BC_LOGW(TAG, "%s: listed as rejected by the hub's query answer", item->path);
                c->state = BC_CLIP_QUARANTINED;
                c->why = BC_WHY_HUB_REFUSED;
                break;
            case BC_HUB_MISSING:
            default:
                c->state = BC_CLIP_QUEUED;
                c->upload_offset = 0;
                break;
            }
            ok = true;
        }
    }
    bc_unlock(&t->lock);
    return ok;
}

size_t bc_upload_query_json(const char *volume, const bc_query_item_t *items, unsigned n,
                            char *buf, size_t buf_size)
{
    size_t pos = 0;

    if (buf == NULL || buf_size == 0 || volume == NULL) {
        return 0;
    }
    buf[0] = '\0';
    bc_json_put_raw(buf, buf_size, &pos, "{\"volume\":");
    bc_json_put_string(buf, buf_size, &pos, volume);
    bc_json_put_raw(buf, buf_size, &pos, ",\"clips\":[");
    for (unsigned i = 0; i < n; i++) {
        bc_json_put_raw(buf, buf_size, &pos, i == 0 ? "{\"path\":" : ",{\"path\":");
        bc_json_put_string(buf, buf_size, &pos, items[i].path);
        bc_json_put_raw(buf, buf_size, &pos, ",\"size\":");
        bc_json_put_u64(buf, buf_size, &pos, items[i].size);
        bc_json_put_raw(buf, buf_size, &pos, "}");
    }
    bc_json_put_raw(buf, buf_size, &pos, "]}");
    if (pos >= buf_size) {
        buf[0] = '\0';
        return 0;
    }
    return pos;
}

/* Read a string into strbuf. On failure tells "did not fit" (the value was a
 * valid string) from "not a string". */
static bc_err_t take_string(bc_json_t *j, char *strbuf, size_t strbuf_size, size_t *used, const char **out)
{
    bc_json_t saved = *j;
    size_t len = 0;

    if (*used < strbuf_size && bc_json_get_string(j, strbuf + *used, strbuf_size - *used, &len)) {
        *out = strbuf + *used;
        *used += len + 1;
        return BC_OK;
    }
    *j = saved;
    if (bc_json_peek(j) == BC_JSON_STRING && bc_json_skip(j)) {
        return BC_ERR_NO_SPACE;
    }
    return BC_ERR_ARG;
}

static bc_err_t parse_query_answer(const char *json, size_t len, bc_hub_reply_t *out, unsigned max,
                                   unsigned *n, char *strbuf, size_t strbuf_size);

bc_err_t bc_upload_parse_query_answer(const char *json, size_t len, bc_hub_reply_t *out, unsigned max,
                                      unsigned *n, char *strbuf, size_t strbuf_size)
{
    bc_err_t err = parse_query_answer(json, len, out, max, n, strbuf, strbuf_size);
    if (err != BC_OK) {
        *n = 0;                              /* a half-read answer is no answer */
    }
    return err;
}

static bc_err_t parse_query_answer(const char *json, size_t len, bc_hub_reply_t *out, unsigned max,
                                   unsigned *n, char *strbuf, size_t strbuf_size)
{
    bc_json_t j;
    char key[16];
    size_t used = 0;
    bool have_missing = false, have_partial = false;
    bc_err_t err = BC_OK;

    *n = 0;
    bc_json_init(&j, json, len);
    if (out == NULL || strbuf == NULL || !bc_json_enter_object(&j)) {
        return BC_ERR_ARG;
    }
    while (err == BC_OK && bc_json_next_member(&j, key, sizeof(key))) {
        bool missing = strcmp(key, "missing") == 0;
        bool partial = strcmp(key, "partial") == 0;
        bool rejected = strcmp(key, "rejected") == 0;
        if (!missing && !partial && !rejected) {
            (void)bc_json_skip(&j);          /* a member this version does not know */
            continue;
        }
        have_missing |= missing;
        have_partial |= partial;
        if (!bc_json_enter_array(&j)) {
            return BC_ERR_ARG;
        }
        while (err == BC_OK && bc_json_next_element(&j)) {
            const char *path = NULL;
            uint64_t offset = 0;
            bool have_offset = false;
            if (*n >= max) {
                err = BC_ERR_NO_SPACE;
                break;
            }
            if (missing) {
                err = take_string(&j, strbuf, strbuf_size, &used, &path);
            } else {
                char k2[16];
                if (!bc_json_enter_object(&j)) {
                    return BC_ERR_ARG;
                }
                while (err == BC_OK && bc_json_next_member(&j, k2, sizeof(k2))) {
                    if (strcmp(k2, "path") == 0) {
                        err = take_string(&j, strbuf, strbuf_size, &used, &path);
                    } else if (partial && strcmp(k2, "offset") == 0) {
                        have_offset = bc_json_get_u64(&j, &offset);
                    } else {
                        (void)bc_json_skip(&j);  /* "reason" and anything newer */
                    }
                }
                if (err == BC_OK && (path == NULL || (partial && !have_offset))) {
                    return BC_ERR_ARG;
                }
            }
            if (err == BC_OK && bc_json_ok(&j)) {
                out[*n].path = path;
                out[*n].answer = missing ? BC_HUB_MISSING : (partial ? BC_HUB_PARTIAL : BC_HUB_REJECTED);
                out[*n].offset = offset;
                (*n)++;
            }
        }
    }
    if (err != BC_OK) {
        *n = 0;
        return err;
    }
    if (!bc_json_finish(&j) || !have_missing || !have_partial) {
        *n = 0;
        return BC_ERR_ARG;
    }
    return BC_OK;
}

unsigned bc_upload_query_apply(bc_cliptab_t *t, const bc_query_item_t *items, unsigned n,
                               const bc_hub_reply_t *replies, unsigned n_replies)
{
    unsigned changed = 0;

    for (unsigned i = 0; i < n; i++) {
        bc_hub_answer_t answer = BC_HUB_HELD;      /* not named: the hub holds it */
        uint64_t offset = 0;
        for (unsigned r = 0; r < n_replies; r++) {
            if (replies[r].path != NULL && strcmp(replies[r].path, items[i].path) == 0) {
                answer = replies[r].answer;
                offset = replies[r].offset;
                break;
            }
        }
        if (bc_upload_query_answer(t, &items[i], answer, offset)) {
            changed++;
        }
    }
    return changed;
}

/* ---- sending ------------------------------------------------------------- */

bool bc_upload_next(bc_cliptab_t *t, bc_ms_t now, bc_upload_job_t *job)
{
    bool ok = false;
    const bc_clip_t *last = NULL;

    bc_lock(&t->lock);
    for (;;) {
        bc_clip_t *c = next_newest(t, BC_CLIP_QUEUED, now, true, last);
        if (c == NULL) {
            break;
        }
        last = c;
        memset(job, 0, sizeof(*job));
        if (bc_clip_path(c, job->path, sizeof(job->path)) == 0) {
            continue;
        }
        job->slot = (uint32_t)(c - t->clips);
        job->gen = c->gen;
        job->day_key = c->day_key;
        job->start_cluster = c->start_cluster;
        job->mark = c->obs_mark;
        job->crc_valid = (c->flags & BC_CLIP_F_CRC_VALID) != 0;
        job->crc32 = job->crc_valid ? c->crc32 : 0;
        job->size = c->size;
        job->offset = c->upload_offset;
        job->root = c->root;
        job->n_ext = c->n_ext;
        job->ext_bounding = (c->flags & BC_CLIP_F_EXT_BOUNDING) != 0;
        memcpy(job->ext, c->ext, sizeof(job->ext));
        c->state = BC_CLIP_UPLOADING;
        ok = true;
        break;
    }
    bc_unlock(&t->lock);
    return ok;
}

uint32_t bc_upload_backoff_ms(unsigned attempts)
{
    switch (attempts) {
    case 0:
    case 1:  return 1000;
    case 2:  return 2000;
    case 3:  return 5000;
    case 4:  return 10000;
    default: return 30000;
    }
}

bc_upload_outcome_t bc_upload_outcome_from_http(int status, const bc_put_answer_t *ans)
{
    bool final = ans != NULL && ans->final;

    switch (status) {
    case 201: return BC_UP_STORED;
    case 200: return BC_UP_ALREADY_HELD;
    case 202:                                /* body ended before Upload-Length */
    case 408:                                /* the hub saw no data for 60 s */
    case 409: return BC_UP_RESUME_AT;        /* wrong offset */
    case 422: return final ? BC_UP_REJECTED_FINAL : BC_UP_REJECTED;
    case 400:
        /* Only "bad_path" is about this clip. Any other 400 (bad_volume, bad_crc,
         * bad_length, body_too_long, a validation error, or no readable body)
         * says this request was malformed: a device-side fault that would hit
         * every clip alike, so the clip is retried with back-off rather than
         * quarantined. */
        return (ans != NULL && strcmp(ans->error, "bad_path") == 0) ? BC_UP_REFUSED : BC_UP_FAILED;
    case 413: return BC_UP_REFUSED;          /* larger than the hub accepts */
    case 503:                                /* the hub cannot check clips now; bytes kept */
    case 507: return BC_UP_HUB_BUSY;         /* the share is full */
    default:  return BC_UP_FAILED;
    }
}

const char *bc_upload_outcome_str(bc_upload_outcome_t o)
{
    switch (o) {
    case BC_UP_STORED:         return "stored";
    case BC_UP_ALREADY_HELD:   return "already held";
    case BC_UP_RESUME_AT:      return "resume";
    case BC_UP_REJECTED:       return "rejected";
    case BC_UP_REJECTED_FINAL: return "rejected for good";
    case BC_UP_REFUSED:        return "refused";
    case BC_UP_HUB_BUSY:       return "hub busy";
    case BC_UP_FAILED:         return "failed";
    case BC_UP_SOURCE_CHANGED: return "source changed";
    default:                   return "unknown";
    }
}

bc_upload_outcome_t bc_upload_outcome_from_reader(bc_err_t err)
{
    switch (err) {
    case BC_OK:            return BC_UP_STORED;     /* not a failure; callers do not ask */
    case BC_ERR_STATE:
    case BC_ERR_ABORTED:
    case BC_ERR_NOT_FOUND: return BC_UP_SOURCE_CHANGED;
    default:               return BC_UP_FAILED;
    }
}

void bc_upload_finish(bc_cliptab_t *t, const bc_upload_job_t *job, bc_upload_outcome_t outcome,
                      uint64_t hub_offset, bc_ms_t now)
{
    bc_lock(&t->lock);
    if (job->slot < t->capacity) {
        bc_clip_t *c = &t->clips[job->slot];
        /* If the scan reset the entry meanwhile, this upload is void and the
         * entry is already on its way through the readiness rule again. */
        if (c->state == BC_CLIP_UPLOADING && c->gen == job->gen) {
            uint8_t attempts = c->attempts < 0xFF ? (uint8_t)(c->attempts + 1) : c->attempts;
            bool known = hub_offset != BC_UPLOAD_OFFSET_UNKNOWN;
            switch (outcome) {
            case BC_UP_STORED:
            case BC_UP_ALREADY_HELD:
                c->state = BC_CLIP_DONE;
                c->upload_offset = c->size;
                c->attempts = 0;
                c->rejects = 0;
                break;
            case BC_UP_RESUME_AT:
                c->state = BC_CLIP_QUEUED;
                if (known) {
                    c->upload_offset = hub_offset <= c->size ? hub_offset : 0;
                }
                c->attempts = attempts;
                /* Normally the retry is immediate; back off if the hub and
                 * the device keep disagreeing. */
                c->retry_at_ms = attempts > BC_UPLOAD_RESUME_FREE ? now + bc_upload_backoff_ms(attempts) : now;
                break;
            case BC_UP_REJECTED:
                /* The hub could not use what it received: prove the file
                 * complete again before resending (FR-CLIP-09). */
                bc_clip_reset_observation(t, c);
                if (c->rejects < 0xFF) {
                    c->rejects++;
                }
                c->state = c->rejects >= BC_UPLOAD_MAX_REJECTS ? BC_CLIP_QUARANTINED : BC_CLIP_PENDING;
                c->why = BC_WHY_MP4_INVALID;
                break;
            case BC_UP_REJECTED_FINAL:
            case BC_UP_REFUSED:
                /* Never sent again as it is. The log sink is where the firmware
                 * puts this into its event journal. */
                BC_LOGW(TAG, "%s: %s by the hub, not sent again unless the file changes", job->path,
                        outcome == BC_UP_REFUSED ? "refused (400 bad_path / 413)" : "rejected for good (422 final)");
                c->state = BC_CLIP_QUARANTINED;
                c->why = BC_WHY_HUB_REFUSED;
                c->attempts = 0;
                break;
            case BC_UP_SOURCE_CHANGED:
                bc_clip_reset_observation(t, c);
                c->state = BC_CLIP_PENDING;
                c->why = BC_WHY_HOST_WROTE;
                break;
            case BC_UP_HUB_BUSY: {
                uint32_t wait = bc_upload_backoff_ms(attempts);
                c->state = BC_CLIP_QUEUED;
                if (known) {
                    c->upload_offset = hub_offset <= c->size ? hub_offset : 0;
                }
                c->attempts = attempts;
                c->retry_at_ms = now + (wait > BC_UPLOAD_BUSY_MS ? wait : BC_UPLOAD_BUSY_MS);
                break;
            }
            case BC_UP_FAILED:
            default:
                c->state = BC_CLIP_QUEUED;
                c->attempts = attempts;
                c->retry_at_ms = now + bc_upload_backoff_ms(attempts);
                break;
            }
        }
    }
    bc_unlock(&t->lock);
}

void bc_upload_set_crc(bc_cliptab_t *t, bc_upload_job_t *job, uint32_t crc)
{
    job->crc32 = crc;
    job->crc_valid = true;
    bc_lock(&t->lock);
    if (job->slot < t->capacity) {
        bc_clip_t *c = &t->clips[job->slot];
        if (c->state == BC_CLIP_UPLOADING && c->gen == job->gen) {
            c->crc32 = crc;
            c->flags |= BC_CLIP_F_CRC_VALID;
        }
    }
    bc_unlock(&t->lock);
}

size_t bc_url_encode_path(const char *path, char *buf, size_t buf_size)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t n = 0;

    if (path == NULL || buf == NULL || buf_size == 0) {
        return 0;
    }
    for (const unsigned char *p = (const unsigned char *)path; *p != '\0'; p++) {
        unsigned char c = *p;
        bool keep = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                    c == '-' || c == '.' || c == '_' || c == '~' || c == '/';
        size_t need = keep ? 1 : 3;
        if (n + need >= buf_size) {
            buf[0] = '\0';
            return 0;
        }
        if (keep) {
            buf[n++] = (char)c;
        } else {
            buf[n++] = '%';
            buf[n++] = hex[c >> 4];
            buf[n++] = hex[c & 15];
        }
    }
    buf[n] = '\0';
    return n;
}

size_t bc_upload_put_target(const bc_upload_job_t *job, char *buf, size_t buf_size)
{
    size_t pos;

    if (buf == NULL || buf_size < 8) {
        return 0;
    }
    memcpy(buf, "/clips/", 8);
    pos = 7;
    size_t enc = bc_url_encode_path(job->path, buf + pos, buf_size - pos);
    if (enc == 0) {
        buf[0] = '\0';
        return 0;
    }
    pos += enc;
    bc_json_put_raw(buf, buf_size, &pos, "?offset=");
    bc_json_put_u64(buf, buf_size, &pos, job->offset);
    if (pos >= buf_size) {
        buf[0] = '\0';
        return 0;
    }
    return pos;
}

static void u64_str(uint64_t v, char out[21])
{
    size_t pos = 0;
    out[0] = '\0';
    bc_json_put_u64(out, 21, &pos, v);
}

bool bc_upload_put_headers(const bc_upload_job_t *job, bc_put_headers_t *out)
{
    static const char hex[] = "0123456789abcdef";

    memset(out, 0, sizeof(*out));
    if (!job->crc_valid || job->offset > job->size) {
        return false;
    }
    u64_str(job->size, out->upload_length);
    u64_str(job->size - job->offset, out->content_length);
    for (int i = 0; i < 8; i++) {
        out->crc32[i] = hex[(job->crc32 >> (28 - 4 * i)) & 0xFu];
    }
    out->crc32[8] = '\0';
    return true;
}

bool bc_upload_parse_put_answer(const char *json, size_t len, bc_put_answer_t *out)
{
    bc_json_t j;
    char key[16];

    memset(out, 0, sizeof(*out));
    bc_json_init(&j, json, len);
    if (!bc_json_enter_object(&j)) {
        return false;
    }
    while (bc_json_next_member(&j, key, sizeof(key))) {
        if (strcmp(key, "offset") == 0 && bc_json_peek(&j) == BC_JSON_NUMBER) {
            out->has_offset = bc_json_get_u64(&j, &out->offset);
        } else if (strcmp(key, "final") == 0 &&
                   (bc_json_peek(&j) == BC_JSON_TRUE || bc_json_peek(&j) == BC_JSON_FALSE)) {
            (void)bc_json_get_bool(&j, &out->final);
        } else if (strcmp(key, "error") == 0 && bc_json_peek(&j) == BC_JSON_STRING) {
            char tmp[128];
            bc_json_t saved = j;
            if (!bc_json_get_string(&j, tmp, sizeof(tmp), NULL)) {
                j = saved;
                (void)bc_json_skip(&j);
                tmp[0] = '\0';
            }
            size_t n = strlen(tmp);
            if (n >= sizeof(out->error)) {
                n = sizeof(out->error) - 1;
            }
            memcpy(out->error, tmp, n);
            out->error[n] = '\0';
        } else {
            (void)bc_json_skip(&j);
        }
    }
    if (!bc_json_finish(&j)) {
        memset(out, 0, sizeof(*out));
        return false;
    }
    return true;
}

void bc_backoff_reset(bc_backoff_t *b)
{
    b->failures = 0;
    b->next_ms = 0;
}

void bc_backoff_fail(bc_backoff_t *b, bc_ms_t now)
{
    if (b->failures < 0xFF) {
        b->failures++;
    }
    b->next_ms = now + bc_upload_backoff_ms(b->failures);
}

bool bc_backoff_due(const bc_backoff_t *b, bc_ms_t now)
{
    return b->failures == 0 || now >= b->next_ms;
}

bool bc_upload_queue_empty(bc_cliptab_t *t)
{
    bool empty = true;

    bc_lock(&t->lock);
    for (uint32_t i = 0; i < t->capacity && empty; i++) {
        uint8_t st = t->clips[i].state;
        if (st == BC_CLIP_READY || st == BC_CLIP_QUEUED || st == BC_CLIP_UPLOADING) {
            empty = false;
        }
    }
    bc_unlock(&t->lock);
    return empty;
}

/* ---- reading a clip ------------------------------------------------------ */

static bc_err_t reader_journal(const bc_clip_reader_t *r)
{
    if (r->journal == NULL) {
        return BC_OK;
    }
    return bc_journal_written_since(r->journal, r->job.mark, r->job.ext, r->job.n_ext) == BC_J_CLEAN
               ? BC_OK
               : BC_ERR_ABORTED;
}

void bc_clip_reader_close(bc_clip_reader_t *r)
{
    if (r->fs.ops != NULL) {
        r->fs.ops->file_close(r->fs.ctx);
        r->fs.ops->unmount(r->fs.ctx);
    }
    r->open = false;
}

bc_err_t bc_clip_reader_open(bc_clip_reader_t *r, bc_fs_t fs, const bc_journal_t *journal,
                             const bc_upload_job_t *job)
{
    bc_volume_t vol;
    bc_file_info_t info;
    bc_extent_t ext[BC_CLIP_MAX_EXT];
    unsigned n = 0;
    bool bounding = false;

    memset(r, 0, sizeof(*r));
    r->fs = fs;
    r->journal = journal;
    r->job = *job;
    memset(&info, 0, sizeof(info));

    bc_err_t err = fs.ops->mount(fs.ctx, &vol);
    if (err == BC_OK) {
        err = fs.ops->file_open(fs.ctx, job->path, &info);
    }
    if (err == BC_OK) {
        err = fs.ops->file_extents(fs.ctx, ext, BC_CLIP_MAX_EXT, &n, &bounding);
    }
    if (err == BC_OK) {
        /* It must still be the file the scan validated. */
        if (info.size != job->size || info.start_cluster != job->start_cluster ||
            n != job->n_ext || bounding != job->ext_bounding) {
            err = BC_ERR_STATE;
        }
        for (unsigned i = 0; err == BC_OK && i < n; i++) {
            if (ext[i].lba != job->ext[i].lba || ext[i].count != job->ext[i].count) {
                err = BC_ERR_STATE;
            }
        }
    }
    if (err == BC_OK) {
        err = reader_journal(r);
    }
    if (err != BC_OK) {
        bc_clip_reader_close(r);
        return err;
    }
    r->open = true;
    return BC_OK;
}

bc_err_t bc_clip_reader_read(bc_clip_reader_t *r, uint64_t offset, void *buf, uint32_t len)
{
    if (!r->open) {
        return BC_ERR_STATE;
    }
    bc_err_t err = r->fs.ops->file_read(r->fs.ctx, offset, buf, len);
    if (err != BC_OK) {
        return err;
    }
    /* Checked after the read: a write that raced it makes the data suspect. */
    return reader_journal(r);
}

bc_err_t bc_clip_reader_crc32(bc_clip_reader_t *r, void *scratch, uint32_t scratch_len, uint32_t *crc)
{
    uint32_t c = 0;
    uint64_t pos = 0;

    if (!r->open || scratch == NULL || scratch_len == 0 || crc == NULL) {
        return BC_ERR_ARG;
    }
    while (pos < r->job.size) {
        uint64_t left = r->job.size - pos;
        uint32_t n = left < scratch_len ? (uint32_t)left : scratch_len;
        bc_err_t err = bc_clip_reader_read(r, pos, scratch, n);
        if (err != BC_OK) {
            return err;
        }
        c = bc_crc32_update(c, scratch, n);
        pos += n;
    }
    *crc = c;
    return BC_OK;
}

bc_err_t bc_clip_reader_check(const bc_clip_reader_t *r)
{
    return r->open ? reader_journal(r) : BC_ERR_STATE;
}
