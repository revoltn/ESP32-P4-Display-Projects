/*
 * PC tests: the readiness rule, the cursor record, the upload queue logic.
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <string.h>

#include "bctest.h"
#include "blink_core.h"

/* ---- the readiness rule: one test per rule --------------------------------- */

static const bc_ready_cfg_t k_cfg = { 65536, 10000 };

/* Inputs for which every rule holds. */
static bc_ready_in_t ready_inputs(void)
{
    bc_ready_in_t in;
    memset(&in, 0, sizeof(in));
    in.dated_mp4 = true;
    in.size = 300000;
    in.start_cluster = 77;
    in.have_prev = true;
    in.prev_size = 300000;
    in.prev_cluster = 77;
    in.prev_ms = 100000;
    in.now_ms = 110000;
    in.journal = BC_J_CLEAN;
    in.mp4_checked = true;
    in.mp4 = BC_MP4_OK;
    return in;
}

static void ready_all_rules_hold(void)
{
    bc_ready_in_t in = ready_inputs();
    CHECK_EQ(bc_ready_decide(&k_cfg, &in), BC_WHY_NONE);
}

static void ready_rule1_dated_folder(void)
{
    bc_ready_in_t in = ready_inputs();
    in.dated_mp4 = false;
    CHECK_EQ(bc_ready_decide(&k_cfg, &in), BC_WHY_NOT_CLIP);
}

static void ready_rule2_minimum_size(void)
{
    bc_ready_in_t in = ready_inputs();
    in.size = in.prev_size = 65535;
    CHECK_EQ(bc_ready_decide(&k_cfg, &in), BC_WHY_TOO_SMALL);
    in.size = in.prev_size = 65536;                /* exactly 64 KiB is enough */
    CHECK_EQ(bc_ready_decide(&k_cfg, &in), BC_WHY_NONE);
    in.size = in.prev_size = 0;
    CHECK_EQ(bc_ready_decide(&k_cfg, &in), BC_WHY_TOO_SMALL);
}

static void ready_rule3_two_equal_sightings(void)
{
    bc_ready_in_t in = ready_inputs();
    in.have_prev = false;
    CHECK_EQ(bc_ready_decide(&k_cfg, &in), BC_WHY_FIRST_SIGHTING);

    in = ready_inputs();
    in.size = 300001;
    CHECK_EQ(bc_ready_decide(&k_cfg, &in), BC_WHY_SIZE_CHANGED);
    in.size = 299999;                              /* shrinking counts too */
    CHECK_EQ(bc_ready_decide(&k_cfg, &in), BC_WHY_SIZE_CHANGED);

    in = ready_inputs();
    in.start_cluster = 78;
    CHECK_EQ(bc_ready_decide(&k_cfg, &in), BC_WHY_MOVED);

    /* At least 10 s apart. */
    in = ready_inputs();
    in.now_ms = in.prev_ms + 9999;
    CHECK_EQ(bc_ready_decide(&k_cfg, &in), BC_WHY_SETTLING);
    in.now_ms = in.prev_ms + 10000;
    CHECK_EQ(bc_ready_decide(&k_cfg, &in), BC_WHY_NONE);
    in.now_ms = in.prev_ms;                        /* the same scan is not a second sighting */
    CHECK_EQ(bc_ready_decide(&k_cfg, &in), BC_WHY_SETTLING);
    in.now_ms = in.prev_ms - 1;                    /* time going backwards proves nothing */
    CHECK_EQ(bc_ready_decide(&k_cfg, &in), BC_WHY_SETTLING);
}

static void ready_rule4_no_host_write_between(void)
{
    bc_ready_in_t in = ready_inputs();
    in.journal = BC_J_WRITTEN;
    CHECK_EQ(bc_ready_decide(&k_cfg, &in), BC_WHY_HOST_WROTE);
    in.journal = BC_J_UNKNOWN;                     /* cannot prove it: same as written */
    CHECK_EQ(bc_ready_decide(&k_cfg, &in), BC_WHY_JOURNAL_LOST);
    /* A write restarts the observation even before the interval is over. */
    in.journal = BC_J_WRITTEN;
    in.now_ms = in.prev_ms + 1;
    CHECK_EQ(bc_ready_decide(&k_cfg, &in), BC_WHY_HOST_WROTE);
}

