/*
 * PC tests: the whole clip path, card to hub, with simulated time.
 * SPDX-License-Identifier: MIT
 *
 * The "device" below is the loop that clip_scan.c and clip_upload.c will run on the display,
 * written against blink_core alone: the drive state machine decides when to scan, the scan finds
 * ready clips, the hub is asked in batches, and clips are sent newest first with resumable PUTs,
 * mirroring hub/tools/display_protocol.py upload_clip(). The hub is the stand-in in
 * sim/hubsim.c, spoken to with the exact JSON bodies, request targets and header values.
 *
 * Every test ends with the hub's promise checked: each clip on the card is held exactly once and
 * byte for byte, and the device wrote nothing to the card.
 */
#include <stdlib.h>
#include <string.h>

#include "bctest.h"
#include "hubsim.h"
#include "rig.h"

#define SECT_64M 131072u
#define CHUNK    8192u

typedef struct dev {
    rig_t       *r;
    hubsim_t    *hub;
    bc_drive_t   drive;
    bc_backoff_t link;
    char         volume[9];
    /* faults on the device side */
    uint64_t     send_at_most;          /* > 0: the next PUT body stops after this many bytes */
    void       (*before_chunk)(struct dev *d, const bc_upload_job_t *job, uint64_t off);
    unsigned     hook_count;
    /* system.card.archive_backup_folder as the device last fetched it, and as applied */
    bool         backup_want;
    bool         backup_applied;
    /* what happened */
    unsigned     puts, queries, heads, scans;
    bc_ms_t      put_ms[64];            /* when each PUT was sent (the first 64) */
    unsigned     outcomes[BC_UP_SOURCE_CHANGED + 1];
    char         last_put_path[BC_PATH_MAX];
} dev_t;

static void dev_init(dev_t *d, rig_t *r, hubsim_t *hub)
{
    memset(d, 0, sizeof(*d));
    d->r = r;
    d->hub = hub;
    bc_drive_init(&d->drive, NULL, &r->journal, r->now);
    (void)bc_drive_poll(&d->drive, r->now);
    bc_drive_on_card_init(&d->drive, true, r->now);
    bc_drive_on_usb(&d->drive, BC_USB_ATTACHED, r->now);
    bc_backoff_reset(&d->link);
}

/* Ask the hub about every ready clip, newest first, in batches. */
static void dev_query(dev_t *d)
{
    static bc_query_item_t items[BC_QUERY_BATCH_MAX];
    static char body[BC_QUERY_BATCH_MAX * (BC_PATH_MAX + 40) + 64];
    static hubsim_reply_t rep;
    static bc_hub_reply_t replies[BC_QUERY_BATCH_MAX];
    static char strbuf[BC_QUERY_BATCH_MAX * (BC_PATH_MAX + 1)];
    bc_ms_t now = d->r->now;

    while (bc_backoff_due(&d->link, now)) {
        unsigned n = bc_upload_query_batch(&d->r->tab, items, BC_QUERY_BATCH_MAX);
        unsigned nr = 0;
        if (n == 0) {
            return;
        }
        if (bc_upload_query_json(d->volume, items, n, body, sizeof(body)) == 0) {
            return;
        }
        d->queries++;
        hubsim_query(d->hub, body, &rep);
        if (rep.status != 200 ||
            bc_upload_parse_query_answer(rep.body, strlen(rep.body), replies, BC_QUERY_BATCH_MAX, &nr,
                                         strbuf, sizeof(strbuf)) != BC_OK) {
            bc_backoff_fail(&d->link, now);  /* nothing applied: the clips stay "ready" */
            return;
        }
        bc_backoff_reset(&d->link);
        (void)bc_upload_query_apply(&d->r->tab, items, n, replies, nr);
    }
}

static void dev_finish(dev_t *d, const bc_upload_job_t *job, bc_upload_outcome_t o, uint64_t off)
{
    d->outcomes[o]++;
    bc_upload_finish(&d->r->tab, job, o, off, d->r->now);
    if (o == BC_UP_REJECTED || o == BC_UP_SOURCE_CHANGED) {
        /* The clip must be proven again from the card: two fresh sightings. Without this the
         * next scan would wait for a host write or the 5-minute scan. */
        bc_drive_request_scan(&d->drive);
    }
    if (o == BC_UP_FAILED || o == BC_UP_HUB_BUSY) {
        bc_backoff_fail(&d->link, d->r->now);
    } else {
        bc_backoff_reset(&d->link);
    }
}

