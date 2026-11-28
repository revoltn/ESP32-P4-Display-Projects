/*
 * PC tests: the clip scan against a simulated card that a simulated Sync Module writes to.
 * SPDX-License-Identifier: MIT
 *
 * Every scenario goes through the real FatFs (exFAT or FAT32) on both sides: the SM2 stand-in
 * writes with a read-write volume, the device reads with blink_core's read-only driver. Host
 * writes pass the write gate into the journal, so readiness rule 4 is exercised as on the device.
 * Torn states are made with the simulated card's write cache: the host "has written" sectors that
 * have not reached the card yet.
 */
#include <stdlib.h>
#include <string.h>

#include "bctest.h"
#include "ff_port_host.h"
#include "rig.h"

#define SECT_64M 131072u

static const char *P1 = "blink/26-04/26-04-28/04-38-40_garage_001.mp4";

static rig_t *std_rig(void)
{
    sm2_format_t f;
    rig_format_default(&f);
    return rig_new(SECT_64M, &f);
}

/* ---- cards that are not (yet) the Sync Module's -------------------------------------- */

static void scan_blank_card(void)
{
    rig_t *r = rig_new(SECT_64M, NULL);
    REQUIRE(r != NULL);
    CHECK_EQ(rig_scan(r, 0), BC_ERR_NO_FS);
    CHECK_EQ(bc_scan_end_kind(&r->res), BC_SCAN_END_UNSUPPORTED);   /* "waiting for Blink to format" */
    CHECK_EQ(r->res.vol.scheme, BC_PT_NONE);
    CHECK(rig_device_clean(r));
    CHECK_EQ(r->disk->card_write_cmds, 0);
    rig_free(r);
}

static void scan_foreign_cards(void)
{
    /* exFAT and FAT32 volumes without blink/: mounted fine, but not an SM2 drive. */
    for (int fs = 0; fs < 2; fs++) {
        sm2_format_t f;
        rig_format_default(&f);
        f.skeleton = false;
        if (fs == 1) {
            f.fs = SM2_FS_FAT32;
            f.au_bytes = 512;
        }
        rig_t *r = rig_new(SECT_64M, &f);
        REQUIRE(r != NULL);
        CHECK_EQ(sm2_mkdir(&r->sm2, "DCIM/100MEDIA"), 0);
        uint8_t junk[4096];
        memset(junk, 0xA5, sizeof(junk));
        CHECK_EQ(sm2_write(&r->sm2, "DCIM/100MEDIA/IMG_0001.JPG", junk, sizeof(junk)), 0);
        CHECK_EQ(rig_scan(r, 100), BC_ERR_NOT_FOUND);
        CHECK_EQ(bc_scan_end_kind(&r->res), BC_SCAN_END_UNSUPPORTED);
        CHECK_EQ(r->res.vol.vbr.fs_type, fs == 0 ? BC_FS_EXFAT : BC_FS_FAT32);
        CHECK(rig_device_clean(r));
        rig_free(r);
    }

    /* A GPT disk (protective MBR): not something the SM2 writes. */
    rig_t *r = rig_new(SECT_64M, NULL);
    REQUIRE(r != NULL);
    uint8_t mbr[512];
    memset(mbr, 0, sizeof(mbr));
    mbr[446 + 4] = 0xEE;
    mbr[446 + 8] = 1;
    mbr[446 + 12] = 0xFF;
    mbr[446 + 13] = 0xFF;
    mbr[510] = 0x55;
    mbr[511] = 0xAA;
    simdisk_poke(r->disk, 0, 1, mbr);
    CHECK_EQ(rig_scan(r, 0), BC_ERR_NO_FS);
    CHECK_EQ(r->res.vol.scheme, BC_PT_GPT);

    /* An MBR whose partition holds no filesystem. */
    mbr[446 + 4] = 0x07;
    mbr[446 + 8] = 32;
    simdisk_poke(r->disk, 0, 1, mbr);
    CHECK_EQ(rig_scan(r, 0), BC_ERR_NO_FS);
    CHECK_EQ(r->res.vol.scheme, BC_PT_MBR);
    rig_free(r);
}

static void scan_skeleton_only(void)
{
    rig_t *r = std_rig();
    REQUIRE(r != NULL);
    CHECK_EQ(rig_scan(r, 100), BC_OK);
    CHECK(r->res.complete);
    CHECK(r->res.volume_changed);                       /* the first volume ever seen */
    CHECK_EQ(r->res.clips, 0);
    CHECK_EQ(r->res.months, 0);
    CHECK_EQ(r->res.skipped_dirs, 1);                   /* blink/.tmp */
    CHECK_EQ(r->res.vol.part_start, 32);
    CHECK_EQ(r->res.vol.vbr.fs_type, BC_FS_EXFAT);
    CHECK_EQ(r->res.vol.vbr.sectors_per_cluster, 64);
    CHECK_EQ(bc_scan_end_kind(&r->res), BC_SCAN_END_OK);
    CHECK(rig_device_clean(r));
    rig_free(r);
}

/* ---- a clip from recording to ready ---------------------------------------------------- */

static void scan_clip_lifecycle(void)
{
    rig_t *r = std_rig();
    bc_clip_t c;
    REQUIRE(r != NULL);
    REQUIRE(rig_record(r, "26-04/26-04-28/04-38-40_garage_001.mp4", 300000, MP4_GOOD, 1) == 0);

    CHECK_EQ(rig_scan(r, 100), BC_OK);
    CHECK_EQ(r->res.clips, 1);
    CHECK(rig_clip(r, P1, &c));
    CHECK_EQ(c.state, BC_CLIP_PENDING);
    CHECK_EQ(c.why, BC_WHY_FIRST_SIGHTING);
    CHECK_EQ(c.size, 300000);
    CHECK_EQ(c.n_ext, 1);                               /* exFAT, contiguous */
    CHECK(c.start_cluster >= 2);
    CHECK_EQ(c.epoch_s, 1777351120);
    CHECK_EQ(r->res.recheck_in_ms, 10000);              /* the second sighting is due in 10 s */
    CHECK(!r->res.cursor_moved || r->res.cursor_day == 260428);

    /* 5 s later: unchanged but too soon. No file is even opened. */
    CHECK_EQ(rig_scan(r, 5000), BC_OK);
    CHECK_EQ(rig_state(r, P1), BC_CLIP_PENDING);
    CHECK(rig_clip(r, P1, &c));
    CHECK_EQ(c.why, BC_WHY_SETTLING);
    CHECK_EQ(r->res.opened, 0);
    CHECK_EQ(r->res.recheck_in_ms, 5000);

    /* 10 s after the first sighting: rules 1-5 hold. */
    CHECK_EQ(rig_scan(r, 5000), BC_OK);
    CHECK(rig_clip(r, P1, &c));
    CHECK_EQ(c.state, BC_CLIP_READY);
    CHECK_EQ(c.mp4, BC_MP4_OK);
    CHECK_EQ(r->res.newly_ready, 1);
    CHECK_EQ(r->res.mp4_checks, 1);
    CHECK_EQ(r->res.counts.ready, 1);
    CHECK_EQ(r->res.recheck_in_ms, 0);

    /* Nothing changes it later. */
    CHECK_EQ(rig_scan(r, 60000), BC_OK);
    CHECK_EQ(rig_state(r, P1), BC_CLIP_READY);
    CHECK_EQ(r->res.newly_ready, 0);
    CHECK(rig_device_clean(r));
    rig_free(r);
}

static void scan_tmp_then_rename(void)
{
    rig_t *r = std_rig();
    uint8_t *data = mp4gen_make(250000, 2, MP4_GOOD);
    char tmp[48];
    REQUIRE(r != NULL && data != NULL);

    /* Recording: the file exists only in blink/.tmp. A file there with a clip's name too. */
    REQUIRE(sm2_record_begin(&r->sm2, data, 250000, tmp, sizeof(tmp)) == 0);
    REQUIRE(sm2_write(&r->sm2, "blink/.tmp/04-38-40_garage_001.mp4", data, 250000) == 0);
    CHECK_EQ(rig_scan(r, 100), BC_OK);
    CHECK_EQ(r->res.clips, 0);
    CHECK_EQ(r->res.skipped_dirs, 1);
    CHECK_EQ(r->res.counts.pending, 0);

    /* Renamed into the dated folder: from here on it is a candidate, seen for the first time. */
    REQUIRE(sm2_record_finish(&r->sm2, tmp, "26-04/26-04-28/04-38-40_garage_001.mp4") == 0);
    CHECK_EQ(rig_scan(r, 20000), BC_OK);
    CHECK_EQ(rig_state(r, P1), BC_CLIP_PENDING);
    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    CHECK_EQ(rig_state(r, P1), BC_CLIP_READY);
    free(data);
    rig_free(r);
}