static void ready_rule5_whole_mp4(void)
{
    bc_ready_in_t in = ready_inputs();
    in.mp4_checked = false;                        /* the costly check comes last */
    CHECK_EQ(bc_ready_decide(&k_cfg, &in), BC_WHY_NEED_MP4_CHECK);
    in.mp4_checked = true;
    in.mp4 = BC_MP4_OVERRUN;
    CHECK_EQ(bc_ready_decide(&k_cfg, &in), BC_WHY_MP4_INVALID);
    in.mp4 = BC_MP4_NO_MOOV;
    CHECK_EQ(bc_ready_decide(&k_cfg, &in), BC_WHY_MP4_INVALID);
    in.mp4 = BC_MP4_NOT_CHECKED;
    CHECK_EQ(bc_ready_decide(&k_cfg, &in), BC_WHY_MP4_INVALID);
}

static void ready_rule_order(void)
{
    /* Everything wrong at once: the cheapest, earliest rule is reported, and
     * the box check is never asked for while an earlier rule fails. */
    bc_ready_in_t in = ready_inputs();
    in.mp4_checked = false;
    in.journal = BC_J_WRITTEN;
    in.now_ms = in.prev_ms;
    in.start_cluster = 1;
    in.size = 70000;
    CHECK_EQ(bc_ready_decide(&k_cfg, &in), BC_WHY_SIZE_CHANGED);
    in.size = in.prev_size;
    CHECK_EQ(bc_ready_decide(&k_cfg, &in), BC_WHY_MOVED);
    in.start_cluster = in.prev_cluster;
    CHECK_EQ(bc_ready_decide(&k_cfg, &in), BC_WHY_HOST_WROTE);
    in.journal = BC_J_CLEAN;
    CHECK_EQ(bc_ready_decide(&k_cfg, &in), BC_WHY_SETTLING);
    in.now_ms = in.prev_ms + 10000;
    CHECK_EQ(bc_ready_decide(&k_cfg, &in), BC_WHY_NEED_MP4_CHECK);
    for (int w = BC_WHY_NONE; w < BC_WHY__COUNT; w++) {
        CHECK(strcmp(bc_why_str((bc_why_t)w), "unknown") != 0);
    }
}

void suite_ready(void)
{
    RUN(ready_all_rules_hold);
    RUN(ready_rule1_dated_folder);
    RUN(ready_rule2_minimum_size);
    RUN(ready_rule3_two_equal_sightings);
    RUN(ready_rule4_no_host_write_between);
    RUN(ready_rule5_whole_mp4);
    RUN(ready_rule_order);
}

/* ---- a small table to work on ------------------------------------------------ */

typedef struct {
    bc_clip_t clips[16];
    bc_sealed_day_t sealed[4];
    bc_cliptab_t tab;
} trig_t;

static bc_volume_t some_volume(uint32_t serial)
{
    bc_volume_t v;
    memset(&v, 0, sizeof(v));
    v.scheme = BC_PT_MBR;
    v.part_start = 32;
    v.part_sectors = 125000000;
    v.vbr.fs_type = BC_FS_EXFAT;
    v.vbr.serial = serial;
    v.vbr.sectors_per_cluster = 256;
    v.vbr.cluster_count = 480000;
    return v;
}

static void trig_init(trig_t *r)
{
    bc_volume_t v = some_volume(0x1234ABCD);
    bc_cliptab_init(&r->tab, r->clips, 16, r->sealed, 4, NULL);
    bc_cliptab_reset(&r->tab, &v, 0);
}

/* Add a validated clip: name "HH-MM-SS_cam_001.mp4" in day folder day_key. */
static bc_clip_t *add_ready(trig_t *r, uint32_t day_key, const char *name, uint64_t size)
{
    bc_clip_t *c = bc_cliptab_add_locked(&r->tab, BC_ROOT_BLINK, day_key, BC_SM2_LAYOUT_DAY, name);
    bc_sm2_name_t nm;
    if (c == NULL) {
        return NULL;
    }
    c->size = size;
    c->state = BC_CLIP_READY;
    c->start_cluster = 100 + (uint32_t)(c - r->clips);
    c->n_ext = 1;
    c->ext[0].lba = 100000 + 10000 * (uint32_t)(c - r->clips);
    c->ext[0].count = (uint32_t)((size + 511) / 512);
    c->flags |= BC_CLIP_F_OBSERVED;
    if (bc_sm2_parse_day_layout_name(name, &nm)) {
        c->epoch_s = bc_utc_to_epoch(2000u + BC_DAY_KEY_YY(day_key), BC_DAY_KEY_MM(day_key),
                                     BC_DAY_KEY_DD(day_key), nm.hour, nm.minute, nm.second);
    }
    return c;
}

