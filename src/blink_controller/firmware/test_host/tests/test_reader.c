/*
 * PC tests: reading a validated clip for upload.
 * SPDX-License-Identifier: MIT
 */
#include <stdlib.h>
#include <string.h>

#include "bctest.h"
#include "rig.h"

#define SECT_64M 131072u

/* Scan twice, tell the table the hub lacks everything, and take the newest job. */
static bool ready_job(rig_t *r, bc_upload_job_t *job)
{
    bc_query_item_t q[BC_QUERY_BATCH_MAX];
    bc_hub_reply_t rep[BC_QUERY_BATCH_MAX];
    unsigned n;

    if (rig_scan(r, 100) != BC_OK || rig_scan(r, 10000) != BC_OK) {
        return false;
    }
    n = bc_upload_query_batch(&r->tab, q, BC_QUERY_BATCH_MAX);
    for (unsigned i = 0; i < n; i++) {
        rep[i].path = q[i].path;
        rep[i].answer = BC_HUB_MISSING;
        rep[i].offset = 0;
    }
    (void)bc_upload_query_apply(&r->tab, q, n, rep, n);
    return bc_upload_next(&r->tab, r->now, job);
}

static void reader_reads_the_file(void)
{
    sm2_format_t f;
    rig_format_default(&f);
    rig_t *r = rig_new(SECT_64M, &f);
    bc_upload_job_t job;
    bc_clip_reader_t rd;
    uint8_t *want = mp4gen_make(1234567, 11, MP4_GOOD);
    uint8_t buf[8192];
    uint32_t crc = 0;
    REQUIRE(r != NULL && want != NULL);
    REQUIRE(rig_record(r, "26-04/26-04-28/04-38-40_garage_001.mp4", 1234567, MP4_GOOD, 11) == 0);
    REQUIRE(ready_job(r, &job));

    CHECK_EQ(bc_clip_reader_open(&rd, bc_fatvol_fs(&r->readvol), &r->journal, &job), BC_OK);
    CHECK_EQ(bc_clip_reader_crc32(&rd, buf, sizeof(buf), &crc), BC_OK);
    CHECK_EQ(crc, bc_crc32_update(0, want, 1234567));

    /* The PUT body from an offset, in 8 KiB chunks, is the file's bytes. */
    uint64_t off = 777777;
    bool same = true;
    while (off < job.size) {
        uint32_t len = job.size - off < sizeof(buf) ? (uint32_t)(job.size - off) : (uint32_t)sizeof(buf);
        CHECK_EQ(bc_clip_reader_read(&rd, off, buf, len), BC_OK);
        same = same && memcmp(buf, want + off, len) == 0;
        off += len;
    }
    CHECK(same);
    CHECK_EQ(bc_clip_reader_check(&rd), BC_OK);
    CHECK_EQ(bc_clip_reader_read(&rd, job.size - 10, buf, 11), BC_ERR_ARG);   /* past the end */
    bc_clip_reader_close(&rd);
    CHECK_EQ(bc_clip_reader_read(&rd, 0, buf, 1), BC_ERR_STATE);
    CHECK(rig_device_clean(r));
    free(want);
    rig_free(r);
}

static void reader_notices_changes(void)
{
    sm2_format_t f;
    rig_format_default(&f);
    rig_t *r = rig_new(SECT_64M, &f);
    bc_upload_job_t job;
    bc_clip_reader_t rd;
    uint8_t buf[4096];
    const char *path = "blink/26-04/26-04-28/04-38-40_garage_001.mp4";
    REQUIRE(r != NULL);
    REQUIRE(rig_record(r, "26-04/26-04-28/04-38-40_garage_001.mp4", 300000, MP4_GOOD, 1) == 0);
    REQUIRE(ready_job(r, &job));

    /* The host writes into the file during the upload: the read in flight is void. */
    CHECK_EQ(bc_clip_reader_open(&rd, bc_fatvol_fs(&r->readvol), &r->journal, &job), BC_OK);
    CHECK_EQ(bc_clip_reader_read(&rd, 0, buf, sizeof(buf)), BC_OK);
    REQUIRE(simdisk_host_write(r->disk, job.ext[0].lba + 3, 1, buf) == 0);
    CHECK_EQ(bc_clip_reader_read(&rd, 4096, buf, sizeof(buf)), BC_ERR_ABORTED);
    CHECK_EQ(bc_clip_reader_check(&rd), BC_ERR_ABORTED);
    bc_clip_reader_close(&rd);
    bc_upload_finish(&r->tab, &job, bc_upload_outcome_from_reader(BC_ERR_ABORTED), BC_UPLOAD_OFFSET_UNKNOWN, r->now);
    CHECK_EQ(rig_state(r, path), BC_CLIP_PENDING);
    /* ... and opening it again is refused for the same reason. */
    CHECK_EQ(bc_clip_reader_open(&rd, bc_fatvol_fs(&r->readvol), &r->journal, &job), BC_ERR_ABORTED);

    /* Replaced by a file of another size: not the file that was validated. */
    REQUIRE(ready_job(r, &job));
    uint8_t *other = mp4gen_make(310000, 2, MP4_GOOD);
    REQUIRE(sm2_write(&r->sm2, path, other, 310000) == 0);
    free(other);
    CHECK_EQ(bc_clip_reader_open(&rd, bc_fatvol_fs(&r->readvol), NULL, &job), BC_ERR_STATE);

    /* Deleted. */
    REQUIRE(sm2_unlink(&r->sm2, path) == 0);
    CHECK_EQ(bc_clip_reader_open(&rd, bc_fatvol_fs(&r->readvol), NULL, &job), BC_ERR_NOT_FOUND);
    CHECK_EQ(bc_upload_outcome_from_reader(BC_ERR_NOT_FOUND), BC_UP_SOURCE_CHANGED);
    CHECK(rig_device_clean(r));
    rig_free(r);
}