static void scan_size_still_growing(void)
{
    rig_t *r = std_rig();
    uint8_t *data = mp4gen_make(400000, 3, MP4_GOOD);
    bc_clip_t c;
    REQUIRE(r != NULL && data != NULL);
    REQUIRE(sm2_mkdir(&r->sm2, "blink/26-04/26-04-28") == 0);

    /* Written straight into the dated folder in three pieces (not what the SM2 is reported to
     * do, but what a live read must survive). */
    REQUIRE(sm2_write(&r->sm2, P1, data, 100000) == 0);
    CHECK_EQ(rig_scan(r, 100), BC_OK);
    CHECK_EQ(rig_state(r, P1), BC_CLIP_PENDING);
    REQUIRE(sm2_append(&r->sm2, P1, data + 100000, 150000) == 0);
    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    CHECK(rig_clip(r, P1, &c));
    CHECK_EQ(c.state, BC_CLIP_PENDING);
    CHECK_EQ(c.size, 250000);
    REQUIRE(sm2_append(&r->sm2, P1, data + 250000, 150000) == 0);
    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    CHECK_EQ(rig_state(r, P1), BC_CLIP_PENDING);
    CHECK_EQ(rig_scan(r, 9999), BC_OK);                  /* 9.999 s: not yet */
    CHECK_EQ(rig_state(r, P1), BC_CLIP_PENDING);
    CHECK_EQ(rig_scan(r, 1), BC_OK);
    CHECK_EQ(rig_state(r, P1), BC_CLIP_READY);
    free(data);
    rig_free(r);
}

/* The directory entry and the FAT reached the card, the clip's data did not (yet). */
static void scan_metadata_before_data(void)
{
    rig_t *r = std_rig();
    bc_extent_t ext[8];
    unsigned n = 0;
    bc_clip_t c;
    REQUIRE(r != NULL);

    r->disk->write_through = false;
    REQUIRE(rig_record(r, "26-04/26-04-28/04-38-40_garage_001.mp4", 300000, MP4_GOOD, 4) == 0);
    REQUIRE(sm2_extents(&r->sm2, P1, ext, 8, &n) == 0);
    REQUIRE(n >= 1);
    simdisk_flush_except(r->disk, ext, n);
    CHECK(r->disk->dirty_count > 0);

    /* The device sees the right name and size over clusters that hold nothing yet. */
    CHECK_EQ(rig_scan(r, 100), BC_OK);
    CHECK(rig_clip(r, P1, &c));
    CHECK_EQ(c.size, 300000);
    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    CHECK(rig_clip(r, P1, &c));
    CHECK_EQ(c.state, BC_CLIP_PENDING);                 /* never ready like this */
    CHECK_EQ(c.why, BC_WHY_MP4_INVALID);
    CHECK_EQ(c.mp4, BC_MP4_BAD_TYPE);
    CHECK((c.flags & BC_CLIP_F_STABLE_BAD) != 0);
    CHECK_EQ(r->res.recheck_in_ms, 30000);

    /* All but the last 4 KiB of data arrive: the moov box at the end is still missing. */
    uint32_t data_sectors = (300000 + 511) / 512;
    simdisk_flush_part(r->disk, ext, n, data_sectors - 8);
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    CHECK(rig_clip(r, P1, &c));
    CHECK_EQ(c.state, BC_CLIP_PENDING);
    CHECK_EQ(c.why, BC_WHY_HOST_WROTE);                 /* the journal saw writes into the file */

    /* A LIMIT OF RULE 5, kept visible on purpose: the moov box's header is on the card, only
     * the end of its payload is not. The top-level boxes tile the file, so when the host stays
     * quiet for 10 s with the tail still unwritten, the clip counts as ready. What then guards
     * the upload is rule 4 (the tail's arrival is a write into the file: back to the start,
     * below) and the hub's ffprobe (a 422 makes the device prove and send the file again). */
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    CHECK(rig_clip(r, P1, &c));
    CHECK_EQ(c.state, BC_CLIP_READY);

    /* The rest arrives: the ready clip goes back to the start and is proven again. */
    simdisk_flush_all(r->disk);
    CHECK_EQ(r->disk->dirty_count, 0);
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    CHECK(rig_clip(r, P1, &c));
    CHECK_EQ(c.state, BC_CLIP_PENDING);
    CHECK_EQ(c.why, BC_WHY_FIRST_SIGHTING);
    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    CHECK_EQ(rig_state(r, P1), BC_CLIP_READY);
    CHECK(rig_device_clean(r));
    rig_free(r);
}

static void scan_boxes_do_not_tile(void)
{
    rig_t *r = std_rig();
    bc_clip_t c;
    REQUIRE(r != NULL);
    static const struct { const char *rel; mp4_kind_t kind; bc_mp4_result_t expect; } k[] = {
        { "26-04/26-04-28/01-00-00_a_001.mp4", MP4_TRUNCATED, BC_MP4_OVERRUN },
        { "26-04/26-04-28/02-00-00_a_001.mp4", MP4_TRAILING_BYTES, BC_MP4_TOO_SHORT },
        { "26-04/26-04-28/03-00-00_a_001.mp4", MP4_NO_MOOV, BC_MP4_NO_MOOV },
        { "26-04/26-04-28/04-00-00_a_001.mp4", MP4_ZEROS, BC_MP4_BAD_TYPE },
        { "26-04/26-04-28/05-00-00_a_001.mp4", MP4_FRAGMENTED, BC_MP4_OK },
        { "26-04/26-04-28/06-00-00_a_001.mp4", MP4_LARGESIZE_MDAT, BC_MP4_OK },
    };
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        REQUIRE(rig_record(r, k[i].rel, 200000, k[i].kind, (uint32_t)i) == 0);
    }
    CHECK_EQ(rig_scan(r, 100), BC_OK);
    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        char path[96];
        snprintf(path, sizeof(path), "blink/%s", k[i].rel);
        CHECK(rig_clip(r, path, &c));
        CHECK_EQ(c.mp4, k[i].expect);
        CHECK_EQ(c.state, k[i].expect == BC_MP4_OK ? BC_CLIP_READY : BC_CLIP_PENDING);
    }
    CHECK_EQ(r->res.counts.ready, 2);
    /* Stable and still invalid after 10 minutes: given up (and reported). */
    CHECK_EQ(rig_scan(r, 300000), BC_OK);
    CHECK_EQ(r->res.counts.quarantined, 0);
    CHECK_EQ(rig_scan(r, 300000), BC_OK);
    CHECK_EQ(r->res.counts.quarantined, 4);
    CHECK_EQ(r->res.counts.pending, 0);
    rig_free(r);
}

static void scan_small_files(void)
{
    rig_t *r = std_rig();
    bc_clip_t c;
    REQUIRE(r != NULL);
    REQUIRE(rig_record(r, "26-04/26-04-28/01-00-00_a_001.mp4", 1000, MP4_GOOD, 1) == 0);
    REQUIRE(rig_record(r, "26-04/26-04-28/02-00-00_a_001.mp4", 65535, MP4_GOOD, 2) == 0);
    REQUIRE(rig_record(r, "26-04/26-04-28/03-00-00_a_001.mp4", 65536, MP4_GOOD, 3) == 0);
    REQUIRE(sm2_write(&r->sm2, "blink/26-04/26-04-28/04-00-00_a_001.mp4", "", 0) == 0);   /* empty */
    CHECK_EQ(rig_scan(r, 100), BC_OK);
    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    CHECK_EQ(r->res.counts.small, 3);
    CHECK_EQ(r->res.counts.ready, 1);
    CHECK(rig_clip(r, "blink/26-04/26-04-28/02-00-00_a_001.mp4", &c));
    CHECK_EQ(c.why, BC_WHY_TOO_SMALL);
    rig_free(r);
}