/* Send the newest queued clip whose time has come. False if there was none. */
static bool dev_upload_one(dev_t *d)
{
    rig_t *r = d->r;
    bc_upload_job_t job;
    bc_clip_reader_t rd;
    bc_put_headers_t h;
    char target[BC_PATH_MAX * 3 + 40];
    static uint8_t chunk[CHUNK];
    static hubsim_reply_t rep;
    bc_err_t err;

    if (!bc_drive_upload_allowed(&d->drive) || !bc_backoff_due(&d->link, r->now) ||
        !bc_upload_next(&r->tab, r->now, &job)) {
        return false;
    }
    bc_drive_set_uploading(&d->drive, true);
    err = bc_clip_reader_open(&rd, bc_fatvol_fs(&r->readvol), &r->journal, &job);
    if (err == BC_OK && !job.crc_valid) {
        uint32_t crc = 0;
        err = bc_clip_reader_crc32(&rd, chunk, sizeof(chunk), &crc);
        if (err == BC_OK) {
            bc_upload_set_crc(&r->tab, &job, crc);
        }
    }
    /* The body: bytes offset..end, read in 8 KiB chunks (one SD lock hold each). */
    uint64_t len = job.size - job.offset;
    if (d->send_at_most > 0 && len > d->send_at_most) {
        len = d->send_at_most;               /* the client's stream ends early */
        d->send_at_most = 0;
    }
    uint8_t *body = (uint8_t *)malloc(len > 0 ? (size_t)len : 1);
    for (uint64_t pos = 0; err == BC_OK && pos < len;) {
        uint32_t n = len - pos < CHUNK ? (uint32_t)(len - pos) : CHUNK;
        if (d->before_chunk != NULL) {
            d->before_chunk(d, &job, job.offset + pos);
        }
        err = bc_clip_reader_read(&rd, job.offset + pos, body + pos, n);
        pos += n;
    }
    if (err != BC_OK) {
        bc_clip_reader_close(&rd);
        free(body);
        dev_finish(d, &job, bc_upload_outcome_from_reader(err), BC_UPLOAD_OFFSET_UNKNOWN);
        bc_drive_set_uploading(&d->drive, false);
        return true;
    }
    bc_clip_reader_close(&rd);

    if (bc_upload_put_target(&job, target, sizeof(target)) == 0 || !bc_upload_put_headers(&job, &h)) {
        free(body);
        dev_finish(d, &job, BC_UP_FAILED, BC_UPLOAD_OFFSET_UNKNOWN);
        bc_drive_set_uploading(&d->drive, false);
        return true;
    }
    if (d->puts < 64) {
        d->put_ms[d->puts] = r->now;
    }
    d->puts++;
    snprintf(d->last_put_path, sizeof(d->last_put_path), "%s", job.path);
    hubsim_put(d->hub, target, d->volume, h.upload_length, h.crc32, body, len, &rep);
    free(body);

    if (rep.status < 0) {
        /* No answer: ask the hub where it got to (display_protocol.upload_clip). */
        static hubsim_reply_t head;
        d->heads++;
        hubsim_head(d->hub, target, d->volume, job.size, &head);
        if (head.status < 0) {
            dev_finish(d, &job, BC_UP_FAILED, BC_UPLOAD_OFFSET_UNKNOWN);
        } else if (head.status == 200 && head.complete) {
            dev_finish(d, &job, BC_UP_ALREADY_HELD, job.size);
        } else {
            dev_finish(d, &job, BC_UP_RESUME_AT, head.status == 200 ? head.upload_offset : 0);
        }
    } else {
        bc_put_answer_t ans;
        (void)bc_upload_parse_put_answer(rep.body, strlen(rep.body), &ans);
        uint64_t off = rep.has_upload_offset ? rep.upload_offset
                                             : (ans.has_offset ? ans.offset : BC_UPLOAD_OFFSET_UNKNOWN);
        dev_finish(d, &job, bc_upload_outcome_from_http(rep.status, &ans), off);
    }
    bc_drive_set_uploading(&d->drive, false);
    return true;
}

/* One second of the device's life. */
static void dev_tick(dev_t *d)
{
    rig_t *r = d->r;
    bc_drive_action_t act = bc_drive_poll(&d->drive, r->now);
    if (act == BC_ACT_CARD_INIT || act == BC_ACT_CARD_REINIT) {
        bc_drive_on_card_init(&d->drive, true, r->now);
    }
    if (d->backup_want != d->backup_applied) {
        /* clip_scan.c: a new archive_backup_folder is applied between two scans; switched off,
         * what was found in blink_backup/ is forgotten at once; either way a scan follows. */
        d->backup_applied = d->backup_want;
        bc_scan_set_backup(&r->scan, d->backup_want);
        if (!d->backup_want) {
            (void)bc_cliptab_drop_root(&r->tab, BC_ROOT_BACKUP);
        }
        bc_drive_request_scan(&d->drive);
    }
    if (bc_drive_scan_due(&d->drive, r->now)) {
        bc_drive_scan_begin(&d->drive, r->now);
        bc_scan_run(&r->scan, r->now, &r->res);
        bc_drive_scan_end(&d->drive, bc_scan_end_kind(&r->res), r->res.recheck_in_ms, r->now);
        d->scans++;
        if (r->res.status == BC_OK) {
            bc_volume_serial_str(r->res.vol.vbr.serial, d->volume);
        }
    }
    if (d->volume[0] != '\0') {
        dev_query(d);
        for (int i = 0; i < 8 && dev_upload_one(d); i++) {
        }
    }
    r->now += 1000;
}

static void dev_run(dev_t *d, unsigned seconds)
{
    for (unsigned s = 0; s < seconds; s++) {
        dev_tick(d);
    }
}

/* Every clip named is on the hub exactly once, byte for byte. */
static bool hub_holds(const dev_t *d, const char *path, uint32_t size, uint32_t seed, mp4_kind_t kind)
{
    const hubsim_clip_t *c = hubsim_find(d->hub, d->volume, path, size);
    return c != NULL && c->state == HS_COMPLETE && c->crc_ok == rig_expected_crc(size, seed, kind);
}

static rig_t *e2e_rig(void)
{
    sm2_format_t f;
    rig_format_default(&f);
    return rig_new(SECT_64M, &f);
}

typedef struct { const char *rel; uint32_t size; uint32_t seed; } clipdef_t;

static void record_all(rig_t *r, const clipdef_t *c, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        (void)rig_record(r, c[i].rel, c[i].size, MP4_GOOD, c[i].seed);
    }
}

/* ---- scenarios -------------------------------------------------------------------------- */

static void e2e_every_clip_archived_once(void)
{
    rig_t *r = e2e_rig();
    hubsim_t *hub = (hubsim_t *)calloc(1, sizeof(hubsim_t));
    dev_t d;
    REQUIRE(r != NULL && hub != NULL);
    hubsim_init(hub);
    dev_init(&d, r, hub);

    static const clipdef_t day1[] = {
        { "26-04/26-04-27/22-10-05_garage_001.mp4", 280000, 1 },
        { "26-04/26-04-27/22-10-05_garage_002.mp4", 310000, 2 },
        { "26-04/26-04-27/23-59-58_front_door_001.mp4", 1500000, 3 },
    };
    static const clipdef_t day2[] = {
        { "26-04/26-04-28/04-38-40_garage_001.mp4", 300000, 4 },
        { "26-04/28-05-00-00_FrontDoor_123456.mp4", 420000, 5 },
        { "26-04/26-04-28/06-00-00_G\xC3\xA4rten Haus #2_001.mp4", 650000, 6 },
    };
    uint64_t total = 0;

    record_all(r, day1, 3);
    dev_run(&d, 60);
    record_all(r, day2, 3);                  /* while the device is running */
    dev_run(&d, 60);

    for (size_t i = 0; i < 3; i++) {
        char p[160];
        snprintf(p, sizeof(p), "blink/%s", day1[i].rel);
        CHECK(hub_holds(&d, p, day1[i].size, day1[i].seed, MP4_GOOD));
        snprintf(p, sizeof(p), "blink/%s", day2[i].rel);
        CHECK(hub_holds(&d, p, day2[i].size, day2[i].seed, MP4_GOOD));
        total += day1[i].size + day2[i].size;
    }
    CHECK_EQ(hub->n, 6);
    CHECK_EQ(hub->filed, 6);
    CHECK_EQ(hub->body_bytes, total);        /* not one byte sent twice */
    CHECK_EQ(d.puts, 6);
    CHECK(bc_upload_queue_empty(&r->tab));
    CHECK_EQ(bc_drive_state(&d.drive, r->now), BC_DRV_HOST_IDLE);
    CHECK(rig_device_clean(r));
    hubsim_free(hub);
    free(hub);
    rig_free(r);
}

