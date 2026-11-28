/*
 * PC test bed: a stand-in for the hub's clip ingest (see hubsim.h).
 * SPDX-License-Identifier: MIT
 *
 * Mirrors hub/blink_hub/ingest.py (query(), state(), receive(), _receive_locked(), _finalise(),
 * _reject()) as of 2026-11-21. Where this file and the hub disagree, the hub is right.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bc_crc32.h"
#include "bc_json.h"
#include "bc_mp4.h"
#include "bc_sm2path.h"
#include "hubsim.h"

void hubsim_init(hubsim_t *h)
{
    memset(h, 0, sizeof(*h));
}

void hubsim_free(hubsim_t *h)
{
    for (unsigned i = 0; i < h->n; i++) {
        free(h->clips[i].data);
    }
    memset(h, 0, sizeof(*h));
}

static void reply_init(hubsim_reply_t *out, int status)
{
    memset(out, 0, sizeof(*out));
    out->status = status;
}

static void set_offset(hubsim_reply_t *out, uint64_t off)
{
    out->has_upload_offset = true;
    out->upload_offset = off;
}

/* ^[A-Za-z0-9][A-Za-z0-9_.-]{0,63}$ */
static bool volume_ok(const char *v)
{
    size_t n = v != NULL ? strlen(v) : 0;
    if (n == 0 || n > 64) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = v[i];
        bool alnum = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (!alnum && (i == 0 || (c != '_' && c != '.' && c != '-'))) {
            return false;
        }
    }
    return true;
}