/* ---- cursor record ----------------------------------------------------------- */

static void cursor_roundtrip(void)
{
    trig_t r;
    bc_cursor_rec_t rec, back;
    uint8_t blob[BC_CURSOR_BLOB_SIZE + 4];

    bc_cliptab_init(&r.tab, r.clips, 16, r.sealed, 4, NULL);
    CHECK(!bc_cursor_from_table(&r.tab, &rec));    /* no volume known yet */

    trig_init(&r);
    r.tab.cursor_day = 260427;
    CHECK(bc_cursor_from_table(&r.tab, &rec));
    CHECK_EQ(rec.serial, 0x1234ABCD);
    CHECK_EQ(rec.cursor_day, 260427);
    CHECK_EQ(rec.fs_type, BC_FS_EXFAT);

    CHECK_EQ(bc_cursor_encode(&rec, blob, 10), 0);             /* buffer too small */
    CHECK_EQ(bc_cursor_encode(&rec, blob, sizeof(blob)), BC_CURSOR_BLOB_SIZE);
    CHECK(bc_cursor_decode(blob, BC_CURSOR_BLOB_SIZE, &back));
    CHECK(memcmp(&rec, &back, sizeof(rec)) == 0);

    /* The byte layout is fixed (little-endian), whatever the compiler does. */
    CHECK(memcmp(blob, "BCCU\x01\x00\x04\x00\xCD\xAB\x34\x12\x20\x00\x00\x00", 16) == 0);
    CHECK_EQ(blob[28] | (blob[29] << 8) | (blob[30] << 16), 260427);

    char hex[9];
    bc_volume_serial_str(0x1234ABCD, hex);
    CHECK_STR(hex, "1234ABCD");
    bc_volume_serial_str(0x0000000F, hex);
    CHECK_STR(hex, "0000000F");
}

static void cursor_rejects_damage(void)
{
    trig_t r;
    bc_cursor_rec_t rec, back;
    uint8_t blob[BC_CURSOR_BLOB_SIZE], bad[BC_CURSOR_BLOB_SIZE];

    trig_init(&r);
    r.tab.cursor_day = 260427;
    CHECK(bc_cursor_from_table(&r.tab, &rec));
    CHECK_EQ(bc_cursor_encode(&rec, blob, sizeof(blob)), BC_CURSOR_BLOB_SIZE);

    CHECK(!bc_cursor_decode(blob, BC_CURSOR_BLOB_SIZE - 1, &back));   /* truncated */
    CHECK(!bc_cursor_decode(NULL, BC_CURSOR_BLOB_SIZE, &back));
    for (unsigned i = 0; i < BC_CURSOR_BLOB_SIZE; i++) {              /* any flipped bit */
        memcpy(bad, blob, sizeof(bad));
        bad[i] ^= 0x10;
        CHECK(!bc_cursor_decode(bad, sizeof(bad), &back));
    }
    memset(bad, 0, sizeof(bad));                                      /* erased NVS */
    CHECK(!bc_cursor_decode(bad, sizeof(bad), &back));
    memset(bad, 0xFF, sizeof(bad));
    CHECK(!bc_cursor_decode(bad, sizeof(bad), &back));

    /* A cursor that is not a date is refused even with a good checksum. */
    rec.cursor_day = 261340;
    CHECK_EQ(bc_cursor_encode(&rec, bad, sizeof(bad)), BC_CURSOR_BLOB_SIZE);
    CHECK(!bc_cursor_decode(bad, sizeof(bad), &back));
    rec.cursor_day = 0;                                               /* "from the beginning" is fine */
    CHECK_EQ(bc_cursor_encode(&rec, bad, sizeof(bad)), BC_CURSOR_BLOB_SIZE);
    CHECK(bc_cursor_decode(bad, sizeof(bad), &back));
}