/* ---- layouts and names ----------------------------------------------------------------- */

static void scan_both_layouts(void)
{
    rig_t *r = std_rig();
    bc_clip_t c;
    REQUIRE(r != NULL);
    REQUIRE(rig_record(r, "26-04/26-04-28/04-38-40_garage_001.mp4", 200000, MP4_GOOD, 1) == 0);
    REQUIRE(rig_record(r, "26-04/28-05-00-00_FrontDoor_123456.mp4", 200000, MP4_GOOD, 2) == 0);
    REQUIRE(rig_record(r, "26-04/27-23-59-59_FrontDoor_123456.mp4", 200000, MP4_GOOD, 3) == 0);
    REQUIRE(rig_record(r, "26-03/31-12-00-00_Back_7.mp4", 200000, MP4_GOOD, 4) == 0);
    /* A camera id with letters (the hub accepts it), and a name only the hub can judge. */
    REQUIRE(rig_record(r, "26-04/28-06-00-00_Cam_X1Y2.mp4", 200000, MP4_GOOD, 6) == 0);
    REQUIRE(rig_record(r, "26-04/28-odd.mp4", 200000, MP4_GOOD, 7) == 0);
    /* Not clips: a month-layout name with an impossible day, and a stray file. */
    REQUIRE(rig_record(r, "26-04/31-05-00-00_FrontDoor_123456.mp4", 200000, MP4_GOOD, 5) == 0);
    REQUIRE(sm2_write(&r->sm2, "blink/26-04/notes.txt", "x", 1) == 0);
    REQUIRE(sm2_mkdir(&r->sm2, "blink/26-04/26-05-01") == 0);           /* day folder of another month */
    REQUIRE(sm2_mkdir(&r->sm2, "blink/misc") == 0);

    CHECK_EQ(rig_scan(r, 100), BC_OK);
    CHECK_EQ(r->res.months, 2);
    CHECK_EQ(r->res.clips, 6);
    CHECK(r->res.ignored >= 4);
    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    CHECK_EQ(r->res.counts.ready, 6);
    CHECK(rig_clip(r, "blink/26-04/28-05-00-00_FrontDoor_123456.mp4", &c));
    CHECK_EQ(c.layout, BC_SM2_LAYOUT_MONTH);
    CHECK_EQ(c.day_key, 260428);
    CHECK_EQ(c.epoch_s, bc_utc_to_epoch(2026, 4, 28, 5, 0, 0));
    CHECK(rig_clip(r, "blink/26-03/31-12-00-00_Back_7.mp4", &c));
    CHECK_EQ(c.day_key, 260331);

    /* The queue offers them newest first across both layouts and months. */
    bc_query_item_t q[8];
    CHECK_EQ(bc_upload_query_batch(&r->tab, q, 8), 6);
    CHECK_STR(q[0].path, "blink/26-04/28-06-00-00_Cam_X1Y2.mp4");
    CHECK_STR(q[1].path, "blink/26-04/28-05-00-00_FrontDoor_123456.mp4");
    CHECK_STR(q[2].path, P1);
    CHECK_STR(q[3].path, "blink/26-04/28-odd.mp4");                  /* unparsed: start of its day */
    CHECK_STR(q[4].path, "blink/26-04/27-23-59-59_FrontDoor_123456.mp4");
    CHECK_STR(q[5].path, "blink/26-03/31-12-00-00_Back_7.mp4");
    rig_free(r);
}

static void scan_unusual_names(void)
{
    rig_t *r = std_rig();
    bc_clip_t c;
    char longname[200];
    REQUIRE(r != NULL);
    static const char *ok[] = {
        "26-04/26-04-28/04-38-40_G\xC3\xA4rtenh\xC3\xA4uschen_001.mp4",       /* accents */
        "26-04/26-04-28/04-38-41_front door #1 (50%)_002.MP4",               /* spaces, #, %, upper case */
        "26-04/26-04-28/04-38-42_\xE5\x89\x8D\xE9\x97\xA8_001.mp4",           /* CJK */
        "26-04/26-04-28/04-38-43_\xF0\x9F\x93\xB7" "cam_001.mp4",             /* outside the BMP */
        "26-04/26-04-28/04-38-44_it's_a_cam_001.mp4",
        "26-04/26-04-28/garage.mp4",                                         /* not the pattern: sent, the hub decides */
    };
    for (size_t i = 0; i < sizeof(ok) / sizeof(ok[0]); i++) {
        REQUIRE(rig_record(r, ok[i], 100000, MP4_GOOD, (uint32_t)i) == 0);
    }
    /* A camera name so long that the file name does not fit the table: counted, skipped. */
    memset(longname, 0, sizeof(longname));
    strcpy(longname, "26-04/26-04-28/04-38-45_");
    memset(longname + strlen(longname), 'x', 130);
    strcat(longname, "_001.mp4");
    REQUIRE(rig_record(r, longname, 100000, MP4_GOOD, 99) == 0);
    REQUIRE(rig_record(r, "26-04/26-04-28/04-38-46_garage_001.jpg", 100000, MP4_GOOD, 98) == 0);

    CHECK_EQ(rig_scan(r, 100), BC_OK);
    CHECK_EQ(r->res.long_names, 1);
    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    CHECK_EQ(r->res.counts.ready, 6);
    for (size_t i = 0; i < sizeof(ok) / sizeof(ok[0]); i++) {
        char path[160];
        snprintf(path, sizeof(path), "blink/%s", ok[i]);
        CHECK(rig_clip(r, path, &c));
        CHECK_EQ(c.state, BC_CLIP_READY);
    }
    /* The unparsable name sorts at the start of its day. */
    CHECK(rig_clip(r, "blink/26-04/26-04-28/garage.mp4", &c));
    CHECK_EQ(c.epoch_s, bc_utc_to_epoch(2026, 4, 28, 0, 0, 0));
    CHECK((c.flags & BC_CLIP_F_NAME_PARSED) == 0);
    rig_free(r);
}

/* ---- the card changes under the device -------------------------------------------------- */

static void scan_reformat_is_a_new_volume(void)
{
    rig_t *r = std_rig();
    sm2_format_t f;
    REQUIRE(r != NULL);
    REQUIRE(rig_record(r, "26-04/26-04-28/04-38-40_garage_001.mp4", 200000, MP4_GOOD, 1) == 0);
    CHECK_EQ(rig_scan(r, 100), BC_OK);
    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    CHECK_EQ(rig_state(r, P1), BC_CLIP_READY);
    uint32_t serial1 = r->res.vol.vbr.serial;

    /* "Format USB drive" in the Blink app, a day later: same geometry, new serial. */
    rig_format_default(&f);
    f.fattime = ff_port_fattime(2026, 4, 29, 8, 15, 0);
    REQUIRE(sm2_format(&r->sm2, &f) == 0);
    REQUIRE(rig_record(r, "26-04/26-04-29/08-20-00_garage_001.mp4", 200000, MP4_GOOD, 2) == 0);
    CHECK_EQ(rig_scan(r, 20000), BC_OK);
    CHECK(r->res.volume_changed);
    CHECK(r->res.vol.vbr.serial != serial1);
    CHECK_EQ(rig_state(r, P1), BC_CLIP_FREE);           /* nothing of the old volume is kept */
    CHECK_EQ(rig_state(r, "blink/26-04/26-04-29/08-20-00_garage_001.mp4"), BC_CLIP_PENDING);
    CHECK_EQ(r->res.counts.ready, 0);

    /* The card swapped for one that is not formatted yet. */
    memset(r->disk->card, 0, 512);
    CHECK_EQ(rig_scan(r, 20000), BC_ERR_NO_FS);
    rig_free(r);
}