static void e2e_after_an_outage_newest_first(void)
{
    rig_t *r = e2e_rig();
    hubsim_t *hub = (hubsim_t *)calloc(1, sizeof(hubsim_t));
    dev_t d;
    char rel[64], path[80];
    REQUIRE(r != NULL && hub != NULL);
    hubsim_init(hub);
    dev_init(&d, r, hub);

    /* The hub is away for three "days" of clips. */
    hub->down = true;
    for (unsigned day = 26; day <= 28; day++) {
        for (unsigned k = 0; k < 3; k++) {
            snprintf(rel, sizeof(rel), "26-04/26-04-%02u/%02u-15-00_cam_001.mp4", day, 8 + 4 * k);
            REQUIRE(rig_record(r, rel, 120000 + 1000 * k, MP4_GOOD, day * 10 + k) == 0);
            dev_run(&d, 40);
        }
    }
    CHECK_EQ(hub->filed, 0);
    CHECK_EQ(r->res.counts.ready, 9);
    CHECK(d.link.failures > 0);              /* the outage was backed off, not hammered */
    CHECK(d.queries < 30);

    hub->down = false;
    dev_run(&d, 60);
    CHECK_EQ(hub->filed, 9);
    /* Filed in the reverse order of recording time (FR-CLIP-08). */
    unsigned expect = 1;
    for (int day = 28; day >= 26; day--) {
        for (int k = 2; k >= 0; k--) {
            snprintf(path, sizeof(path), "blink/26-04/26-04-%02d/%02d-15-00_cam_001.mp4", day, 8 + 4 * k);
            const hubsim_clip_t *c = hubsim_find(hub, d.volume, path, 120000u + 1000u * (unsigned)k);
            CHECK(c != NULL && c->filed_order == expect);
            expect++;
        }
    }
    CHECK(rig_device_clean(r));
    hubsim_free(hub);
    free(hub);
    rig_free(r);
}

static void e2e_interrupted_uploads_resume(void)
{
    rig_t *r = e2e_rig();
    hubsim_t *hub = (hubsim_t *)calloc(1, sizeof(hubsim_t));
    dev_t d;
    const char *path = "blink/26-04/26-04-28/04-38-40_garage_001.mp4";
    REQUIRE(r != NULL && hub != NULL);
    hubsim_init(hub);
    dev_init(&d, r, hub);
    REQUIRE(rig_record(r, "26-04/26-04-28/04-38-40_garage_001.mp4", 1000000, MP4_GOOD, 9) == 0);

    /* The connection dies after 300000 body bytes: HEAD says 300000, the PUT continues there. */
    hub->cut_after = 300000;
    dev_run(&d, 30);
    CHECK(hub_holds(&d, path, 1000000, 9, MP4_GOOD));
    CHECK_EQ(d.heads, 1);
    CHECK_EQ(d.puts, 2);
    CHECK_EQ(hub->body_bytes, 1000000);
    CHECK_EQ(d.outcomes[BC_UP_RESUME_AT], 1);
    CHECK_EQ(d.outcomes[BC_UP_STORED], 1);

    /* Again, and the hub disappears with the connection: the HEAD fails too. The device backs
     * off; when the hub is back its first PUT is at the old offset, the 409 says where to go. */
    REQUIRE(rig_record(r, "26-04/26-04-28/05-00-00_garage_001.mp4", 800000, MP4_GOOD, 10) == 0);
    hub->cut_after = 500000;
    hub->down_after_cut = true;
    unsigned puts0 = d.puts, heads0 = d.heads;
    for (int i = 0; i < 60 && !hub->down; i++) {
        dev_tick(&d);
    }
    CHECK(hub->down);
    CHECK_EQ(d.heads, heads0 + 1);
    CHECK(d.outcomes[BC_UP_FAILED] >= 1);
    dev_run(&d, 5);
    hub->down = false;
    dev_run(&d, 60);
    CHECK(hub_holds(&d, "blink/26-04/26-04-28/05-00-00_garage_001.mp4", 800000, 10, MP4_GOOD));
    CHECK(d.outcomes[BC_UP_RESUME_AT] >= 2);  /* the HEAD of the first part, the 409 here */
    CHECK(d.puts - puts0 >= 3);               /* cut, 409 at the old offset, the rest */
    CHECK_EQ(hub->body_bytes, 1000000u + 800000u);

    /* The client's body ends early (202), the hub stalls (408) or claims another offset (409):
     * each answer carries Upload-Offset and the same clip continues at once. */
    REQUIRE(rig_record(r, "26-04/26-04-28/06-00-00_garage_001.mp4", 600000, MP4_GOOD, 11) == 0);
    d.send_at_most = 200000;
    unsigned resumes0 = d.outcomes[BC_UP_RESUME_AT];
    dev_run(&d, 30);
    CHECK(hub_holds(&d, "blink/26-04/26-04-28/06-00-00_garage_001.mp4", 600000, 11, MP4_GOOD));
    CHECK_EQ(d.outcomes[BC_UP_RESUME_AT], resumes0 + 1);

    REQUIRE(rig_record(r, "26-04/26-04-28/07-00-00_garage_001.mp4", 300000, MP4_GOOD, 12) == 0);
    REQUIRE(rig_record(r, "26-04/26-04-28/08-00-00_garage_001.mp4", 300000, MP4_GOOD, 13) == 0);
    dev_run(&d, 12);                         /* both validated, not yet sent */
    hub->force_status = 408;
    dev_run(&d, 30);
    CHECK(hub_holds(&d, "blink/26-04/26-04-28/07-00-00_garage_001.mp4", 300000, 12, MP4_GOOD));
    CHECK(hub_holds(&d, "blink/26-04/26-04-28/08-00-00_garage_001.mp4", 300000, 13, MP4_GOOD));
    CHECK(rig_device_clean(r));
    hubsim_free(hub);
    free(hub);
    rig_free(r);
}