static void cursor_apply_at_boot(void)
{
    trig_t r;
    bc_cursor_rec_t rec, now;
    bc_volume_t same = some_volume(0x1234ABCD);
    bc_volume_t other = some_volume(0x99990000);

    trig_init(&r);
    r.tab.cursor_day = 260427;
    CHECK(bc_cursor_from_table(&r.tab, &rec));

    /* Reboot: a new, empty table gets the stored record. */
    trig_t b;
    bc_cliptab_init(&b.tab, b.clips, 16, b.sealed, 4, NULL);
    bc_cursor_apply(&b.tab, &rec);
    CHECK(b.tab.vol_valid);
    CHECK_EQ(b.tab.cursor_day, 260427);
    CHECK(bc_volume_same(&b.tab.vol, &same));      /* the scan will recognise the volume */
    CHECK(!bc_volume_same(&b.tab.vol, &other));    /* and a reformatted one will not match */
    CHECK(bc_cursor_from_table(&b.tab, &now));
    CHECK(memcmp(&rec, &now, sizeof(rec)) == 0);
}

void suite_cursor(void)
{
    RUN(cursor_roundtrip);
    RUN(cursor_rejects_damage);
    RUN(cursor_apply_at_boot);
}

/* ---- upload queue --------------------------------------------------------------- */

static void upload_query_newest_first(void)
{
    trig_t r;
    bc_query_item_t q[8];
    trig_init(&r);
    add_ready(&r, 260427, "23-00-00_a_001.mp4", 100000);
    add_ready(&r, 260428, "04-38-40_a_001.mp4", 200000);
    add_ready(&r, 260428, "04-38-40_a_002.mp4", 210000);   /* same second, later slot */
    add_ready(&r, 260426, "12-00-00_b_001.mp4", 300000);
    add_ready(&r, 260428, "09-15-00_b_001.mp4", 400000);
    bc_clip_t *pending = add_ready(&r, 260428, "10-00-00_c_001.mp4", 500000);
    pending->state = BC_CLIP_PENDING;                      /* not validated: never offered */

    CHECK_EQ(bc_upload_query_batch(&r.tab, q, 8), 5);
    CHECK_STR(q[0].path, "blink/26-04/26-04-28/09-15-00_b_001.mp4");
    CHECK_STR(q[1].path, "blink/26-04/26-04-28/04-38-40_a_001.mp4");
    CHECK_STR(q[2].path, "blink/26-04/26-04-28/04-38-40_a_002.mp4");
    CHECK_STR(q[3].path, "blink/26-04/26-04-27/23-00-00_a_001.mp4");
    CHECK_STR(q[4].path, "blink/26-04/26-04-26/12-00-00_b_001.mp4");
    CHECK_EQ(q[0].size, 400000);
    /* A smaller batch takes the newest. */
    CHECK_EQ(bc_upload_query_batch(&r.tab, q, 2), 2);
    CHECK_STR(q[1].path, "blink/26-04/26-04-28/04-38-40_a_001.mp4");
    CHECK(!bc_upload_queue_empty(&r.tab));
}

static void upload_hub_answers(void)
{
    trig_t r;
    bc_query_item_t q[8];
    bc_clip_t c;
    trig_init(&r);
    add_ready(&r, 260428, "01-00-00_a_001.mp4", 100000);
    add_ready(&r, 260428, "02-00-00_a_001.mp4", 200000);
    add_ready(&r, 260428, "03-00-00_a_001.mp4", 300000);
    add_ready(&r, 260428, "04-00-00_a_001.mp4", 400000);
    CHECK_EQ(bc_upload_query_batch(&r.tab, q, 8), 4);      /* 04, 03, 02, 01 */

    CHECK(bc_upload_query_answer(&r.tab, &q[0], BC_HUB_HELD, 0));
    CHECK(bc_upload_query_answer(&r.tab, &q[1], BC_HUB_MISSING, 0));
    CHECK(bc_upload_query_answer(&r.tab, &q[2], BC_HUB_PARTIAL, 65536));
    CHECK(bc_upload_query_answer(&r.tab, &q[3], BC_HUB_PARTIAL, 999999));  /* beyond the file: start over */

    CHECK(bc_cliptab_find_path(&r.tab, q[0].path, &c));
    CHECK_EQ(c.state, BC_CLIP_DONE);
    CHECK(bc_cliptab_find_path(&r.tab, q[1].path, &c));
    CHECK_EQ(c.state, BC_CLIP_QUEUED);
    CHECK_EQ(c.upload_offset, 0);
    CHECK(bc_cliptab_find_path(&r.tab, q[2].path, &c));
    CHECK_EQ(c.state, BC_CLIP_QUEUED);
    CHECK_EQ(c.upload_offset, 65536);
    CHECK(bc_cliptab_find_path(&r.tab, q[3].path, &c));
    CHECK_EQ(c.upload_offset, 0);

    /* Asked and answered: nothing left to ask. */
    CHECK_EQ(bc_upload_query_batch(&r.tab, q, 8), 0);

    /* An answer for an entry that changed meanwhile is dropped. */
    bc_clip_t *n = add_ready(&r, 260428, "05-00-00_a_001.mp4", 500000);
    CHECK_EQ(bc_upload_query_batch(&r.tab, q, 8), 1);
    bc_clip_reset_observation(&r.tab, n);                  /* what the scan does on a size change */
    n->state = BC_CLIP_READY;
    CHECK(!bc_upload_query_answer(&r.tab, &q[0], BC_HUB_HELD, 0));
    CHECK_EQ(n->state, BC_CLIP_READY);
    q[0].slot = 9999;                                      /* nonsense slot */
    CHECK(!bc_upload_query_answer(&r.tab, &q[0], BC_HUB_HELD, 0));
}