/*
 * A clip whose clusters are interleaved with another file's: written chunk by chunk with an
 * append to a filler file after each chunk, then renamed into the dated folder.
 */
static int record_fragmented(rig_t *r, const char *rel, uint32_t size, uint32_t chunk, uint32_t seed)
{
    uint8_t *data = mp4gen_make(size, seed, MP4_GOOD);
    uint8_t *fill = (uint8_t *)calloc(1, chunk);
    char tmp[48];
    int rc;
    if (data == NULL || fill == NULL) {
        free(data);
        free(fill);
        return -1;
    }
    rc = sm2_record_begin(&r->sm2, data, chunk, tmp, sizeof(tmp));
    for (uint32_t off = chunk; rc == 0 && off < size; off += chunk) {
        uint32_t n = size - off < chunk ? size - off : chunk;
        rc = sm2_append(&r->sm2, "blink_backup/filler.bin", fill, chunk);
        if (rc == 0) {
            rc = sm2_append(&r->sm2, tmp, data + off, n);
        }
    }
    if (rc == 0) {
        rc = sm2_record_finish(&r->sm2, tmp, rel);
    }
    free(data);
    free(fill);
    return rc;
}

static void reader_fragmented_files(void)
{
    static const struct { sm2_fs_t fs; uint32_t au; uint32_t size; uint32_t chunk; bool bounding; unsigned runs; } k[] = {
        { SM2_FS_EXFAT, 32768, 98304, 32768, false, 3 },   /* three runs: tracked exactly */
        { SM2_FS_EXFAT, 32768, 400000, 32768, true, 1 },   /* 13 runs: one bounding range */
        { SM2_FS_FAT32, 512, 1536, 512, false, 3 },
        { SM2_FS_FAT32, 512, 100000, 512, true, 1 },
    };
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        sm2_format_t f;
        bc_upload_job_t job;
        bc_clip_reader_t rd;
        bc_clip_t c;
        uint8_t buf[4096];
        uint32_t crc = 0;
        const char *path = "blink/26-04/26-04-28/04-38-40_garage_001.mp4";
        rig_format_default(&f);
        f.fs = k[i].fs;
        f.au_bytes = k[i].au;
        rig_t *r = rig_new(SECT_64M, &f);
        REQUIRE(r != NULL);
        /* Small sizes need a smaller minimum for this test. */
        r->scan.cfg.ready.min_size = 1024;
        REQUIRE(record_fragmented(r, "26-04/26-04-28/04-38-40_garage_001.mp4", k[i].size, k[i].chunk,
                                  (uint32_t)i) == 0);
        REQUIRE(ready_job(r, &job));
        CHECK(rig_clip(r, path, &c));
        CHECK_EQ(job.ext_bounding, k[i].bounding);
        CHECK_EQ(job.n_ext, k[i].runs);
        CHECK_EQ(bc_clip_reader_open(&rd, bc_fatvol_fs(&r->readvol), &r->journal, &job), BC_OK);
        CHECK_EQ(bc_clip_reader_crc32(&rd, buf, sizeof(buf), &crc), BC_OK);
        CHECK_EQ(crc, rig_expected_crc(k[i].size, (uint32_t)i, MP4_GOOD));

        /* A write into the filler file, between the clip's runs: exact runs see no write into
         * the clip; a bounding range must assume the worst. */
        bc_extent_t fx[64];
        unsigned fn = 0;
        REQUIRE(sm2_extents(&r->sm2, "blink_backup/filler.bin", fx, 64, &fn) == 0 || fn > 0);
        uint8_t sec[512];
        memset(sec, 0, sizeof(sec));
        REQUIRE(simdisk_host_write(r->disk, fx[0].lba, 1, sec) == 0);
        CHECK_EQ(bc_clip_reader_check(&rd), k[i].bounding ? BC_ERR_ABORTED : BC_OK);
        bc_clip_reader_close(&rd);
        CHECK(rig_device_clean(r));
        rig_free(r);
    }
}

void suite_reader(void)
{
    RUN(reader_reads_the_file);
    RUN(reader_notices_changes);
    RUN(reader_fragmented_files);
}