static void e2e_resume_loop_is_bounded(void)
{
    /* A hub that answers 409 over and over: a few immediate retries, then back-off. */
    rig_t *r = e2e_rig();
    hubsim_t *hub = (hubsim_t *)calloc(1, sizeof(hubsim_t));
    dev_t d;
    REQUIRE(r != NULL && hub != NULL);
    hubsim_init(hub);
    dev_init(&d, r, hub);
    REQUIRE(rig_record(r, "26-04/26-04-28/04-38-40_garage_001.mp4", 200000, MP4_GOOD, 1) == 0);
    hub->force_status = 409;
    hub->force_times = 1000;
    dev_run(&d, 45);
    /* The first PUT and BC_UPLOAD_RESUME_FREE resumes follow each other at once ... */
    REQUIRE(d.puts >= BC_UPLOAD_RESUME_FREE + 2);
    unsigned same_moment = 0;
    for (unsigned i = 0; i < d.puts && i < 64; i++) {
        same_moment += d.put_ms[i] == d.put_ms[0];
    }
    CHECK_EQ(same_moment, BC_UPLOAD_RESUME_FREE + 1);
    /* ... then the back-off steps in: 10 s, then 30 s. */
    CHECK_EQ(d.put_ms[BC_UPLOAD_RESUME_FREE + 1] - d.put_ms[0], 10000);
    CHECK(d.puts <= BC_UPLOAD_RESUME_FREE + 3);
    hub->force_status = 0;
    hub->force_times = 0;
    dev_run(&d, 60);
    CHECK(hub_holds(&d, "blink/26-04/26-04-28/04-38-40_garage_001.mp4", 200000, 1, MP4_GOOD));
    hubsim_free(hub);
    free(hub);
    rig_free(r);
}

static void e2e_damaged_and_unplayable(void)
{
    rig_t *r = e2e_rig();
    hubsim_t *hub = (hubsim_t *)calloc(1, sizeof(hubsim_t));
    dev_t d;
    bc_clip_t c;
    const char *p1 = "blink/26-04/26-04-28/04-38-40_garage_001.mp4";
    const char *p2 = "blink/26-04/26-04-28/05-00-00_broken_001.mp4";
    REQUIRE(r != NULL && hub != NULL);
    hubsim_init(hub);
    dev_init(&d, r, hub);

    /* Damaged in transit: 422 crc_mismatch, not final. The device reads it from the card again
     * (two fresh sightings), asks again and sends it from 0. */
    hub->corrupt_next = true;
    REQUIRE(rig_record(r, "26-04/26-04-28/04-38-40_garage_001.mp4", 300000, MP4_GOOD, 1) == 0);
    dev_run(&d, 120);
    CHECK(hub_holds(&d, p1, 300000, 1, MP4_GOOD));
    CHECK_EQ(d.outcomes[BC_UP_REJECTED], 1);
    CHECK(rig_clip(r, p1, &c));
    CHECK_EQ(c.state, BC_CLIP_DONE);

    /* Not playable on the hub, every time: after the hub's third try it answers final, the
     * device stops, and the next query lists it as rejected. */
    hub->unplayable = "broken";
    REQUIRE(rig_record(r, "26-04/26-04-28/05-00-00_broken_001.mp4", 300000, MP4_GOOD, 2) == 0);
    dev_run(&d, 300);
    CHECK(rig_clip(r, p2, &c));
    CHECK_EQ(c.state, BC_CLIP_QUARANTINED);
    CHECK_EQ(c.why, BC_WHY_HUB_REFUSED);
    CHECK_EQ(d.outcomes[BC_UP_REJECTED], 1 + (HUBSIM_REJECTS_BEFORE_FINAL - 1));
    CHECK_EQ(d.outcomes[BC_UP_REJECTED_FINAL], 1);
    const hubsim_clip_t *hc = hubsim_find(hub, d.volume, p2, 300000);
    REQUIRE(hc != NULL);
    CHECK_EQ(hc->state, HS_REJECTED);
    unsigned puts = d.puts;
    dev_run(&d, 300);
    CHECK_EQ(d.puts, puts);                  /* never sent again */
    CHECK(rig_device_clean(r));
    hubsim_free(hub);
    free(hub);
    rig_free(r);
}