static void scan_partition_layouts(void)
{
    static const struct { sm2_fs_t fs; uint32_t start; uint32_t au; } k[] = {
        { SM2_FS_EXFAT, 32, 32768 },     /* BlinkPi's observation */
        { SM2_FS_EXFAT, 62, 32768 },     /* blinkpibridge's offset 31744 */
        { SM2_FS_EXFAT, 2048, 131072 },  /* what a PC would make */
        { SM2_FS_EXFAT, 0, 4096 },       /* no partition table */
        { SM2_FS_FAT32, 32, 512 },
        { SM2_FS_FAT32, 62, 512 },
        { SM2_FS_FAT32, 0, 512 },
    };
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        sm2_format_t f;
        rig_format_default(&f);
        f.fs = k[i].fs;
        f.part_start = k[i].start;
        f.au_bytes = k[i].au;
        rig_t *r = rig_new(SECT_64M, &f);
        REQUIRE(r != NULL);
        REQUIRE(rig_record(r, "26-04/26-04-28/04-38-40_garage_001.mp4", 300000, MP4_GOOD, (uint32_t)i) == 0);
        CHECK_EQ(rig_scan(r, 100), BC_OK);
        CHECK_EQ(rig_scan(r, 10000), BC_OK);
        CHECK_EQ(rig_state(r, P1), BC_CLIP_READY);
        CHECK_EQ(r->res.vol.part_start, k[i].start);
        CHECK_EQ(r->res.vol.scheme, k[i].start == 0 ? BC_PT_SUPERFLOPPY : BC_PT_MBR);
        CHECK_EQ(r->res.vol.vbr.fs_type, k[i].fs == SM2_FS_EXFAT ? BC_FS_EXFAT : BC_FS_FAT32);
        CHECK_EQ(r->res.vol.vbr.sectors_per_cluster, k[i].au / 512);
        CHECK(rig_device_clean(r));
        rig_free(r);
    }
}

typedef struct {
    simdisk_t *disk;
    uint32_t   at_call;
    bool       fired;
} hookctx_t;

/* The host writes while the device is in the middle of reading. */
static void host_writes_now(void *ctx, uint32_t call_no, uint32_t lba, uint32_t count)
{
    hookctx_t *h = (hookctx_t *)ctx;
    (void)lba;
    (void)count;
    if (!h->fired && call_no >= h->at_call) {
        uint8_t sec[512];
        h->fired = true;
        memcpy(sec, h->disk->cache, 512);
        (void)simdisk_host_write(h->disk, 0, 1, sec);     /* rewrites the MBR with itself */
    }
}

static void scan_discarded_when_the_host_writes(void)
{
    rig_t *r = std_rig();
    hookctx_t h;
    bc_clip_t c;
    REQUIRE(r != NULL);
    REQUIRE(rig_record(r, "26-04/26-04-28/04-38-40_garage_001.mp4", 300000, MP4_GOOD, 1) == 0);
    CHECK_EQ(rig_scan(r, 100), BC_OK);

    /* The second sighting would make it ready, but the host writes during that scan. */
    h.disk = r->disk;
    h.at_call = r->disk->dev_read_calls + 6;
    h.fired = false;
    r->disk->dev_read_hook = host_writes_now;
    r->disk->dev_read_hook_ctx = &h;
    CHECK_EQ(rig_scan(r, 10000), BC_ERR_ABORTED);
    CHECK(h.fired);
    CHECK_EQ(bc_scan_end_kind(&r->res), BC_SCAN_END_DISCARDED);
    CHECK(rig_clip(r, P1, &c));
    CHECK_EQ(c.state, BC_CLIP_PENDING);
    CHECK_EQ(r->res.counts.ready, 0);
    r->disk->dev_read_hook = NULL;

    /* The write went to the MBR, not into the clip, and the first sighting was made before it:
     * that observation still stands, so the next clean scan may decide. */
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    CHECK_EQ(rig_state(r, P1), BC_CLIP_READY);

    /* A host write into the clip during a scan: discarded, and two fresh sightings needed. */
    REQUIRE(rig_record(r, "26-04/26-04-28/05-00-00_garage_001.mp4", 300000, MP4_GOOD, 2) == 0);
    const char *P2 = "blink/26-04/26-04-28/05-00-00_garage_001.mp4";
    CHECK_EQ(rig_scan(r, 6000), BC_OK);
    CHECK(rig_clip(r, P2, &c));
    h.at_call = r->disk->dev_read_calls + 6;
    h.fired = false;
    r->disk->dev_read_hook = host_writes_now;
    r->disk->dev_read_hook_ctx = &h;
    CHECK_EQ(rig_scan(r, 10000), BC_ERR_ABORTED);
    r->disk->dev_read_hook = NULL;
    uint8_t sec[512];
    memcpy(sec, r->disk->cache + (size_t)c.ext[0].lba * 512, 512);
    REQUIRE(simdisk_host_write(r->disk, c.ext[0].lba, 1, sec) == 0);
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    CHECK_EQ(rig_state(r, P2), BC_CLIP_PENDING);
    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    CHECK_EQ(rig_state(r, P2), BC_CLIP_READY);
    rig_free(r);
}

static void scan_card_read_error(void)
{
    rig_t *r = std_rig();
    REQUIRE(r != NULL);
    REQUIRE(rig_record(r, "26-04/26-04-28/04-38-40_garage_001.mp4", 300000, MP4_GOOD, 1) == 0);
    CHECK_EQ(rig_scan(r, 100), BC_OK);
    r->disk->dev_fail_from = r->disk->dev_read_calls + 4;
    CHECK_EQ(rig_scan(r, 10000), BC_ERR_IO);
    CHECK_EQ(bc_scan_end_kind(&r->res), BC_SCAN_END_FAILED);
    CHECK_EQ(rig_state(r, P1), BC_CLIP_PENDING);
    r->disk->dev_fail_from = 0;
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    CHECK_EQ(rig_state(r, P1), BC_CLIP_READY);
    rig_free(r);
}

static void scan_deleted_and_rewritten(void)
{
    rig_t *r = std_rig();
    bc_clip_t c;
    const char *P2 = "blink/26-04/26-04-28/05-00-00_garage_001.mp4";
    REQUIRE(r != NULL);
    REQUIRE(rig_record(r, "26-04/26-04-28/04-38-40_garage_001.mp4", 300000, MP4_GOOD, 1) == 0);
    REQUIRE(rig_record(r, "26-04/26-04-28/05-00-00_garage_001.mp4", 300000, MP4_GOOD, 2) == 0);
    CHECK_EQ(rig_scan(r, 100), BC_OK);
    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    CHECK_EQ(r->res.counts.ready, 2);

    /* Deleted from the Blink app. */
    REQUIRE(sm2_unlink(&r->sm2, P1) == 0);
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    CHECK_EQ(r->res.removed, 1);
    CHECK_EQ(rig_state(r, P1), BC_CLIP_FREE);

    /* Data rewritten in place, same size and clusters: only the journal can tell. */
    CHECK(rig_clip(r, P2, &c));
    uint8_t sec[512];
    memset(sec, 0x42, sizeof(sec));
    REQUIRE(simdisk_host_write(r->disk, c.ext[0].lba + 10, 1, sec) == 0);
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    CHECK(rig_clip(r, P2, &c));
    CHECK_EQ(c.state, BC_CLIP_PENDING);
    CHECK_EQ(c.why, BC_WHY_FIRST_SIGHTING);            /* back to the start */
    /* A write elsewhere on the card does not disturb a ready clip. */
    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    CHECK_EQ(rig_state(r, P2), BC_CLIP_READY);
    REQUIRE(simdisk_host_write(r->disk, 0, 1, r->disk->cache) == 0);
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    CHECK_EQ(rig_state(r, P2), BC_CLIP_READY);
    rig_free(r);
}

/* ---- the cursor, day sealing and a restart ------------------------------------------------- */

static void hub_holds_everything(rig_t *r)
{
    bc_query_item_t q[BC_QUERY_BATCH_MAX];
    unsigned n;
    while ((n = bc_upload_query_batch(&r->tab, q, BC_QUERY_BATCH_MAX)) > 0) {
        (void)bc_upload_query_apply(&r->tab, q, n, NULL, 0);   /* nothing listed: all held */
    }
}