static void upload_job_lifecycle(void)
{
    trig_t r;
    bc_query_item_t q[4];
    bc_upload_job_t job, job2;
    bc_clip_t c;
    trig_init(&r);
    add_ready(&r, 260427, "08-00-00_a_001.mp4", 100000);
    add_ready(&r, 260428, "09-00-00_a_001.mp4", 200000);
    CHECK(!bc_upload_next(&r.tab, 0, &job));               /* the hub has not asked for anything yet */
    CHECK_EQ(bc_upload_query_batch(&r.tab, q, 4), 2);
    CHECK(bc_upload_query_answer(&r.tab, &q[0], BC_HUB_MISSING, 0));
    CHECK(bc_upload_query_answer(&r.tab, &q[1], BC_HUB_PARTIAL, 4096));

    /* Newest first (FR-CLIP-08). */
    CHECK(bc_upload_next(&r.tab, 1000, &job));
    CHECK_STR(job.path, "blink/26-04/26-04-28/09-00-00_a_001.mp4");
    CHECK_EQ(job.size, 200000);
    CHECK_EQ(job.offset, 0);
    CHECK_EQ(job.n_ext, 1);
    CHECK_EQ(job.day_key, 260428);
    CHECK(bc_cliptab_find_path(&r.tab, job.path, &c));
    CHECK_EQ(c.state, BC_CLIP_UPLOADING);
    CHECK_EQ(job.start_cluster, c.start_cluster);

    /* The same clip is not handed out twice; the next one is. */
    CHECK(bc_upload_next(&r.tab, 1000, &job2));
    CHECK_STR(job2.path, "blink/26-04/26-04-27/08-00-00_a_001.mp4");
    CHECK_EQ(job2.offset, 4096);
    CHECK(!bc_upload_next(&r.tab, 1000, &job));

    bc_upload_finish(&r.tab, &job2, BC_UP_STORED, 0, 2000);
    CHECK(bc_cliptab_find_path(&r.tab, job2.path, &c));
    CHECK_EQ(c.state, BC_CLIP_DONE);
    CHECK_EQ(c.upload_offset, c.size);
    CHECK(!bc_upload_queue_empty(&r.tab));                 /* one still uploading */

    CHECK(bc_cliptab_find_path(&r.tab, "blink/26-04/26-04-28/09-00-00_a_001.mp4", &c));
    job.slot = (uint32_t)0;                                /* restore the first job by lookup */
    for (uint32_t i = 0; i < 16; i++) {
        if (r.clips[i].state == BC_CLIP_UPLOADING) {
            job.slot = i;
            job.gen = r.clips[i].gen;
        }
    }
    bc_upload_finish(&r.tab, &job, BC_UP_ALREADY_HELD, 0, 2000);
    CHECK(bc_upload_queue_empty(&r.tab));
    bc_clip_counts_t n;
    bc_cliptab_counts(&r.tab, &n);
    CHECK_EQ(n.done, 2);
}

static bc_upload_job_t one_queued_job(trig_t *r, bc_ms_t now)
{
    bc_query_item_t q[2];
    bc_upload_job_t job;
    memset(&job, 0, sizeof(job));
    trig_init(r);
    add_ready(r, 260428, "09-00-00_a_001.mp4", 200000);
    CHECK_EQ(bc_upload_query_batch(&r->tab, q, 2), 1);
    CHECK(bc_upload_query_answer(&r->tab, &q[0], BC_HUB_MISSING, 0));
    CHECK(bc_upload_next(&r->tab, now, &job));
    return job;
}