static void e2e_hub_busy_full_and_refusing(void)
{
    rig_t *r = e2e_rig();
    hubsim_t *hub = (hubsim_t *)calloc(1, sizeof(hubsim_t));
    dev_t d;
    bc_clip_t c;
    REQUIRE(r != NULL && hub != NULL);
    hubsim_init(hub);
    dev_init(&d, r, hub);

    /* 503: the hub keeps the bytes and asks for patience: the next try is 60 s later. */
    hub->force_status = 503;
    REQUIRE(rig_record(r, "26-04/26-04-28/04-38-40_garage_001.mp4", 300000, MP4_GOOD, 1) == 0);
    dev_run(&d, 100);
    CHECK_EQ(d.outcomes[BC_UP_HUB_BUSY], 1);
    CHECK(hub_holds(&d, "blink/26-04/26-04-28/04-38-40_garage_001.mp4", 300000, 1, MP4_GOOD));
    REQUIRE(d.puts == 2);
    CHECK(d.put_ms[1] - d.put_ms[0] >= BC_UPLOAD_BUSY_MS);

    /* 507 (share full): the same patience. */
    hub->force_status = 507;
    REQUIRE(rig_record(r, "26-04/26-04-28/05-00-00_garage_001.mp4", 300000, MP4_GOOD, 2) == 0);
    dev_run(&d, 100);
    CHECK_EQ(d.outcomes[BC_UP_HUB_BUSY], 2);
    CHECK(hub_holds(&d, "blink/26-04/26-04-28/05-00-00_garage_001.mp4", 300000, 2, MP4_GOOD));
    REQUIRE(d.puts == 4);
    CHECK(d.put_ms[3] - d.put_ms[2] >= BC_UPLOAD_BUSY_MS);

    /* 413 and 400 "bad_path": never the same request again. */
    hub->force_status = 413;
    REQUIRE(rig_record(r, "26-04/26-04-28/06-00-00_garage_001.mp4", 300000, MP4_GOOD, 3) == 0);
    dev_run(&d, 100);
    CHECK(rig_clip(r, "blink/26-04/26-04-28/06-00-00_garage_001.mp4", &c));
    CHECK_EQ(c.state, BC_CLIP_QUARANTINED);
    CHECK_EQ(c.why, BC_WHY_HUB_REFUSED);
    hub->force_status = 400;
    hub->force_error = "bad_path";
    REQUIRE(rig_record(r, "26-04/26-04-28/07-00-00_garage_001.mp4", 300000, MP4_GOOD, 4) == 0);
    dev_run(&d, 100);
    CHECK_EQ(rig_state(r, "blink/26-04/26-04-28/07-00-00_garage_001.mp4"), BC_CLIP_QUARANTINED);
    CHECK_EQ(d.outcomes[BC_UP_REFUSED], 2);
    CHECK_EQ(d.puts, 6);                     /* one PUT each, no retry */

    /* Any other 400 is a malformed request (a device-side fault), not a verdict on
     * the clip: it is retried with back-off and delivered once the hub accepts. */
    hub->force_status = 400;
    hub->force_error = "bad_crc";
    REQUIRE(rig_record(r, "26-04/26-04-28/07-30-00_garage_001.mp4", 300000, MP4_GOOD, 5) == 0);
    dev_run(&d, 100);
    CHECK_EQ(d.outcomes[BC_UP_REFUSED], 2);  /* unchanged */
    CHECK_EQ(d.outcomes[BC_UP_FAILED], 1);
    CHECK(hub_holds(&d, "blink/26-04/26-04-28/07-30-00_garage_001.mp4", 300000, 5, MP4_GOOD));
    CHECK_EQ(d.puts, 8);                     /* the refused try and the retry */
    hub->force_error = NULL;

    /* A name the hub cannot file: the query's "rejected" list; no PUT at all. */
    unsigned puts = d.puts;
    REQUIRE(rig_record(r, "26-04/26-04-28/garage.mp4", 300000, MP4_GOOD, 4) == 0);
    dev_run(&d, 60);
    CHECK(rig_clip(r, "blink/26-04/26-04-28/garage.mp4", &c));
    CHECK_EQ(c.state, BC_CLIP_QUARANTINED);
    CHECK_EQ(c.why, BC_WHY_HUB_REFUSED);
    CHECK_EQ(d.puts, puts);

    /* A rejected clip does not hold the cursor back: the day can still complete. */
    CHECK(bc_upload_queue_empty(&r->tab));
    CHECK(rig_device_clean(r));
    hubsim_free(hub);
    free(hub);
    rig_free(r);
}

static void rewrite_once(dev_t *d, const bc_upload_job_t *job, uint64_t off)
{
    if (d->hook_count == 0 && off >= 3 * CHUNK) {
        uint8_t sec[512];
        d->hook_count++;
        /* The host rewrites a sector of the clip, identical bytes: still a write into it. */
        memcpy(sec, d->r->disk->cache + (size_t)(job->ext[0].lba + 1) * 512, 512);
        (void)simdisk_host_write(d->r->disk, job->ext[0].lba + 1, 1, sec);
    }
}

static void e2e_host_writes_into_a_clip_being_sent(void)
{
    rig_t *r = e2e_rig();
    hubsim_t *hub = (hubsim_t *)calloc(1, sizeof(hubsim_t));
    dev_t d;
    REQUIRE(r != NULL && hub != NULL);
    hubsim_init(hub);
    dev_init(&d, r, hub);
    REQUIRE(rig_record(r, "26-04/26-04-28/04-38-40_garage_001.mp4", 400000, MP4_GOOD, 1) == 0);
    d.before_chunk = rewrite_once;
    dev_run(&d, 60);
    CHECK_EQ(d.hook_count, 1);
    CHECK_EQ(d.outcomes[BC_UP_SOURCE_CHANGED], 1);
    CHECK(hub_holds(&d, "blink/26-04/26-04-28/04-38-40_garage_001.mp4", 400000, 1, MP4_GOOD));
    CHECK_EQ(d.puts, 1);                     /* the torn read was never sent */
    CHECK_EQ(hub->body_bytes, 400000);
    hubsim_free(hub);
    free(hub);
    rig_free(r);
}

static void e2e_restart_sends_nothing_twice(void)
{
    rig_t *r = e2e_rig();
    hubsim_t *hub = (hubsim_t *)calloc(1, sizeof(hubsim_t));
    dev_t d;
    char rel[64];
    REQUIRE(r != NULL && hub != NULL);
    hubsim_init(hub);
    dev_init(&d, r, hub);
    for (unsigned day = 25; day <= 28; day++) {
        snprintf(rel, sizeof(rel), "26-04/26-04-%02u/12-00-00_cam_001.mp4", day);
        REQUIRE(rig_record(r, rel, 150000, MP4_GOOD, day) == 0);
    }
    dev_run(&d, 60);
    CHECK_EQ(hub->filed, 4);
    /* The cursor moves at the next scan after the uploads, the 5-minute one here. */
    dev_run(&d, 300);
    uint64_t bytes = hub->body_bytes;

    /* Power cut. The cursor record survives in NVS; the table does not. */
    bc_cursor_rec_t rec;
    uint8_t blob[BC_CURSOR_BLOB_SIZE];
    CHECK(bc_cursor_from_table(&r->tab, &rec));
    CHECK_EQ(rec.cursor_day, 260427);
    CHECK_EQ(bc_cursor_encode(&rec, blob, sizeof(blob)), BC_CURSOR_BLOB_SIZE);
    bc_cliptab_init(&r->tab, r->clips, RIG_CLIPS, r->sealed, RIG_SEALED, NULL);
    CHECK(bc_cursor_decode(blob, sizeof(blob), &rec));
    bc_cursor_apply(&r->tab, &rec);
    dev_init(&d, r, hub);
    unsigned queries0 = hub->queries;
    dev_run(&d, 60);
    CHECK_EQ(hub->filed, 4);
    CHECK_EQ(hub->body_bytes, bytes);        /* nothing sent again */
    CHECK_EQ(d.puts, 0);
    CHECK(hub->queries > queries0);          /* the last two days were checked with the hub */
    bc_clip_counts_t counts;
    bc_cliptab_counts(&r->tab, &counts);
    CHECK_EQ(counts.done, 2);                /* ... and only those: the cursor kept the rest out */
    CHECK_EQ(counts.pending + counts.ready + counts.queued, 0);
    hubsim_free(hub);
    free(hub);
    rig_free(r);
}