static void scan_cursor_and_restart(void)
{
    rig_t *r = std_rig();
    char rel[64];
    REQUIRE(r != NULL);
    for (unsigned d = 23; d <= 28; d++) {
        for (unsigned k = 0; k < 2; k++) {
            snprintf(rel, sizeof(rel), "26-04/26-04-%02u/%02u-00-00_cam_001.mp4", d, 10 + k);
            REQUIRE(rig_record(r, rel, 100000, MP4_GOOD, d * 10 + k) == 0);
        }
    }
    CHECK_EQ(rig_scan(r, 100), BC_OK);
    CHECK_EQ(r->res.days, 6);
    CHECK_EQ(r->res.cursor_day, 260423);                /* the oldest day is not complete: walk from it */
    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    CHECK_EQ(r->res.counts.ready, 12);
    hub_holds_everything(r);

    /* Every day archived: the cursor moves to the second-newest day, never further. */
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    CHECK(r->res.cursor_moved);
    CHECK_EQ(r->res.cursor_day, 260427);
    CHECK_EQ(r->res.counts.done, 4);                     /* entries before the cursor are dropped */

    /* Only from the cursor on is listed now. */
    CHECK_EQ(rig_scan(r, 300000), BC_OK);
    CHECK_EQ(r->res.days, 2);
    CHECK_EQ(r->res.clips, 4);
    CHECK(!r->res.cursor_moved);

    /* Restart: the record from NVS. */
    bc_cursor_rec_t rec, back;
    uint8_t blob[BC_CURSOR_BLOB_SIZE];
    CHECK(bc_cursor_from_table(&r->tab, &rec));
    CHECK_EQ(bc_cursor_encode(&rec, blob, sizeof(blob)), BC_CURSOR_BLOB_SIZE);
    CHECK(bc_cursor_decode(blob, sizeof(blob), &back));
    bc_cliptab_init(&r->tab, r->clips, RIG_CLIPS, r->sealed, RIG_SEALED, NULL);
    bc_cursor_apply(&r->tab, &back);

    CHECK_EQ(rig_scan(r, 1000), BC_OK);
    CHECK(!r->res.volume_changed);                      /* the volume is recognised */
    CHECK_EQ(r->res.days, 2);                           /* the last two days are walked ... */
    CHECK_EQ(r->res.counts.pending, 4);                 /* ... and checked against the hub again */
    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    CHECK_EQ(r->res.counts.ready, 4);
    hub_holds_everything(r);
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    CHECK_EQ(r->res.counts.done, 4);

    /* By design a clip appearing in a day before the cursor is not looked for. The SM2
     * writes into the current day; this only documents the consequence. */
    REQUIRE(rig_record(r, "26-04/26-04-23/23-00-00_cam_001.mp4", 100000, MP4_GOOD, 7) == 0);
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    CHECK_EQ(r->res.clips, 4);

    /* A new month is found. */
    REQUIRE(rig_record(r, "26-05/26-05-01/00-01-00_cam_001.mp4", 100000, MP4_GOOD, 8) == 0);
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    CHECK_EQ(r->res.months, 2);
    CHECK_EQ(rig_state(r, "blink/26-05/26-05-01/00-01-00_cam_001.mp4"), BC_CLIP_PENDING);

    /* A stored record from another card is not applied to this one. */
    rec.serial ^= 1;
    bc_cliptab_init(&r->tab, r->clips, RIG_CLIPS, r->sealed, RIG_SEALED, NULL);
    bc_cursor_apply(&r->tab, &rec);
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    CHECK(r->res.volume_changed);
    CHECK_EQ(r->res.days, 7);                           /* everything walked again: 23-28 April, 1 May */
    rig_free(r);
}

static void scan_days_are_sealed_behind_a_stuck_day(void)
{
    rig_t *r = std_rig();
    char rel[64];
    bc_clip_t c;
    REQUIRE(r != NULL);
    /* Day 23 holds a clip that never becomes valid; days 24-28 are fine. */
    REQUIRE(rig_record(r, "26-04/26-04-23/10-00-00_cam_001.mp4", 100000, MP4_NO_MOOV, 1) == 0);
    for (unsigned d = 24; d <= 28; d++) {
        snprintf(rel, sizeof(rel), "26-04/26-04-%02u/10-00-00_cam_001.mp4", d);
        REQUIRE(rig_record(r, rel, 100000, MP4_GOOD, d) == 0);
    }
    CHECK_EQ(rig_scan(r, 100), BC_OK);
    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    hub_holds_everything(r);
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    /* The cursor waits at day 23; days 24-26 are complete and kept only as summaries. */
    CHECK_EQ(r->res.cursor_day, 260423);
    CHECK_EQ(r->tab.sealed_used, 3);
    CHECK_EQ(r->res.counts.done, 2);                    /* days 27 and 28 keep their entries */
    CHECK_EQ(r->res.counts.pending, 1);
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    CHECK_EQ(r->res.sealed_days, 3);

    /* A file appears in a sealed day: the day is opened again and its clips rechecked. */
    REQUIRE(rig_record(r, "26-04/26-04-25/11-00-00_cam_001.mp4", 100000, MP4_GOOD, 77) == 0);
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    CHECK_EQ(r->tab.sealed_used, 2);
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    CHECK_EQ(rig_state(r, "blink/26-04/26-04-25/11-00-00_cam_001.mp4"), BC_CLIP_PENDING);
    CHECK_EQ(rig_state(r, "blink/26-04/26-04-25/10-00-00_cam_001.mp4"), BC_CLIP_PENDING);
    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    CHECK_EQ(rig_state(r, "blink/26-04/26-04-25/11-00-00_cam_001.mp4"), BC_CLIP_READY);

    /* The stuck clip is given up after 10 minutes; then the cursor can pass day 23. */
    hub_holds_everything(r);
    CHECK_EQ(rig_scan(r, 600000), BC_OK);
    CHECK(rig_clip(r, "blink/26-04/26-04-23/10-00-00_cam_001.mp4", &c) == false ||
          c.state == BC_CLIP_QUARANTINED);
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    CHECK_EQ(r->res.cursor_day, 260427);
    rig_free(r);
}

static void scan_table_full(void)
{
    rig_t *r = std_rig();
    bc_clip_t small[3];
    bc_cliptab_t tab;
    bc_scan_t *s = (bc_scan_t *)calloc(1, sizeof(bc_scan_t));
    bc_scan_result_t res;
    REQUIRE(r != NULL && s != NULL);
    for (unsigned k = 0; k < 5; k++) {
        char rel[64];
        snprintf(rel, sizeof(rel), "26-04/26-04-%02u/10-00-00_cam_001.mp4", 20 + k);
        REQUIRE(rig_record(r, rel, 100000, MP4_GOOD, k) == 0);
    }
    bc_cliptab_init(&tab, small, 3, NULL, 0, NULL);
    bc_scan_init(s, bc_fatvol_fs(&r->scanvol), &tab, &r->journal, NULL);
    bc_scan_run(s, r->now, &res);
    CHECK_EQ(res.status, BC_OK);
    CHECK(res.table_full);
    CHECK_EQ(res.recheck_in_ms, 1);
    CHECK_EQ(res.counts.pending, 3);
    /* The newest days got the entries. */
    CHECK(bc_cliptab_find_path(&tab, "blink/26-04/26-04-24/10-00-00_cam_001.mp4", NULL));
    CHECK(!bc_cliptab_find_path(&tab, "blink/26-04/26-04-20/10-00-00_cam_001.mp4", NULL));
    bc_scan_run(s, r->now + 10000, &res);
    CHECK_EQ(res.counts.ready, 3);
    CHECK_EQ(res.cursor_day, 260420);                   /* days without an entry are not complete */
    free(s);
    rig_free(r);
}

/* ---- blink_backup/: the daily backup of a plan or trial ------------------------------------ */

static const char *B1 = "blink_backup/26-04/26-04-27/10-00-00_garage_001.mp4";