/* Outcome of a PUT answer with this status, "final" and "error". */
static bc_upload_outcome_t outcome_of(int status, bool final, const char *error)
{
    bc_put_answer_t a;
    memset(&a, 0, sizeof(a));
    a.final = final;
    snprintf(a.error, sizeof(a.error), "%s", error);
    return bc_upload_outcome_from_http(status, &a);
}

static void upload_failures_back_off(void)
{
    trig_t r;
    bc_upload_job_t job = one_queued_job(&r, 0);
    static const uint32_t delays[] = { 1000, 2000, 5000, 10000, 30000, 30000, 30000 };
    bc_ms_t t = 0;

    for (size_t i = 0; i < sizeof(delays) / sizeof(delays[0]); i++) {
        CHECK_EQ(bc_upload_backoff_ms((unsigned)i + 1), delays[i]);
        bc_upload_finish(&r.tab, &job, BC_UP_FAILED, 0, t);
        CHECK_EQ(r.clips[job.slot].state, BC_CLIP_QUEUED);
        CHECK(!bc_upload_next(&r.tab, t + delays[i] - 1, &job));   /* not before the delay */
        t += delays[i];
        CHECK(bc_upload_next(&r.tab, t, &job));
    }
    /* A success clears the count. */
    bc_upload_finish(&r.tab, &job, BC_UP_STORED, 0, t);
    CHECK_EQ(r.clips[job.slot].attempts, 0);
    CHECK_EQ(r.clips[job.slot].state, BC_CLIP_DONE);

    /* The hub's answers (hub/blink_hub/api_device.py and ingest.py, PUT /clips/{path}). */
    CHECK_EQ(outcome_of(201, false, ""), BC_UP_STORED);
    CHECK_EQ(outcome_of(200, false, ""), BC_UP_ALREADY_HELD);
    CHECK_EQ(outcome_of(202, false, "forced"), BC_UP_RESUME_AT);
    CHECK_EQ(outcome_of(408, false, "stalled"), BC_UP_RESUME_AT);
    CHECK_EQ(outcome_of(409, false, "offset_mismatch"), BC_UP_RESUME_AT);
    CHECK_EQ(outcome_of(422, false, "crc_mismatch"), BC_UP_REJECTED);
    CHECK_EQ(outcome_of(422, true, "not_playable"), BC_UP_REJECTED_FINAL);
    /* 400: only "bad_path" is about the clip; the rest are malformed requests. */
    CHECK_EQ(outcome_of(400, false, "bad_path"), BC_UP_REFUSED);
    CHECK_EQ(outcome_of(400, false, "bad_volume"), BC_UP_FAILED);
    CHECK_EQ(outcome_of(400, false, "bad_crc"), BC_UP_FAILED);
    CHECK_EQ(outcome_of(400, false, "bad_length"), BC_UP_FAILED);
    CHECK_EQ(outcome_of(400, false, "body_too_long"), BC_UP_FAILED);
    CHECK_EQ(outcome_of(400, false, "bad_request"), BC_UP_FAILED);
    CHECK_EQ(outcome_of(400, false, ""), BC_UP_FAILED);
    CHECK_EQ(bc_upload_outcome_from_http(400, NULL), BC_UP_FAILED);        /* no readable body */
    CHECK_EQ(outcome_of(413, false, "too_large"), BC_UP_REFUSED);
    CHECK_EQ(bc_upload_outcome_from_http(413, NULL), BC_UP_REFUSED);
    CHECK_EQ(outcome_of(503, false, "checker_unavailable"), BC_UP_HUB_BUSY);
    CHECK_EQ(outcome_of(507, false, "share_full"), BC_UP_HUB_BUSY);
    CHECK_EQ(outcome_of(500, false, ""), BC_UP_FAILED);
    CHECK_EQ(outcome_of(401, false, ""), BC_UP_FAILED);
    CHECK_EQ(outcome_of(403, false, ""), BC_UP_FAILED);
    CHECK_EQ(bc_upload_outcome_from_http(-1, NULL), BC_UP_FAILED);
    CHECK_EQ(outcome_of(200, true, ""), BC_UP_ALREADY_HELD);              /* "final" only matters on 422 */
    CHECK_EQ(bc_upload_outcome_from_http(422, NULL), BC_UP_REJECTED);     /* no body: not final */
    for (int o = BC_UP_STORED; o <= BC_UP_SOURCE_CHANGED; o++) {
        CHECK(strcmp(bc_upload_outcome_str((bc_upload_outcome_t)o), "unknown") != 0);
    }
}