/* ---- blink_backup/ ----------------------------------------------------------------------- */

/* The hub's system.card.archive_backup_folder changes; config_changed brings it to the device,
 * which applies it before its next scan. */
static void set_backup_switch(dev_t *d, bool on)
{
    d->hub->archive_backup = on;
    d->backup_want = on;
}

static bool begins_with(const char *s, const char *prefix)
{
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

static void e2e_backup_off_never_sent(void)
{
    rig_t *r = e2e_rig();
    hubsim_t *hub = (hubsim_t *)calloc(1, sizeof(hubsim_t));
    dev_t d;
    REQUIRE(r != NULL && hub != NULL);
    hubsim_init(hub);
    dev_init(&d, r, hub);
    REQUIRE(rig_record(r, "26-04/26-04-28/04-38-40_garage_001.mp4", 300000, MP4_GOOD, 1) == 0);
    REQUIRE(rig_backup(r, "26-04/26-04-27/10-00-00_garage_001.mp4", 300000, MP4_GOOD, 2) == 0);
    REQUIRE(rig_backup(r, "26-04/27-11-00-00_FrontDoor_123456.mp4", 200000, MP4_GOOD, 3) == 0);

    /* Both at their default: off. Nothing changes from before: blink/ alone is archived. */
    dev_run(&d, 120);
    CHECK(hub_holds(&d, "blink/26-04/26-04-28/04-38-40_garage_001.mp4", 300000, 1, MP4_GOOD));
    CHECK_EQ(hub->n, 1);                     /* no ledger row, not even a refused one */
    CHECK_EQ(d.puts, 1);
    CHECK_EQ(hub->body_bytes, 300000);
    CHECK_EQ(rig_state(r, "blink_backup/26-04/26-04-27/10-00-00_garage_001.mp4"), BC_CLIP_FREE);
    CHECK_EQ(r->res.backup_clips, 0);
    CHECK(rig_device_clean(r));
    hubsim_free(hub);
    free(hub);
    rig_free(r);
}

static void e2e_backup_uploaded_with_its_paths(void)
{
    rig_t *r = e2e_rig();
    hubsim_t *hub = (hubsim_t *)calloc(1, sizeof(hubsim_t));
    dev_t d;
    REQUIRE(r != NULL && hub != NULL);
    hubsim_init(hub);
    dev_init(&d, r, hub);
    set_backup_switch(&d, true);

    static const clipdef_t backup[] = {
        { "26-04/26-04-27/10-00-00_garage_001.mp4", 300000, 11 },
        { "26-04/27-11-00-00_FrontDoor_123456.mp4", 420000, 12 },
        { "26-04/26-04-27/06-00-00_G\xC3\xA4rten Haus #2_001.mp4", 650000, 13 },   /* percent-encoded */
    };
    uint64_t total = 0;
    for (size_t i = 0; i < 3; i++) {
        REQUIRE(rig_backup(r, backup[i].rel, backup[i].size, MP4_GOOD, backup[i].seed) == 0);
    }
    REQUIRE(rig_record(r, "26-04/26-04-28/04-38-40_garage_001.mp4", 300000, MP4_GOOD, 1) == 0);
    dev_run(&d, 120);

    for (size_t i = 0; i < 3; i++) {
        char p[160];
        snprintf(p, sizeof(p), "blink_backup/%s", backup[i].rel);
        CHECK(hub_holds(&d, p, backup[i].size, backup[i].seed, MP4_GOOD));
        CHECK_EQ(rig_state(r, p), BC_CLIP_DONE);
        total += backup[i].size;
    }
    CHECK(hub_holds(&d, "blink/26-04/26-04-28/04-38-40_garage_001.mp4", 300000, 1, MP4_GOOD));
    /* Every ledger row is under one of the hub's two roots, spelled exactly. */
    for (unsigned i = 0; i < hub->n; i++) {
        CHECK(begins_with(hub->clips[i].path, "blink_backup/") || begins_with(hub->clips[i].path, "blink/"));
    }
    CHECK_EQ(hub->n, 4);
    CHECK_EQ(hub->filed, 4);
    CHECK_EQ(d.puts, 4);
    CHECK_EQ(hub->body_bytes, total + 300000);
    CHECK(begins_with(d.last_put_path, "blink_backup/"));   /* blink/'s clip is the newest: sent first */
    CHECK(bc_upload_queue_empty(&r->tab));
    CHECK(rig_device_clean(r));
    hubsim_free(hub);
    free(hub);
    rig_free(r);
}

static void e2e_backup_before_the_cursor(void)
{
    rig_t *r = e2e_rig();
    hubsim_t *hub = (hubsim_t *)calloc(1, sizeof(hubsim_t));
    dev_t d;
    char rel[64], path[96];
    REQUIRE(r != NULL && hub != NULL);
    hubsim_init(hub);
    dev_init(&d, r, hub);
    for (unsigned day = 25; day <= 28; day++) {
        snprintf(rel, sizeof(rel), "26-04/26-04-%02u/12-00-00_cam_001.mp4", day);
        REQUIRE(rig_record(r, rel, 150000, MP4_GOOD, day) == 0);
    }
    dev_run(&d, 60);
    dev_run(&d, 300);                        /* the 5-minute scan moves the cursor */
    CHECK_EQ(r->res.cursor_day, 260427);
    CHECK_EQ(hub->filed, 4);

    /* The trial's daily backup: clips of 22-26 April, every one before the cursor of blink/. */
    set_backup_switch(&d, true);
    for (unsigned day = 22; day <= 26; day++) {
        snprintf(rel, sizeof(rel), "26-04/26-04-%02u/07-30-00_cam_001.mp4", day);
        REQUIRE(rig_backup(r, rel, 160000, MP4_GOOD, 200 + day) == 0);
    }
    unsigned puts0 = d.puts;
    dev_run(&d, 120);
    for (unsigned day = 22; day <= 26; day++) {
        snprintf(path, sizeof(path), "blink_backup/26-04/26-04-%02u/07-30-00_cam_001.mp4", day);
        CHECK(hub_holds(&d, path, 160000, 200 + day, MP4_GOOD));
    }
    CHECK_EQ(hub->filed, 9);
    CHECK_EQ(d.puts - puts0, 5);
    CHECK_EQ(r->res.cursor_day, 260427);
    CHECK(rig_device_clean(r));
    hubsim_free(hub);
    free(hub);
    rig_free(r);
}

static void e2e_same_clip_in_both_roots_once(void)
{
    rig_t *r = e2e_rig();
    hubsim_t *hub = (hubsim_t *)calloc(1, sizeof(hubsim_t));
    dev_t d;
    const char *live = "blink/26-04/26-04-28/04-38-40_garage_001.mp4";
    const char *copy = "blink_backup/26-04/26-04-28/04-38-40_garage_001.mp4";
    REQUIRE(r != NULL && hub != NULL);
    hubsim_init(hub);
    dev_init(&d, r, hub);
    set_backup_switch(&d, true);

    /* The usual order: the clip is recorded and archived; the backup brings the same bytes a day
     * later. The hub files it once; the second PUT is answered 200 "held" (duplicate) and the
     * device counts it done. */
    REQUIRE(rig_record(r, "26-04/26-04-28/04-38-40_garage_001.mp4", 300000, MP4_GOOD, 7) == 0);
    dev_run(&d, 60);
    CHECK(hub_holds(&d, live, 300000, 7, MP4_GOOD));
    CHECK_EQ(hub->filed, 1);
    REQUIRE(rig_backup(r, "26-04/26-04-28/04-38-40_garage_001.mp4", 300000, MP4_GOOD, 7) == 0);
    dev_run(&d, 60);
    CHECK_EQ(hub->filed, 1);                 /* filed once ... */
    CHECK_EQ(hub->duplicates, 1);            /* ... the other path is recorded as a copy */
    const hubsim_clip_t *hc = hubsim_find(hub, d.volume, copy, 300000);
    CHECK(hc != NULL && hc->state == HS_COMPLETE && hc->duplicate_of != 0);
    CHECK_EQ(d.outcomes[BC_UP_STORED], 1);
    CHECK_EQ(d.outcomes[BC_UP_ALREADY_HELD], 1);
    CHECK_EQ(rig_state(r, copy), BC_CLIP_DONE);
    CHECK_EQ(d.puts, 2);
    unsigned puts = d.puts;
    dev_run(&d, 400);
    CHECK_EQ(d.puts, puts);                  /* done: never sent again */

    /* Both copies on the card at once (after an outage, say): the same, whichever goes first. */
    REQUIRE(rig_record(r, "26-04/26-04-28/05-00-00_garage_001.mp4", 280000, MP4_GOOD, 8) == 0);
    REQUIRE(rig_backup(r, "26-04/26-04-28/05-00-00_garage_001.mp4", 280000, MP4_GOOD, 8) == 0);
    dev_run(&d, 60);
    CHECK_EQ(hub->filed, 2);
    CHECK_EQ(hub->duplicates, 2);
    CHECK(hub_holds(&d, "blink/26-04/26-04-28/05-00-00_garage_001.mp4", 280000, 8, MP4_GOOD));
    CHECK(hub_holds(&d, "blink_backup/26-04/26-04-28/05-00-00_garage_001.mp4", 280000, 8, MP4_GOOD));
    CHECK_EQ(d.outcomes[BC_UP_STORED], 2);
    CHECK_EQ(d.outcomes[BC_UP_ALREADY_HELD], 2);
    CHECK_EQ(d.puts, 4);
    CHECK(bc_upload_queue_empty(&r->tab));
    /* The hub recognises the copy by its bytes, so the second PUT does carry them. */
    CHECK_EQ(hub->body_bytes, 2u * 300000u + 2u * 280000u);
    CHECK(rig_device_clean(r));
    hubsim_free(hub);
    free(hub);
    rig_free(r);
}

static void e2e_backup_switch_toggled_at_run_time(void)
{
    rig_t *r = e2e_rig();
    hubsim_t *hub = (hubsim_t *)calloc(1, sizeof(hubsim_t));
    dev_t d;
    const char *b1 = "blink_backup/26-04/26-04-27/10-00-00_garage_001.mp4";
    const char *b2 = "blink_backup/26-04/26-04-27/11-00-00_garage_001.mp4";
    const char *b3 = "blink_backup/26-04/26-04-27/12-00-00_garage_001.mp4";
    bc_clip_t c;
    REQUIRE(r != NULL && hub != NULL);
    hubsim_init(hub);
    dev_init(&d, r, hub);
    REQUIRE(rig_record(r, "26-04/26-04-28/04-38-40_garage_001.mp4", 300000, MP4_GOOD, 1) == 0);
    REQUIRE(rig_backup(r, "26-04/26-04-27/10-00-00_garage_001.mp4", 300000, MP4_GOOD, 2) == 0);
    dev_run(&d, 60);
    CHECK_EQ(hub->filed, 1);
    CHECK(hubsim_find(hub, d.volume, b1, 300000) == NULL);

    /* Switched on at the hub; config_changed; no restart. */
    set_backup_switch(&d, true);
    dev_run(&d, 60);
    CHECK(hub_holds(&d, b1, 300000, 2, MP4_GOOD));
    CHECK_EQ(hub->filed, 2);

    /* Off again: the entries go at once and nothing more is sent from there. */
    set_backup_switch(&d, false);
    dev_tick(&d);
    CHECK_EQ(rig_state(r, b1), BC_CLIP_FREE);
    REQUIRE(rig_backup(r, "26-04/26-04-27/11-00-00_garage_001.mp4", 300000, MP4_GOOD, 3) == 0);
    unsigned puts = d.puts;
    dev_run(&d, 120);
    CHECK_EQ(d.puts, puts);
    CHECK(hubsim_find(hub, d.volume, b2, 300000) == NULL);
    CHECK_EQ(rig_state(r, b2), BC_CLIP_FREE);

    /* On once more: the new clip is sent; the one already archived is only asked about. */
    set_backup_switch(&d, true);
    dev_run(&d, 60);
    CHECK(hub_holds(&d, b2, 300000, 3, MP4_GOOD));
    CHECK_EQ(d.puts, puts + 1);
    CHECK_EQ(rig_state(r, b1), BC_CLIP_DONE);

    /* The hub is switched off before the device hears of it: the hub's query answer refuses the
     * clip ("backup_folder_off") and nothing is sent. When the device follows, the entry goes;
     * switched on again later, the clip starts afresh and is archived. */
    hub->archive_backup = false;
    REQUIRE(rig_backup(r, "26-04/26-04-27/12-00-00_garage_001.mp4", 300000, MP4_GOOD, 4) == 0);
    puts = d.puts;
    dev_run(&d, 60);
    CHECK(rig_clip(r, b3, &c));
    CHECK_EQ(c.state, BC_CLIP_QUARANTINED);
    CHECK_EQ(c.why, BC_WHY_HUB_REFUSED);
    CHECK_EQ(d.puts, puts);
    set_backup_switch(&d, false);
    dev_run(&d, 5);
    CHECK_EQ(rig_state(r, b3), BC_CLIP_FREE);
    set_backup_switch(&d, true);
    dev_run(&d, 60);
    CHECK(hub_holds(&d, b3, 300000, 4, MP4_GOOD));
    CHECK_EQ(d.puts, puts + 1);
    CHECK_EQ(hub->filed, 4);
    CHECK(rig_device_clean(r));
    hubsim_free(hub);
    free(hub);
    rig_free(r);
}

/* What the firmware before blink_backup/ stored in NVS: the version 1 cursor record, by hand. */
static void v1_cursor_blob(const bc_cursor_rec_t *rec, uint8_t blob[BC_CURSOR_BLOB_SIZE])
{
    const uint32_t f[6] = { rec->serial, rec->part_start, rec->part_sectors, rec->sectors_per_cluster,
                            rec->cluster_count, rec->cursor_day };
    memset(blob, 0, BC_CURSOR_BLOB_SIZE);
    memcpy(blob, "BCCU\x01\x00", 6);
    blob[6] = rec->fs_type;
    for (unsigned i = 0; i < 6; i++) {
        for (unsigned b = 0; b < 4; b++) {
            blob[8 + 4 * i + b] = (uint8_t)(f[i] >> (8 * b));
        }
    }
    uint32_t crc = bc_crc32_update(0, blob, 32);
    for (unsigned b = 0; b < 4; b++) {
        blob[32 + b] = (uint8_t)(crc >> (8 * b));
    }
}

static void e2e_old_cursor_record_after_upgrade(void)
{
    rig_t *r = e2e_rig();
    hubsim_t *hub = (hubsim_t *)calloc(1, sizeof(hubsim_t));
    dev_t d;
    char rel[64], path[96];
    REQUIRE(r != NULL && hub != NULL);
    hubsim_init(hub);
    dev_init(&d, r, hub);

    /* The old firmware archives blink/ and stores its cursor. */
    for (unsigned day = 22; day <= 28; day++) {
        snprintf(rel, sizeof(rel), "26-04/26-04-%02u/12-00-00_cam_001.mp4", day);
        REQUIRE(rig_record(r, rel, 150000, MP4_GOOD, day) == 0);
    }
    dev_run(&d, 60);
    dev_run(&d, 300);
    CHECK_EQ(hub->filed, 7);
    bc_cursor_rec_t rec;
    CHECK(bc_cursor_from_table(&r->tab, &rec));
    CHECK_EQ(rec.cursor_day, 260427);
    uint8_t blob[BC_CURSOR_BLOB_SIZE];
    v1_cursor_blob(&rec, blob);
    uint64_t bytes = hub->body_bytes;

    /* Meanwhile the module writes a backup of 20-24 April (all before that cursor). */
    for (unsigned day = 20; day <= 24; day++) {
        snprintf(rel, sizeof(rel), "26-04/26-04-%02u/08-00-00_cam_001.mp4", day);
        REQUIRE(rig_backup(r, rel, 170000, MP4_GOOD, 300 + day) == 0);
    }

    /* The new firmware boots: the old record from NVS, archiving on from the configuration. */
    bc_cursor_rec_t back;
    REQUIRE(bc_cursor_decode(blob, sizeof(blob), &back));
    bc_cliptab_init(&r->tab, r->clips, RIG_CLIPS, r->sealed, RIG_SEALED, NULL);
    bc_cursor_apply(&r->tab, &back);
    dev_init(&d, r, hub);
    set_backup_switch(&d, true);
    dev_run(&d, 120);
    for (unsigned day = 20; day <= 24; day++) {
        snprintf(path, sizeof(path), "blink_backup/26-04/26-04-%02u/08-00-00_cam_001.mp4", day);
        CHECK(hub_holds(&d, path, 170000, 300 + day, MP4_GOOD));
    }
    CHECK_EQ(hub->filed, 7 + 5);
    CHECK_EQ(d.puts, 5);                     /* blink/ sends nothing twice ... */
    CHECK_EQ(hub->body_bytes, bytes + 5u * 170000u);
    CHECK_EQ(r->res.cursor_day, 260427);     /* ... and keeps its cursor */
    CHECK(rig_device_clean(r));
    hubsim_free(hub);
    free(hub);
    rig_free(r);
}

void suite_e2e(void)
{
    RUN(e2e_every_clip_archived_once);
    RUN(e2e_after_an_outage_newest_first);
    RUN(e2e_interrupted_uploads_resume);
    RUN(e2e_resume_loop_is_bounded);
    RUN(e2e_damaged_and_unplayable);
    RUN(e2e_hub_busy_full_and_refusing);
    RUN(e2e_host_writes_into_a_clip_being_sent);
    RUN(e2e_restart_sends_nothing_twice);
    RUN(e2e_backup_off_never_sent);
    RUN(e2e_backup_uploaded_with_its_paths);
    RUN(e2e_backup_before_the_cursor);
    RUN(e2e_same_clip_in_both_roots_once);
    RUN(e2e_backup_switch_toggled_at_run_time);
    RUN(e2e_old_cursor_record_after_upgrade);
}