static void scan_backup_off_ignores_the_folder(void)
{
    rig_t *r = std_rig();
    REQUIRE(r != NULL);
    REQUIRE(rig_record(r, "26-04/26-04-28/04-38-40_garage_001.mp4", 300000, MP4_GOOD, 1) == 0);
    REQUIRE(rig_backup(r, "26-04/26-04-27/10-00-00_garage_001.mp4", 300000, MP4_GOOD, 2) == 0);
    REQUIRE(rig_backup(r, "26-04/26-04-28/11-00-00_garage_001.mp4", 300000, MP4_GOOD, 3) == 0);

    /* The default, as today: blink_backup/ is not even listed. */
    CHECK_EQ(rig_scan(r, 100), BC_OK);
    CHECK(!r->res.backup_on);
    CHECK(!r->res.backup_found);
    CHECK_EQ(r->res.clips, 1);
    CHECK_EQ(r->res.backup_clips, 0);
    CHECK_EQ(r->res.days, 1);
    CHECK_EQ(r->res.skipped_dirs, 1);                   /* blink/.tmp */
    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    CHECK_EQ(r->res.counts.ready, 1);
    CHECK_EQ(r->res.counts.backup, 0);
    CHECK_EQ(rig_state(r, B1), BC_CLIP_FREE);
    CHECK_EQ(r->tab.root_used[BC_ROOT_BACKUP], 0);
    CHECK(rig_device_clean(r));
    rig_free(r);
}

static void scan_backup_on_same_rules(void)
{
    rig_t *r = std_rig();
    bc_clip_t c;
    char path[BC_PATH_MAX];
    const char *bm = "blink_backup/26-04/27-11-00-00_FrontDoor_123456.mp4";
    const char *bs = "blink_backup/26-04/26-04-27/12-00-00_garage_001.mp4";
    const char *bn = "blink_backup/26-04/26-04-27/13-00-00_garage_001.mp4";
    const char *bw = "blink_backup/26-04/26-04-27/14-00-00_garage_001.mp4";
    REQUIRE(r != NULL);
    bc_scan_set_backup(&r->scan, true);
    REQUIRE(rig_record(r, "26-04/26-04-28/04-38-40_garage_001.mp4", 300000, MP4_GOOD, 1) == 0);
    REQUIRE(rig_backup(r, "26-04/26-04-27/10-00-00_garage_001.mp4", 300000, MP4_GOOD, 2) == 0);
    REQUIRE(rig_backup(r, "26-04/27-11-00-00_FrontDoor_123456.mp4", 200000, MP4_GOOD, 3) == 0);  /* month layout */
    REQUIRE(rig_backup(r, "26-04/26-04-27/12-00-00_garage_001.mp4", 30000, MP4_GOOD, 4) == 0);   /* < 64 KiB */
    REQUIRE(rig_backup(r, "26-04/26-04-27/13-00-00_garage_001.mp4", 300000, MP4_NO_MOOV, 5) == 0);
    REQUIRE(rig_backup(r, "26-04/26-04-27/14-00-00_garage_001.mp4", 300000, MP4_GOOD, 6) == 0);
    /* .tmp and .recs stay unvisited in both roots, even holding clip-named files. */
    uint8_t *data = mp4gen_make(250000, 9, MP4_GOOD);
    REQUIRE(data != NULL);
    REQUIRE(sm2_mkdir(&r->sm2, "blink/.recs") == 0);
    REQUIRE(sm2_write(&r->sm2, "blink/.recs/04-00-00_garage_001.mp4", data, 250000) == 0);
    REQUIRE(sm2_mkdir(&r->sm2, "blink_backup/.tmp") == 0);
    REQUIRE(sm2_write(&r->sm2, "blink_backup/.tmp/04-00-00_garage_001.mp4", data, 250000) == 0);
    REQUIRE(sm2_mkdir(&r->sm2, "blink_backup/26-04/.recs") == 0);
    REQUIRE(sm2_write(&r->sm2, "blink_backup/26-04/.recs/27-04-00-00_garage_1.mp4", data, 250000) == 0);
    free(data);

    CHECK_EQ(rig_scan(r, 100), BC_OK);
    CHECK(r->res.complete);
    CHECK(r->res.backup_on);
    CHECK(r->res.backup_found);
    CHECK_EQ(r->res.clips, 6);
    CHECK_EQ(r->res.backup_clips, 5);
    CHECK_EQ(r->res.skipped_dirs, 4);                   /* blink/.tmp, blink/.recs, blink_backup/.tmp, .../26-04/.recs */
    CHECK_EQ(r->res.days, 2);                           /* blink/ 26-04-28, blink_backup/ 26-04-27 */
    CHECK(rig_clip(r, B1, &c));
    CHECK_EQ(c.state, BC_CLIP_PENDING);
    CHECK_EQ(c.why, BC_WHY_FIRST_SIGHTING);
    CHECK_EQ(c.root, BC_ROOT_BACKUP);
    CHECK_EQ(c.epoch_s, 1777284000);                    /* 2026-04-27 10:00:00 UTC, from the name */
    CHECK(bc_clip_path(&c, path, sizeof(path)) > 0);
    CHECK_STR(path, B1);                                /* the hub's parser expects exactly this */
    CHECK_EQ(rig_state(r, bs), BC_CLIP_SMALL);

    /* The host writes into one backup clip between the sightings (same bytes): back to the start. */
    CHECK(rig_clip(r, bw, &c));
    REQUIRE(c.n_ext >= 1);
    uint8_t sec[512];
    memcpy(sec, r->disk->cache + (size_t)(c.ext[0].lba + 2) * 512, 512);
    REQUIRE(simdisk_host_write(r->disk, c.ext[0].lba + 2, 1, sec) == 0);

    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    CHECK_EQ(rig_state(r, P1), BC_CLIP_READY);
    CHECK_EQ(rig_state(r, B1), BC_CLIP_READY);
    CHECK_EQ(rig_state(r, bm), BC_CLIP_READY);
    CHECK_EQ(rig_state(r, bs), BC_CLIP_SMALL);
    CHECK(rig_clip(r, bn, &c));
    CHECK_EQ(c.state, BC_CLIP_PENDING);
    CHECK_EQ(c.why, BC_WHY_MP4_INVALID);                /* never a whole MP4: not sent */
    CHECK(rig_clip(r, bw, &c));
    CHECK_EQ(c.state, BC_CLIP_PENDING);
    CHECK_EQ(c.why, BC_WHY_HOST_WROTE);
    CHECK_EQ(r->res.counts.backup, 5);
    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    CHECK_EQ(rig_state(r, bw), BC_CLIP_READY);

    /* What would be asked of the hub: both roots, each under its own path, newest first. */
    bc_query_item_t q[8];
    unsigned n = bc_upload_query_batch(&r->tab, q, 8);
    REQUIRE(n == 4);
    CHECK_STR(q[0].path, P1);
    CHECK_STR(q[1].path, bw);
    CHECK_STR(q[2].path, bm);
    CHECK_STR(q[3].path, B1);
    CHECK(rig_device_clean(r));
    rig_free(r);
}