static int hexv(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool parse_crc(const char *s, uint32_t *crc)
{
    uint32_t v = 0;
    if (s == NULL || strlen(s) != 8) {
        return false;
    }
    for (int i = 0; i < 8; i++) {
        int d = hexv(s[i]);
        if (d < 0) {
            return false;
        }
        v = (v << 4) | (uint32_t)d;
    }
    *crc = v;
    return true;
}

static bool parse_dec(const char *s, uint64_t *v)
{
    uint64_t x = 0;
    if (s == NULL || *s == '\0') {
        return false;
    }
    for (; *s != '\0'; s++) {
        if (*s < '0' || *s > '9') {
            return false;
        }
        x = x * 10u + (uint64_t)(*s - '0');
    }
    *v = x;
    return true;
}

/* "/clips/<percent-encoded path>[?offset=N]" -> path, offset. */
static bool parse_target(const char *target, char *path, size_t path_size, uint64_t *offset, bool *has_offset)
{
    const char *p = target;
    size_t n = 0;

    *has_offset = false;
    if (strncmp(p, "/clips/", 7) != 0) {
        return false;
    }
    p += 7;
    while (*p != '\0' && *p != '?') {
        char c = *p++;
        if (c == '%') {
            int a = hexv(p[0]), b = a >= 0 ? hexv(p[1]) : -1;
            if (b < 0) {
                return false;
            }
            c = (char)(a * 16 + b);
            p += 2;
        }
        if (n + 1 >= path_size) {
            return false;
        }
        path[n++] = c;
    }
    path[n] = '\0';
    if (*p == '?') {
        if (strncmp(p + 1, "offset=", 7) != 0 || !parse_dec(p + 8, offset)) {
            return false;
        }
        *has_offset = true;
    }
    return n > 0;
}

/* sm2.parse() as a whole, and _refusal(): our parser stands in for the hub's. NULL = acceptable. */
static const char *refusal(const hubsim_t *h, const char *path)
{
    bc_sm2_clip_t c;
    if (strlen(path) > 255) {
        return "bad_path";
    }
    if (strstr(path, "/.tmp/") != NULL) {
        return "in_progress";
    }
    if (!bc_sm2_parse_path(path, &c)) {
        return "layout";
    }
    if (c.root == BC_ROOT_BACKUP && !h->archive_backup) {
        return "backup_folder_off";
    }
    return NULL;
}

static hubsim_clip_t *find(hubsim_t *h, const char *volume, const char *path, uint64_t size)
{
    for (unsigned i = 0; i < h->n; i++) {
        hubsim_clip_t *c = &h->clips[i];
        if (c->size == size && strcmp(c->volume, volume) == 0 && strcmp(c->path, path) == 0) {
            return c;
        }
    }
    return NULL;
}

const hubsim_clip_t *hubsim_find(const hubsim_t *h, const char *volume, const char *path, uint64_t size)
{
    return find((hubsim_t *)h, volume, path, size);
}

/* ---- POST /clips/query ----------------------------------------------------------- */

typedef struct {
    char path[BC_PATH_MAX + 16];
    uint64_t size;
} qitem_t;

void hubsim_query(hubsim_t *h, const char *body, hubsim_reply_t *out)
{
    static qitem_t items[512];
    char volume[80] = "";
    char key[16];
    unsigned n = 0;
    bc_json_t j;

    if (h->down) {
        reply_init(out, -1);
        return;
    }
    h->queries++;
    bc_json_init(&j, body, strlen(body));
    bool ok = bc_json_enter_object(&j);
    while (ok && bc_json_next_member(&j, key, sizeof(key))) {
        if (strcmp(key, "volume") == 0) {
            ok = bc_json_get_string(&j, volume, sizeof(volume), NULL);
        } else if (strcmp(key, "clips") == 0) {
            ok = bc_json_enter_array(&j);
            while (ok && bc_json_next_element(&j)) {
                char k2[16];
                if (n >= 500 || !bc_json_enter_object(&j)) {       /* MAX_QUERY_BATCH */
                    ok = false;
                    break;
                }
                items[n].path[0] = '\0';
                items[n].size = UINT64_MAX;
                while (bc_json_next_member(&j, k2, sizeof(k2))) {
                    if (strcmp(k2, "path") == 0) {
                        (void)bc_json_get_string(&j, items[n].path, sizeof(items[n].path), NULL);
                    } else if (strcmp(k2, "size") == 0) {
                        (void)bc_json_get_u64(&j, &items[n].size);
                    } else {
                        (void)bc_json_skip(&j);
                    }
                }
                if (!bc_json_ok(&j) || items[n].path[0] == '\0' || items[n].size == UINT64_MAX) {
                    ok = false;
                    break;
                }
                n++;
            }
        } else {
            ok = bc_json_skip(&j);
        }
    }
    if (!ok || !bc_json_finish(&j) || !volume_ok(volume)) {
        reply_init(out, 400);
        snprintf(out->body, sizeof(out->body), "{\"error\":\"invalid_request\"}");
        return;
    }

    /* Three lists; anything not listed is held. */
    char *missing = (char *)calloc(1, 65536), *partial = (char *)calloc(1, 65536), *rejected = (char *)calloc(1, 65536);
    size_t pm = 0, pp = 0, pr = 0;
    bool fm = true, fp = true, fr = true;
    for (unsigned i = 0; i < n; i++) {
        const char *why = refusal(h, items[i].path);
        hubsim_clip_t *c = why == NULL ? find(h, volume, items[i].path, items[i].size) : NULL;
        if (why == NULL && c != NULL && c->state == HS_REJECTED) {
            why = "not_playable";
        }
        if (why != NULL) {
            bc_json_put_raw(rejected, 65536, &pr, fr ? "{\"path\":" : ",{\"path\":");
            bc_json_put_string(rejected, 65536, &pr, items[i].path);
            bc_json_put_raw(rejected, 65536, &pr, ",\"reason\":");
            bc_json_put_string(rejected, 65536, &pr, why);
            bc_json_put_raw(rejected, 65536, &pr, "}");
            fr = false;
        } else if (c == NULL || (c->state == HS_PARTIAL && c->have == 0)) {
            if (!fm) {
                bc_json_put_raw(missing, 65536, &pm, ",");
            }
            bc_json_put_string(missing, 65536, &pm, items[i].path);
            fm = false;
        } else if (c->state == HS_PARTIAL) {
            bc_json_put_raw(partial, 65536, &pp, fp ? "{\"path\":" : ",{\"path\":");
            bc_json_put_string(partial, 65536, &pp, items[i].path);
            bc_json_put_raw(partial, 65536, &pp, ",\"offset\":");
            bc_json_put_u64(partial, 65536, &pp, c->have);
            bc_json_put_raw(partial, 65536, &pp, "}");
            fp = false;
        }
        /* complete: held, not listed */
    }
    reply_init(out, 200);
    snprintf(out->body, sizeof(out->body), "{\"missing\":[%s],\"partial\":[%s],\"rejected\":[%s]}",
             missing, partial, rejected);
    free(missing);
    free(partial);
    free(rejected);
}

/* ---- HEAD /clips/{path} ------------------------------------------------------------ */

void hubsim_head(hubsim_t *h, const char *target, const char *volume, uint64_t upload_length,
                 hubsim_reply_t *out)
{
    char path[BC_PATH_MAX + 16];
    uint64_t off;
    bool has_off;

    if (h->down) {
        reply_init(out, -1);
        return;
    }
    h->heads++;
    if (!parse_target(target, path, sizeof(path), &off, &has_off) || refusal(h, path) != NULL) {
        reply_init(out, 404);
        return;
    }
    hubsim_clip_t *c = find(h, volume, path, upload_length);
    if (c == NULL || c->state == HS_REJECTED) {
        reply_init(out, 404);
        return;
    }
    reply_init(out, 200);
    out->complete = c->state == HS_COMPLETE;
    set_offset(out, out->complete ? c->size : c->have);
}

/* ---- PUT /clips/{path}?offset=N ------------------------------------------------------ */

static int mp4_mem_read(void *ctx, uint64_t off, void *buf, uint32_t len)
{
    const hubsim_clip_t *c = (const hubsim_clip_t *)ctx;
    if (off + len > c->size) {
        return -1;
    }
    memcpy(buf, c->data + off, len);
    return 0;
}

static void reject(hubsim_t *h, hubsim_clip_t *c, const char *reason, hubsim_reply_t *out)
{
    (void)h;
    c->reject_count++;
    bool final = strcmp(reason, "not_playable") == 0 && c->reject_count >= HUBSIM_REJECTS_BEFORE_FINAL;
    if (final) {
        c->state = HS_REJECTED;
    } else {
        c->have = 0;                          /* the part file is deleted */
    }
    reply_init(out, 422);
    snprintf(out->body, sizeof(out->body), "{\"error\":\"%s\",\"detail\":\"\",\"attempts\":%u,\"final\":%s}",
             reason, c->reject_count, final ? "true" : "false");
}

void hubsim_put(hubsim_t *h, const char *target, const char *volume, const char *upload_length,
                const char *crc32, const uint8_t *body, uint64_t body_len, hubsim_reply_t *out)
{
    char path[BC_PATH_MAX + 16];
    uint64_t size = 0, offset = 0;
    bool has_off = false;
    uint32_t crc = 0;

    if (h->down) {
        reply_init(out, -1);
        return;
    }
    h->puts++;
    if (!volume_ok(volume)) {
        reply_init(out, 400);
        snprintf(out->body, sizeof(out->body), "{\"error\":\"bad_volume\"}");
        return;
    }
    if (!parse_crc(crc32, &crc)) {
        reply_init(out, 400);
        snprintf(out->body, sizeof(out->body), "{\"error\":\"bad_crc\"}");
        return;
    }
    if (!parse_target(target, path, sizeof(path), &offset, &has_off) || !parse_dec(upload_length, &size) ||
        size == 0 || offset > size) {
        reply_init(out, 400);
        snprintf(out->body, sizeof(out->body), "{\"error\":\"bad_length\"}");
        return;
    }
    const char *why = refusal(h, path);
    if (why != NULL) {
        reply_init(out, 400);
        snprintf(out->body, sizeof(out->body), "{\"error\":\"bad_path\",\"reason\":\"%s\"}", why);
        return;
    }

    hubsim_clip_t *c = find(h, volume, path, size);
    if (c != NULL && c->state == HS_COMPLETE) {
        reply_init(out, 200);
        set_offset(out, size);
        snprintf(out->body, sizeof(out->body), "{\"status\":\"held\",\"event\":\"ev_%u\"}", c->filed_order);
        return;
    }
    if (c != NULL && c->state == HS_REJECTED) {
        reply_init(out, 422);
        snprintf(out->body, sizeof(out->body), "{\"error\":\"not_playable\",\"final\":true,\"attempts\":%u}",
                 c->reject_count);
        return;
    }
    if (c == NULL) {
        if (h->n >= HUBSIM_MAX_CLIPS) {
            reply_init(out, 507);
            snprintf(out->body, sizeof(out->body), "{\"error\":\"share_full\"}");
            return;
        }
        c = &h->clips[h->n++];
        memset(c, 0, sizeof(*c));
        snprintf(c->volume, sizeof(c->volume), "%s", volume);
        snprintf(c->path, sizeof(c->path), "%s", path);
        c->size = size;
        c->data = (uint8_t *)calloc(1, (size_t)size);
        c->state = HS_PARTIAL;
    }
    c->puts++;

    if (h->force_status > 0) {
        int st = h->force_status;
        if (h->force_times > 1) {
            h->force_times--;
        } else {
            h->force_status = 0;
            h->force_times = 0;
        }
        reply_init(out, st);
        if (st == 503 || st == 202 || st == 408 || st == 409) {
            set_offset(out, c->have);
            snprintf(out->body, sizeof(out->body), "{\"error\":\"%s\",\"offset\":%llu}",
                     st == 503 ? "checker_unavailable" : (st == 408 ? "stalled" : "forced"),
                     (unsigned long long)c->have);
        } else if (st == 507) {
            snprintf(out->body, sizeof(out->body), "{\"error\":\"share_full\"}");
        } else {
            snprintf(out->body, sizeof(out->body), "{\"error\":\"%s\"}",
                     h->force_error != NULL ? h->force_error : "forced");
        }
        return;
    }
    if (offset != c->have) {
        reply_init(out, 409);
        set_offset(out, c->have);
        snprintf(out->body, sizeof(out->body), "{\"error\":\"offset_mismatch\",\"offset\":%llu}",
                 (unsigned long long)c->have);
        return;
    }
    if (body_len > size - c->have) {
        reply_init(out, 400);
        set_offset(out, c->have);
        snprintf(out->body, sizeof(out->body), "{\"error\":\"body_too_long\",\"offset\":%llu}",
                 (unsigned long long)c->have);
        return;
    }

    uint64_t take = body_len;
    bool cut = false;
    if (h->cut_after > 0 && body_len > h->cut_after) {
        take = h->cut_after;
        cut = true;
        h->cut_after = 0;
    }
    if (take > 0) {
        memcpy(c->data + c->have, body, (size_t)take);
        if (h->corrupt_next) {
            c->data[c->have + take / 2] ^= 0x5A;            /* damaged in transit */
            h->corrupt_next = false;
        }
    }
    c->have += take;
    h->body_bytes += take;
    if (cut) {
        reply_init(out, -1);                                /* the connection went away */
        if (h->down_after_cut) {
            h->down = true;
            h->down_after_cut = false;
        }
        return;
    }
    if (c->have < size) {
        reply_init(out, 202);
        set_offset(out, c->have);
        snprintf(out->body, sizeof(out->body), "{\"status\":\"partial\",\"offset\":%llu}",
                 (unsigned long long)c->have);
        return;
    }

    /* Every byte is here: length, CRC-32, then the "playable" check. */
    uint32_t got = bc_crc32_update(0, c->data, (size_t)size);
    if (got != crc) {
        reject(h, c, "crc_mismatch", out);
        return;
    }
    if (bc_mp4_check(mp4_mem_read, c, size, NULL) != BC_MP4_OK ||
        (h->unplayable != NULL && strstr(c->path, h->unplayable) != NULL)) {
        reject(h, c, "not_playable", out);
        return;
    }
    c->crc_ok = got;
    /* The same bytes already filed under another key (another path, another volume)? */
    for (unsigned i = 0; i < h->n; i++) {
        const hubsim_clip_t *twin = &h->clips[i];
        if (twin != c && twin->state == HS_COMPLETE && twin->duplicate_of == 0 && twin->size == size &&
            memcmp(twin->data, c->data, (size_t)size) == 0) {
            c->state = HS_COMPLETE;
            c->duplicate_of = i + 1;
            h->duplicates++;
            reply_init(out, 200);
            set_offset(out, size);
            snprintf(out->body, sizeof(out->body), "{\"status\":\"held\",\"duplicate\":true,\"event\":\"ev_%u\"}",
                     twin->filed_order);
            return;
        }
    }
    c->state = HS_COMPLETE;
    c->filed_order = ++h->filed;
    reply_init(out, 201);
    set_offset(out, size);
    snprintf(out->body, sizeof(out->body), "{\"status\":\"created\",\"event\":\"ev_%u\",\"camera\":\"cam\",\"path\":\"clips/x.mp4\"}",
             c->filed_order);
}