static void upload_hub_busy_and_refused(void)
{
    trig_t r;
    bc_upload_job_t job = one_queued_job(&r, 0);
    bc_clip_t *c = &r.clips[job.slot];

    /* 503 after the last byte: the hub kept the bytes (Upload-Offset = size). Wait at least
     * the hub's Retry-After of 60 s, then resume from its offset. */
    bc_upload_finish(&r.tab, &job, BC_UP_HUB_BUSY, 200000, 1000);
    CHECK_EQ(c->state, BC_CLIP_QUEUED);
    CHECK(!bc_upload_next(&r.tab, 1000 + BC_UPLOAD_BUSY_MS - 1, &job));
    CHECK(bc_upload_next(&r.tab, 1000 + BC_UPLOAD_BUSY_MS, &job));
    CHECK_EQ(job.offset, 200000);
    /* 507 (share full) carries no offset: the one we had is kept. */
    bc_upload_finish(&r.tab, &job, BC_UP_HUB_BUSY, BC_UPLOAD_OFFSET_UNKNOWN, 70000);
    CHECK_EQ(c->upload_offset, 200000);
    CHECK(bc_upload_next(&r.tab, 70000 + BC_UPLOAD_BUSY_MS, &job));
    /* A 409 without an offset keeps ours too; the next PUT learns the hub's. */
    bc_upload_finish(&r.tab, &job, BC_UP_RESUME_AT, BC_UPLOAD_OFFSET_UNKNOWN, 140000);
    CHECK_EQ(c->upload_offset, 200000);

    /* 422 with final: give up on this file at once. */
    job = one_queued_job(&r, 0);
    c = &r.clips[job.slot];
    bc_upload_finish(&r.tab, &job, BC_UP_REJECTED_FINAL, 0, 100);
    CHECK_EQ(c->state, BC_CLIP_QUARANTINED);
    CHECK_EQ(c->why, BC_WHY_HUB_REFUSED);
    CHECK(bc_upload_queue_empty(&r.tab));

    /* 400 / 413: the same. */
    job = one_queued_job(&r, 0);
    c = &r.clips[job.slot];
    bc_upload_finish(&r.tab, &job, BC_UP_REFUSED, 0, 100);
    CHECK_EQ(c->state, BC_CLIP_QUARANTINED);

    /* Reader errors: a changed or vanished file goes back to the readiness rule; a card or
     * filesystem problem is retried later. */
    CHECK_EQ(bc_upload_outcome_from_reader(BC_ERR_STATE), BC_UP_SOURCE_CHANGED);
    CHECK_EQ(bc_upload_outcome_from_reader(BC_ERR_ABORTED), BC_UP_SOURCE_CHANGED);
    CHECK_EQ(bc_upload_outcome_from_reader(BC_ERR_NOT_FOUND), BC_UP_SOURCE_CHANGED);
    CHECK_EQ(bc_upload_outcome_from_reader(BC_ERR_IO), BC_UP_FAILED);
    CHECK_EQ(bc_upload_outcome_from_reader(BC_ERR_TRANSIENT), BC_UP_FAILED);
}

static void upload_crc_is_kept_per_generation(void)
{
    trig_t r;
    bc_upload_job_t job = one_queued_job(&r, 0);
    CHECK(!job.crc_valid);
    bc_upload_set_crc(&r.tab, &job, 0xDEADBEEFu);
    CHECK(job.crc_valid);
    /* Interrupted: the resumed job comes with the CRC, no second read of the file. */
    bc_upload_finish(&r.tab, &job, BC_UP_RESUME_AT, 65536, 10);
    CHECK(bc_upload_next(&r.tab, 10, &job));
    CHECK(job.crc_valid);
    CHECK_EQ(job.crc32, 0xDEADBEEFu);
    /* The file changed: the CRC goes with the old generation. */
    bc_upload_finish(&r.tab, &job, BC_UP_SOURCE_CHANGED, 0, 20);
    CHECK((r.clips[job.slot].flags & BC_CLIP_F_CRC_VALID) == 0);
    /* A CRC for a job that is no longer current is not stored. */
    bc_upload_set_crc(&r.tab, &job, 0x12345678u);
    CHECK((r.clips[job.slot].flags & BC_CLIP_F_CRC_VALID) == 0);
}