static void scan_backup_before_the_cursor(void)
{
    rig_t *r = std_rig();
    char rel[64];
    REQUIRE(r != NULL);
    for (unsigned d = 23; d <= 28; d++) {
        snprintf(rel, sizeof(rel), "26-04/26-04-%02u/10-00-00_cam_001.mp4", d);
        REQUIRE(rig_record(r, rel, 100000, MP4_GOOD, d) == 0);
    }
    CHECK_EQ(rig_scan(r, 100), BC_OK);
    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    hub_holds_everything(r);
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    CHECK_EQ(r->res.cursor_day, 260427);                /* blink/ is walked from 27 April on */

    /* A day later the module writes its backup: clips dated 20, 23 and 25 April, all before the
     * cursor of blink/. Archiving is switched on. */
    static const unsigned bdays[3] = { 20, 23, 25 };
    for (unsigned i = 0; i < 3; i++) {
        for (unsigned k = 0; k < 2; k++) {
            snprintf(rel, sizeof(rel), "26-04/26-04-%02u/%02u-00-00_cam_001.mp4", bdays[i], 8 + k);
            REQUIRE(rig_backup(r, rel, 120000, MP4_GOOD, 100 + bdays[i] * 2 + k) == 0);
        }
    }
    bc_scan_set_backup(&r->scan, true);
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    CHECK_EQ(r->res.backup_clips, 6);
    CHECK_EQ(r->res.counts.pending, 6);
    CHECK_EQ(r->res.cursor_day, 260427);                /* blink/'s cursor is untouched ... */
    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    CHECK_EQ(r->res.counts.ready, 6);                   /* ... and hides none of them */
    CHECK_EQ(rig_state(r, "blink_backup/26-04/26-04-20/08-00-00_cam_001.mp4"), BC_CLIP_READY);
    hub_holds_everything(r);
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    /* Done days other than the newest two are kept as summaries, as in blink/. */
    CHECK_EQ(r->res.counts.backup, 4);
    CHECK_EQ(r->res.counts.backup_done, 4);
    CHECK_EQ(rig_state(r, "blink_backup/26-04/26-04-20/08-00-00_cam_001.mp4"), BC_CLIP_FREE);
    CHECK(bc_cliptab_sealed_find_locked(&r->tab, BC_ROOT_BACKUP, 260420) != NULL);
    CHECK(bc_cliptab_sealed_find_locked(&r->tab, BC_ROOT_BLINK, 260420) == NULL);
    CHECK_EQ(r->res.cursor_day, 260427);
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    CHECK_EQ(r->res.sealed_days, 1);

    /* An even older backup day appears later: blink_backup/ has no cursor, so it is found. */
    REQUIRE(rig_backup(r, "26-04/26-04-15/09-00-00_cam_001.mp4", 120000, MP4_GOOD, 77) == 0);
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    CHECK_EQ(rig_state(r, "blink_backup/26-04/26-04-15/09-00-00_cam_001.mp4"), BC_CLIP_PENDING);
    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    CHECK_EQ(rig_state(r, "blink_backup/26-04/26-04-15/09-00-00_cam_001.mp4"), BC_CLIP_READY);
    hub_holds_everything(r);

    /* Restart: the stored record names blink/'s cursor only; the whole backup is walked again
     * and its clips are proven and asked about again (the hub answers "held"). */
    bc_cursor_rec_t rec;
    CHECK(bc_cursor_from_table(&r->tab, &rec));
    bc_cliptab_init(&r->tab, r->clips, RIG_CLIPS, r->sealed, RIG_SEALED, NULL);
    bc_cursor_apply(&r->tab, &rec);
    CHECK_EQ(rig_scan(r, 1000), BC_OK);
    CHECK(!r->res.volume_changed);
    CHECK_EQ(r->res.backup_clips, 7);
    CHECK_EQ(r->res.counts.pending, 2 + 7);             /* blink/ 27 and 28 April, and every backup clip */
    CHECK(rig_device_clean(r));
    rig_free(r);
}

static void scan_backup_switched_at_run_time(void)
{
    rig_t *r = std_rig();
    REQUIRE(r != NULL);
    REQUIRE(rig_record(r, "26-04/26-04-28/04-38-40_garage_001.mp4", 300000, MP4_GOOD, 1) == 0);
    REQUIRE(rig_backup(r, "26-04/26-04-27/10-00-00_garage_001.mp4", 300000, MP4_GOOD, 2) == 0);

    CHECK_EQ(rig_scan(r, 100), BC_OK);
    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    CHECK_EQ(rig_state(r, B1), BC_CLIP_FREE);

    /* On: the next scan finds it; no restart. */
    bc_scan_set_backup(&r->scan, true);
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    CHECK_EQ(rig_state(r, B1), BC_CLIP_PENDING);
    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    CHECK_EQ(rig_state(r, B1), BC_CLIP_READY);
    CHECK_EQ(r->tab.root_used[BC_ROOT_BACKUP], 1);

    /* Off: its entries are forgotten at the next scan and the folder is not listed. */
    bc_scan_set_backup(&r->scan, false);
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    CHECK_EQ(r->res.backup_dropped, 1);
    CHECK_EQ(r->res.backup_clips, 0);
    CHECK_EQ(rig_state(r, B1), BC_CLIP_FREE);
    CHECK_EQ(rig_state(r, P1), BC_CLIP_READY);          /* blink/ is not disturbed */
    CHECK_EQ(r->res.counts.backup, 0);
    CHECK_EQ(r->tab.root_used[BC_ROOT_BACKUP], 0);
    CHECK_EQ(bc_cliptab_drop_root(&r->tab, BC_ROOT_BACKUP), 0);

    /* The firmware also drops them at once when the switch goes off (before a scan). */
    bc_scan_set_backup(&r->scan, true);
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    CHECK_EQ(rig_state(r, B1), BC_CLIP_PENDING);        /* a fresh start: two new sightings */
    CHECK_EQ(bc_cliptab_drop_root(&r->tab, BC_ROOT_BACKUP), 1);
    CHECK_EQ(rig_state(r, B1), BC_CLIP_FREE);
    CHECK_EQ(rig_state(r, P1), BC_CLIP_READY);
    rig_free(r);
}

static void scan_backup_folder_missing_and_share(void)
{
    /* A card without blink_backup/ (a PC-formatted card the module adopted): not an error. */
    sm2_format_t f;
    rig_format_default(&f);
    f.skeleton = false;
    rig_t *r = rig_new(SECT_64M, &f);
    REQUIRE(r != NULL);
    REQUIRE(sm2_mkdir(&r->sm2, "blink/.tmp") == 0);
    REQUIRE(rig_record(r, "26-04/26-04-28/04-38-40_garage_001.mp4", 300000, MP4_GOOD, 1) == 0);
    bc_scan_set_backup(&r->scan, true);
    CHECK_EQ(rig_scan(r, 100), BC_OK);
    CHECK(r->res.complete);
    CHECK(r->res.backup_on);
    CHECK(!r->res.backup_found);
    CHECK_EQ(r->res.transient_errors, 0);
    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    CHECK_EQ(rig_state(r, P1), BC_CLIP_READY);

    /* It appears later; entries for it go when it is deleted again. */
    REQUIRE(rig_backup(r, "26-04/26-04-27/10-00-00_garage_001.mp4", 300000, MP4_GOOD, 2) == 0);
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    CHECK(r->res.backup_found);
    CHECK_EQ(rig_state(r, B1), BC_CLIP_PENDING);
    REQUIRE(sm2_unlink(&r->sm2, B1) == 0);
    REQUIRE(sm2_unlink(&r->sm2, "blink_backup/26-04/26-04-27") == 0);
    REQUIRE(sm2_unlink(&r->sm2, "blink_backup/26-04") == 0);
    REQUIRE(sm2_unlink(&r->sm2, "blink_backup") == 0);
    CHECK_EQ(rig_scan(r, 15000), BC_OK);
    CHECK(!r->res.backup_found);
    CHECK_EQ(r->res.removed, 1);
    CHECK_EQ(rig_state(r, B1), BC_CLIP_FREE);
    rig_free(r);

    /* A large backup cannot crowd blink/ out of the table: at most 75 % of it is backup's. */
    r = std_rig();
    bc_clip_t small[8];
    bc_cliptab_t tab;
    bc_scan_t *s = (bc_scan_t *)calloc(1, sizeof(bc_scan_t));
    bc_scan_result_t res;
    REQUIRE(r != NULL && s != NULL);
    for (unsigned k = 0; k < 10; k++) {
        char rel[64];
        snprintf(rel, sizeof(rel), "26-04/26-04-%02u/10-00-00_cam_001.mp4", 10 + k);
        REQUIRE(rig_backup(r, rel, 100000, MP4_GOOD, k) == 0);
    }
    bc_cliptab_init(&tab, small, 8, NULL, 0, NULL);
    bc_scan_init(s, bc_fatvol_fs(&r->scanvol), &tab, &r->journal, NULL);
    bc_scan_set_backup(s, true);
    bc_scan_run(s, r->now, &res);
    CHECK_EQ(res.status, BC_OK);
    CHECK(res.table_full);
    CHECK_EQ(res.counts.backup, 6);
    CHECK_EQ(tab.root_used[BC_ROOT_BACKUP], 6);
    /* The newest backup days got the entries. */
    CHECK(bc_cliptab_find_path(&tab, "blink_backup/26-04/26-04-19/10-00-00_cam_001.mp4", NULL));
    CHECK(!bc_cliptab_find_path(&tab, "blink_backup/26-04/26-04-10/10-00-00_cam_001.mp4", NULL));
    /* New clips of blink/ still find room. */
    REQUIRE(rig_record(r, "26-04/26-04-28/04-38-40_garage_001.mp4", 300000, MP4_GOOD, 1) == 0);
    REQUIRE(rig_record(r, "26-04/26-04-28/05-00-00_garage_001.mp4", 300000, MP4_GOOD, 2) == 0);
    bc_scan_run(s, r->now + 15000, &res);
    CHECK_EQ(res.status, BC_OK);
    CHECK(bc_cliptab_find_path(&tab, P1, NULL));
    CHECK(bc_cliptab_find_path(&tab, "blink/26-04/26-04-28/05-00-00_garage_001.mp4", NULL));
    CHECK_EQ(tab.root_used[BC_ROOT_BLINK], 2);
    CHECK_EQ(tab.root_used[BC_ROOT_BACKUP], 6);
    free(s);
    rig_free(r);
}