static void upload_query_rejected_by_hub(void)
{
    trig_t r;
    bc_query_item_t q[4];
    bc_clip_t c;
    trig_init(&r);
    add_ready(&r, 260428, "01-00-00_a_001.mp4", 100000);
    CHECK_EQ(bc_upload_query_batch(&r.tab, q, 4), 1);
    CHECK(bc_upload_query_answer(&r.tab, &q[0], BC_HUB_REJECTED, 0));
    CHECK(bc_cliptab_find_path(&r.tab, q[0].path, &c));
    CHECK_EQ(c.state, BC_CLIP_QUARANTINED);
    CHECK_EQ(c.why, BC_WHY_HUB_REFUSED);
    CHECK(bc_upload_queue_empty(&r.tab));
}

static void upload_resume_offset(void)
{
    trig_t r;
    bc_upload_job_t job = one_queued_job(&r, 0);

    /* 409 with the hub's offset: go again from there, at once. */
    bc_upload_finish(&r.tab, &job, BC_UP_RESUME_AT, 131072, 500);
    CHECK(bc_upload_next(&r.tab, 500, &job));
    CHECK_EQ(job.offset, 131072);
    /* An offset past the end makes no sense: start over. */
    bc_upload_finish(&r.tab, &job, BC_UP_RESUME_AT, 200001, 600);
    CHECK(bc_upload_next(&r.tab, 600, &job));
    CHECK_EQ(job.offset, 0);
    bc_upload_finish(&r.tab, &job, BC_UP_RESUME_AT, 200000, 700);      /* everything but the commit */
    CHECK(bc_upload_next(&r.tab, 700, &job));
    CHECK_EQ(job.offset, 200000);
    /* Hub and device disagreeing over and over must not spin. */
    bc_upload_finish(&r.tab, &job, BC_UP_RESUME_AT, 0, 800);
    CHECK(!bc_upload_next(&r.tab, 800, &job));
    CHECK(bc_upload_next(&r.tab, 800 + 10000, &job));
}

static void upload_rejected_and_changed(void)
{
    trig_t r;
    bc_upload_job_t job = one_queued_job(&r, 0);
    bc_clip_t *c = &r.clips[job.slot];
    uint32_t gen0 = c->gen;

    /* 422: the hub could not use it. Prove the file complete again. */
    bc_upload_finish(&r.tab, &job, BC_UP_REJECTED, 0, 100);
    CHECK_EQ(c->state, BC_CLIP_PENDING);
    CHECK((c->flags & BC_CLIP_F_OBSERVED) == 0);
    CHECK(c->gen != gen0);
    CHECK_EQ(c->rejects, 1);
    CHECK(bc_upload_queue_empty(&r.tab));

    /* A result for the old generation of the entry is ignored. */
    c->state = BC_CLIP_UPLOADING;
    bc_upload_finish(&r.tab, &job, BC_UP_STORED, 0, 200);
    CHECK_EQ(c->state, BC_CLIP_UPLOADING);

    /* Rejected again and again: give up on the file and report it. */
    for (unsigned i = 2; i <= BC_UPLOAD_MAX_REJECTS; i++) {
        job.gen = c->gen;
        c->state = BC_CLIP_UPLOADING;
        bc_upload_finish(&r.tab, &job, BC_UP_REJECTED, 0, 300);
        CHECK_EQ(c->rejects, i);
        CHECK_EQ(c->state, i < BC_UPLOAD_MAX_REJECTS ? BC_CLIP_PENDING : BC_CLIP_QUARANTINED);
    }

    /* The host wrote into the file during the upload. */
    job = one_queued_job(&r, 0);
    c = &r.clips[job.slot];
    bc_upload_finish(&r.tab, &job, BC_UP_SOURCE_CHANGED, 0, 100);
    CHECK_EQ(c->state, BC_CLIP_PENDING);
    CHECK_EQ(c->why, BC_WHY_HOST_WROTE);
    CHECK_EQ(c->rejects, 0);
}

void suite_upload(void)
{
    RUN(upload_query_newest_first);
    RUN(upload_hub_answers);
    RUN(upload_job_lifecycle);
    RUN(upload_failures_back_off);
    RUN(upload_resume_offset);
    RUN(upload_rejected_and_changed);
    RUN(upload_hub_busy_and_refused);
    RUN(upload_crc_is_kept_per_generation);
    RUN(upload_query_rejected_by_hub);
}