/* The cursor record exactly as the firmware before blink_backup/ wrote it: version 1, 36 bytes,
 * little-endian, CRC-32 over the first 32. Built by hand, not with bc_cursor_encode(). */
static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void old_cursor_blob(const bc_volume_t *v, uint32_t cursor_day, uint16_t version, uint8_t blob[36])
{
    memset(blob, 0, 36);
    memcpy(blob, "BCCU", 4);
    blob[4] = (uint8_t)version;
    blob[5] = (uint8_t)(version >> 8);
    blob[6] = (uint8_t)v->vbr.fs_type;
    put32(blob + 8, v->vbr.serial);
    put32(blob + 12, v->part_start);
    put32(blob + 16, v->part_sectors);
    put32(blob + 20, v->vbr.sectors_per_cluster);
    put32(blob + 24, v->vbr.cluster_count);
    put32(blob + 28, cursor_day);
    put32(blob + 32, bc_crc32_update(0, blob, 32));
}

static void scan_old_cursor_record_after_upgrade(void)
{
    rig_t *r = std_rig();
    char rel[64];
    REQUIRE(r != NULL);
    for (unsigned d = 23; d <= 28; d++) {
        snprintf(rel, sizeof(rel), "26-04/26-04-%02u/10-00-00_cam_001.mp4", d);
        REQUIRE(rig_record(r, rel, 100000, MP4_GOOD, d) == 0);
    }
    for (unsigned d = 21; d <= 24; d++) {
        snprintf(rel, sizeof(rel), "26-04/26-04-%02u/09-00-00_cam_001.mp4", d);
        REQUIRE(rig_backup(r, rel, 110000, MP4_GOOD, 50 + d) == 0);
    }
    CHECK_EQ(rig_scan(r, 100), BC_OK);                  /* only to learn the volume */
    bc_volume_t vol = r->res.vol;

    /* NVS holds what the old firmware stored: every day of blink/ before 27 April archived. */
    uint8_t blob[BC_CURSOR_BLOB_SIZE];
    old_cursor_blob(&vol, 260427, 1, blob);
    bc_cursor_rec_t rec;
    REQUIRE(bc_cursor_decode(blob, sizeof(blob), &rec));
    CHECK_EQ(rec.cursor_day, 260427);
    CHECK_EQ(rec.serial, vol.vbr.serial);

    /* The new firmware boots with archiving switched on (from the cached configuration). */
    bc_cliptab_init(&r->tab, r->clips, RIG_CLIPS, r->sealed, RIG_SEALED, NULL);
    bc_cursor_apply(&r->tab, &rec);
    bc_scan_set_backup(&r->scan, true);
    CHECK_EQ(rig_scan(r, 1000), BC_OK);
    CHECK(!r->res.volume_changed);                      /* the old record is recognised */
    CHECK_EQ(r->res.clips - r->res.backup_clips, 2);    /* blink/: from the cursor on, as before */
    CHECK_EQ(r->res.backup_clips, 4);                   /* blink_backup/: all of it, 21-24 April */
    CHECK_EQ(rig_state(r, "blink/26-04/26-04-24/10-00-00_cam_001.mp4"), BC_CLIP_FREE);
    CHECK_EQ(rig_scan(r, 10000), BC_OK);
    CHECK_EQ(r->res.counts.ready, 6);
    CHECK_EQ(rig_state(r, "blink_backup/26-04/26-04-21/09-00-00_cam_001.mp4"), BC_CLIP_READY);
    CHECK_EQ(r->res.cursor_day, 260427);

    /* The record the new firmware writes is still version 1, byte for byte. */
    bc_cursor_rec_t now;
    uint8_t mine[BC_CURSOR_BLOB_SIZE];
    CHECK(bc_cursor_from_table(&r->tab, &now));
    CHECK_EQ(bc_cursor_encode(&now, mine, sizeof(mine)), BC_CURSOR_BLOB_SIZE);
    CHECK(memcmp(mine, blob, sizeof(blob)) == 0);

    /* A record of any other version is refused; the firmware then starts without a cursor, which
     * costs a full walk (the hub answers "held" for what it has) and loses nothing. */
    old_cursor_blob(&vol, 260427, 2, blob);
    CHECK(!bc_cursor_decode(blob, sizeof(blob), &rec));
    bc_cliptab_init(&r->tab, r->clips, RIG_CLIPS, r->sealed, RIG_SEALED, NULL);
    CHECK_EQ(rig_scan(r, 1000), BC_OK);
    CHECK(r->res.volume_changed);
    CHECK_EQ(r->res.clips - r->res.backup_clips, 6);
    CHECK_EQ(r->res.backup_clips, 4);
    CHECK(rig_device_clean(r));
    rig_free(r);
}

/* ---- the device never writes --------------------------------------------------------- */

static void scan_leaves_the_card_unchanged(void)
{
    rig_t *r = std_rig();
    REQUIRE(r != NULL);
    for (unsigned k = 0; k < 8; k++) {
        char rel[64];
        snprintf(rel, sizeof(rel), "26-04/26-04-28/%02u-00-00_cam_001.mp4", k);
        REQUIRE(rig_record(r, rel, 150000 + 1000 * k, MP4_GOOD, k) == 0);
    }
    uint32_t before = simdisk_card_crc(r->disk);
    uint32_t cmds = r->disk->card_write_cmds;
    uint64_t journal_seq = bc_journal_mark(&r->journal);
    for (int i = 0; i < 4; i++) {
        CHECK_EQ(rig_scan(r, 10000), BC_OK);
    }
    CHECK_EQ(r->res.counts.ready, 8);
    CHECK_EQ(simdisk_card_crc(r->disk), before);
    CHECK_EQ(r->disk->card_write_cmds, cmds);
    CHECK_EQ(bc_journal_mark(&r->journal), journal_seq);
    CHECK(r->scanvol.stats.mounts >= 4);                /* re-mounted for every scan */
    CHECK(rig_device_clean(r));
    rig_free(r);
}

void suite_scan(void)
{
    RUN(scan_blank_card);
    RUN(scan_foreign_cards);
    RUN(scan_skeleton_only);
    RUN(scan_clip_lifecycle);
    RUN(scan_tmp_then_rename);
    RUN(scan_size_still_growing);
    RUN(scan_metadata_before_data);
    RUN(scan_boxes_do_not_tile);
    RUN(scan_small_files);
    RUN(scan_both_layouts);
    RUN(scan_unusual_names);
    RUN(scan_reformat_is_a_new_volume);
    RUN(scan_partition_layouts);
    RUN(scan_discarded_when_the_host_writes);
    RUN(scan_card_read_error);
    RUN(scan_deleted_and_rewritten);
    RUN(scan_cursor_and_restart);
    RUN(scan_days_are_sealed_behind_a_stuck_day);
    RUN(scan_table_full);
    RUN(scan_backup_off_ignores_the_folder);
    RUN(scan_backup_on_same_rules);
    RUN(scan_backup_before_the_cursor);
    RUN(scan_backup_switched_at_run_time);
    RUN(scan_backup_folder_missing_and_share);
    RUN(scan_old_cursor_record_after_upgrade);
    RUN(scan_leaves_the_card_unchanged);
}
