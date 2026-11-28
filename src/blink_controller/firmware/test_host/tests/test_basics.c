/*
 * PC tests: CRC-32, SM2 path parsing, MP4 box check.
 * SPDX-License-Identifier: MIT
 */
#include <stdlib.h>
#include <string.h>

#include "bctest.h"
#include "blink_core.h"
#include "mp4gen.h"

/* ---- CRC-32 -------------------------------------------------------------- */

static void crc_known_vectors(void)
{
    CHECK_EQ(bc_crc32_update(0, "", 0), 0);
    CHECK_EQ(bc_crc32_update(0, "a", 1), 0xE8B7BE43u);
    CHECK_EQ(bc_crc32_update(0, "123456789", 9), 0xCBF43926u);
    CHECK_EQ(bc_crc32_update(0, "The quick brown fox jumps over the lazy dog", 43), 0x414FA339u);
}

static void crc_in_pieces(void)
{
    /* 1 MiB of 0..255 repeated; reference value from zlib. */
    size_t len = 256 * 4096;
    uint8_t *buf = (uint8_t *)malloc(len);
    REQUIRE(buf != NULL);
    for (size_t i = 0; i < len; i++) {
        buf[i] = (uint8_t)i;
    }
    CHECK_EQ(bc_crc32_update(0, buf, len), 0x04D0E435u);
    uint32_t c = 0;
    size_t pos = 0, step = 1;
    while (pos < len) {                     /* odd-sized pieces */
        size_t n = step < len - pos ? step : len - pos;
        c = bc_crc32_update(c, buf + pos, n);
        pos += n;
        step = step * 3 + 1;
    }
    CHECK_EQ(c, 0x04D0E435u);
    free(buf);
}

void suite_crc32(void)
{
    RUN(crc_known_vectors);
    RUN(crc_in_pieces);
}

/* ---- SM2 paths ----------------------------------------------------------- */

static void path_dates(void)
{
    CHECK(bc_date_valid(2026, 4, 30));
    CHECK(!bc_date_valid(2026, 4, 31));
    CHECK(bc_date_valid(2024, 2, 29));
    CHECK(!bc_date_valid(2026, 2, 29));
    CHECK(bc_date_valid(2000, 2, 29));      /* divisible by 400 */
    CHECK(!bc_date_valid(2100, 2, 29));     /* divisible by 100 only */
    CHECK(!bc_date_valid(2026, 0, 1));
    CHECK(!bc_date_valid(2026, 13, 1));
    CHECK(!bc_date_valid(2026, 1, 0));
    CHECK_EQ(bc_utc_to_epoch(1970, 1, 1, 0, 0, 0), 0);
    CHECK_EQ(bc_utc_to_epoch(2000, 1, 1, 0, 0, 0), 946684800);
    CHECK_EQ(bc_utc_to_epoch(2024, 2, 29, 23, 59, 59), 1709251199);
    CHECK_EQ(bc_utc_to_epoch(2026, 4, 28, 4, 38, 40), 1777351120);
    CHECK_EQ(bc_utc_to_epoch(2099, 12, 31, 23, 59, 59), 4102444799LL);
}

static void path_folder_names(void)
{
    uint8_t yy = 0, mm = 0, dd = 0;
    CHECK(bc_sm2_parse_month_dir("26-04", &yy, &mm));
    CHECK_EQ(yy, 26);
    CHECK_EQ(mm, 4);
    CHECK(!bc_sm2_parse_month_dir("26-13", &yy, &mm));
    CHECK(!bc_sm2_parse_month_dir("26-00", &yy, &mm));
    CHECK(!bc_sm2_parse_month_dir("2604", &yy, &mm));
    CHECK(!bc_sm2_parse_month_dir("26-4", &yy, &mm));
    CHECK(!bc_sm2_parse_month_dir("26-04 ", &yy, &mm));
    CHECK(!bc_sm2_parse_month_dir("a6-04", &yy, &mm));
    CHECK(!bc_sm2_parse_month_dir("", &yy, &mm));
    CHECK(!bc_sm2_parse_month_dir(".tmp", &yy, &mm));

    CHECK(bc_sm2_parse_day_dir("26-04-28", &yy, &mm, &dd));
    CHECK_EQ(BC_DAY_KEY(yy, mm, dd), 260428);
    CHECK(bc_sm2_parse_day_dir("24-02-29", &yy, &mm, &dd));
    CHECK(!bc_sm2_parse_day_dir("26-02-29", &yy, &mm, &dd));
    CHECK(!bc_sm2_parse_day_dir("26-04-31", &yy, &mm, &dd));
    CHECK(!bc_sm2_parse_day_dir("26-04-00", &yy, &mm, &dd));
    CHECK(!bc_sm2_parse_day_dir("26-04", &yy, &mm, &dd));
    CHECK(!bc_sm2_parse_day_dir("26_04_28", &yy, &mm, &dd));
    CHECK(!bc_sm2_parse_day_dir("26-04-281", &yy, &mm, &dd));

    CHECK_EQ(BC_DAY_KEY_YY(260428), 26);
    CHECK_EQ(BC_DAY_KEY_MM(260428), 4);
    CHECK_EQ(BC_DAY_KEY_DD(260428), 28);
    CHECK_EQ(BC_MONTH_KEY(26, 4), 2604);

    CHECK(bc_sm2_is_skipped_dir(".tmp"));
    CHECK(bc_sm2_is_skipped_dir(".TMP"));
    CHECK(bc_sm2_is_skipped_dir(".recs"));                /* blink/.recs, seen in spike S2 */
    CHECK(bc_sm2_is_skipped_dir(".Recs"));
    CHECK(bc_sm2_is_skipped_dir("blink_backup"));
    CHECK(bc_sm2_is_skipped_dir("Blink_Backup"));
    CHECK(!bc_sm2_is_skipped_dir("blink"));
    CHECK(!bc_sm2_is_skipped_dir(".tmp2"));
    CHECK(!bc_sm2_is_skipped_dir(".recs2"));
    CHECK(!bc_sm2_is_skipped_dir("26-04"));

    CHECK_STR(bc_sm2_root_dir(BC_ROOT_BLINK), "blink");
    CHECK_STR(bc_sm2_root_dir(BC_ROOT_BACKUP), "blink_backup");
    CHECK_STR(bc_sm2_root_tag(BC_ROOT_BLINK), "blink");
    CHECK_STR(bc_sm2_root_tag(BC_ROOT_BACKUP), "backup");

    CHECK(bc_sm2_is_mp4_name("a.mp4"));
    CHECK(bc_sm2_is_mp4_name("a.MP4"));
    CHECK(bc_sm2_is_mp4_name("a.Mp4"));
    CHECK(!bc_sm2_is_mp4_name(".mp4"));
    CHECK(!bc_sm2_is_mp4_name("a.mp3"));
    CHECK(!bc_sm2_is_mp4_name("a.mp4.part"));
    CHECK(!bc_sm2_is_mp4_name("mp4"));
}

static void path_day_layout_names(void)
{
    bc_sm2_name_t n;
    const char *s = "04-38-40_garage_001.mp4";
    CHECK(bc_sm2_parse_day_layout_name(s, &n));
    CHECK_EQ(n.hour, 4);
    CHECK_EQ(n.minute, 38);
    CHECK_EQ(n.second, 40);
    CHECK_EQ(n.seq, 1);
    CHECK_EQ(n.camera_off, 9);
    CHECK_EQ(n.camera_len, 6);
    CHECK(strncmp(s + n.camera_off, "garage", n.camera_len) == 0);

    /* The camera name may contain underscores and digits: anchor on the ends. */
    s = "23-59-59_front_door_2_017.MP4";
    CHECK(bc_sm2_parse_day_layout_name(s, &n));
    CHECK_EQ(n.seq, 17);
    CHECK_EQ(n.camera_len, strlen("front_door_2"));
    CHECK(strncmp(s + n.camera_off, "front_door_2", n.camera_len) == 0);

    CHECK(bc_sm2_parse_day_layout_name("00-00-00_a_0.mp4", &n));
    CHECK_EQ(n.seq, 0);
    CHECK(bc_sm2_parse_day_layout_name("00-00-00_a_123456789012345678.mp4", &n));
    CHECK_EQ(n.seq, 123456789012345678LL);
    CHECK(bc_sm2_parse_day_layout_name("12-00-00_cam.era-1_5.mp4", &n));
    CHECK(bc_sm2_parse_day_layout_name("12-00-00_G\xC3\xA4rtenh\xC3\xA4uschen_001.mp4", &n));   /* UTF-8 */
    CHECK_EQ(n.camera_len, 16);
    CHECK(bc_sm2_parse_day_layout_name("12-00-00_\xE5\x89\x8D\xE9\x97\xA8_001.mp4", &n));
    CHECK_EQ(n.camera_len, 6);

    CHECK(!bc_sm2_parse_day_layout_name("24-00-00_a_1.mp4", &n));       /* hour */
    CHECK(!bc_sm2_parse_day_layout_name("23-60-00_a_1.mp4", &n));       /* minute */
    CHECK(!bc_sm2_parse_day_layout_name("23-00-60_a_1.mp4", &n));       /* second */
    CHECK(!bc_sm2_parse_day_layout_name("04-38-40_garage.mp4", &n));    /* no sequence */
    CHECK(!bc_sm2_parse_day_layout_name("04-38-40_001.mp4", &n));       /* no camera */
    CHECK(!bc_sm2_parse_day_layout_name("04-38-40__1.mp4", &n));        /* empty camera */
    CHECK(!bc_sm2_parse_day_layout_name("04-38-40_garage_.mp4", &n));   /* empty sequence */
    CHECK(!bc_sm2_parse_day_layout_name("04-38-40_garage_1a.mp4", &n));
    CHECK(!bc_sm2_parse_day_layout_name("04-38-40_garage_001.mp4.tmp", &n));
    CHECK(!bc_sm2_parse_day_layout_name("04-38-40_garage_001.mov", &n));
    CHECK(!bc_sm2_parse_day_layout_name("4-38-40_garage_001.mp4", &n));
    CHECK(!bc_sm2_parse_day_layout_name("04:38:40_garage_001.mp4", &n));
    CHECK(!bc_sm2_parse_day_layout_name("04-38-40-garage_001.mp4", &n));
    CHECK(!bc_sm2_parse_day_layout_name("28-04-38-40_garage_001.mp4", &n)); /* that is the other layout */
    CHECK(!bc_sm2_parse_day_layout_name("00-00-00_a_1234567890123456789.mp4", &n)); /* 19 digits */
    CHECK(!bc_sm2_parse_day_layout_name("", &n));
    CHECK(!bc_sm2_parse_day_layout_name(".mp4", &n));
}

static void path_month_layout_names(void)
{
    bc_sm2_name_t n;
    const char *s = "28-04-38-40_FrontDoor_123456.mp4";
    CHECK(bc_sm2_parse_month_layout_name(s, &n));
    CHECK_EQ(n.day, 28);
    CHECK_EQ(n.hour, 4);
    CHECK_EQ(n.minute, 38);
    CHECK_EQ(n.second, 40);
    CHECK_EQ(n.seq, 123456);
    CHECK_EQ(n.camera_off, 12);
    CHECK(strncmp(s + n.camera_off, "FrontDoor", n.camera_len) == 0);

    /* The camera id may hold letters (hub/blink_hub/sm2.py _FILE_B: _([A-Za-z0-9]+)\.mp4$). */
    s = "28-04-38-40_Front_Door_G8T1AB.mp4";
    CHECK(bc_sm2_parse_month_layout_name(s, &n));
    CHECK_EQ(n.seq, 0);
    CHECK(strncmp(s + n.camera_off, "Front_Door", n.camera_len) == 0 && n.camera_len == 10);
    CHECK(!bc_sm2_parse_month_layout_name("28-04-38-40_Front_AB-1.mp4", &n));
    /* ... but the day-folder layout's sequence stays digits, as BlinkPi's pattern has it. */
    CHECK(!bc_sm2_parse_day_layout_name("04-38-40_garage_G8.mp4", &n));

    /* The scan's looser test for files in a month folder: only the day matters. */
    uint8_t dd = 0;
    CHECK(bc_sm2_month_file_day("28-odd.mp4", &dd));
    CHECK_EQ(dd, 28);
    CHECK(bc_sm2_month_file_day("01-04-38-40_x_1.MP4", &dd));
    CHECK_EQ(dd, 1);
    CHECK(!bc_sm2_month_file_day("32-odd.mp4", &dd));
    CHECK(!bc_sm2_month_file_day("00-odd.mp4", &dd));
    CHECK(!bc_sm2_month_file_day("28.mp4", &dd));
    CHECK(!bc_sm2_month_file_day("2x-odd.mp4", &dd));
    CHECK(!bc_sm2_month_file_day("28-odd.mov", &dd));

    CHECK(!bc_sm2_parse_month_layout_name("00-04-38-40_a_1.mp4", &n));   /* day 0 */
    CHECK(!bc_sm2_parse_month_layout_name("32-04-38-40_a_1.mp4", &n));
    CHECK(!bc_sm2_parse_month_layout_name("28-24-38-40_a_1.mp4", &n));
    CHECK(!bc_sm2_parse_month_layout_name("04-38-40_garage_001.mp4", &n)); /* the other layout */
    CHECK(!bc_sm2_parse_month_layout_name("28-04-38-40_1.mp4", &n));
}

static void path_full_paths(void)
{
    bc_sm2_clip_t c;
    const char *p = "blink/26-04/26-04-28/04-38-40_front_door_001.mp4";
    CHECK(bc_sm2_parse_path(p, &c));
    CHECK_EQ(c.layout, BC_SM2_LAYOUT_DAY);
    CHECK_EQ(c.root, BC_ROOT_BLINK);
    CHECK_EQ(c.year, 2026);
    CHECK_EQ(c.month, 4);
    CHECK_EQ(c.day, 28);
    CHECK_EQ(c.hour, 4);
    CHECK_EQ(c.minute, 38);
    CHECK_EQ(c.second, 40);
    CHECK_EQ(c.seq, 1);
    CHECK_EQ(c.day_key, 260428);
    CHECK_EQ(c.epoch_s, 1777351120);
    CHECK_EQ(c.camera_len, 10);
    CHECK(strncmp(p + c.camera_off, "front_door", c.camera_len) == 0);

    /* A leading slash is tolerated; the offsets still index the given string. */
    p = "/blink/26-04/26-04-28/04-38-40_garage_001.mp4";
    CHECK(bc_sm2_parse_path(p, &c));
    CHECK(strncmp(p + c.camera_off, "garage", c.camera_len) == 0);

    /* Blink's documented layout: the day is in the file name. */
    p = "blink/26-04/28-04-38-40_Garage_987654321.mp4";
    CHECK(bc_sm2_parse_path(p, &c));
    CHECK_EQ(c.layout, BC_SM2_LAYOUT_MONTH);
    CHECK_EQ(c.day_key, 260428);
    CHECK_EQ(c.epoch_s, 1777351120);
    CHECK_EQ(c.seq, 987654321);
    CHECK(strncmp(p + c.camera_off, "Garage", c.camera_len) == 0);

    CHECK(bc_sm2_parse_path("BLINK/26-04/26-04-28/04-38-40_g_1.mp4", &c));   /* names compare without case */

    /* The daily backup: same layouts, flagged by root (the hub's sm2.parse() backup=True). */
    p = "blink_backup/26-04/26-04-28/04-38-40_garage_001.mp4";
    CHECK(bc_sm2_parse_path(p, &c));
    CHECK_EQ(c.root, BC_ROOT_BACKUP);
    CHECK_EQ(c.layout, BC_SM2_LAYOUT_DAY);
    CHECK_EQ(c.day_key, 260428);
    CHECK_EQ(c.epoch_s, 1777351120);
    CHECK(strncmp(p + c.camera_off, "garage", c.camera_len) == 0);
    CHECK(bc_sm2_parse_path("Blink_Backup/26-04/28-04-38-40_Garage_987654321.mp4", &c));
    CHECK_EQ(c.root, BC_ROOT_BACKUP);
    CHECK_EQ(c.layout, BC_SM2_LAYOUT_MONTH);

    CHECK(!bc_sm2_parse_path("blink/.tmp/000123.mp4", &c));
    CHECK(!bc_sm2_parse_path("blink/.tmp/04-38-40_garage_001.mp4", &c));
    CHECK(!bc_sm2_parse_path("blink/.recs/04-38-40_garage_001.mp4", &c));
    CHECK(!bc_sm2_parse_path("blink_backup/.tmp/04-38-40_garage_001.mp4", &c));
    CHECK(!bc_sm2_parse_path("blink_backup/26-04/.tmp/04-38-40_garage_001.mp4", &c));
    CHECK(!bc_sm2_parse_path("blink_backups/26-04/26-04-28/04-38-40_garage_001.mp4", &c));
    CHECK(!bc_sm2_parse_path("blink/blink_backup/26-04/26-04-28/04-38-40_garage_001.mp4", &c));
    CHECK(!bc_sm2_parse_path("26-04/26-04-28/04-38-40_garage_001.mp4", &c));
    CHECK(!bc_sm2_parse_path("blink/26-04/26-04-28/sub/04-38-40_garage_001.mp4", &c));
    CHECK(!bc_sm2_parse_path("blink/26-04/26-05-28/04-38-40_garage_001.mp4", &c)); /* day folder of another month */
    CHECK(!bc_sm2_parse_path("blink/26-04/26-04-31/04-38-40_garage_001.mp4", &c)); /* no such date */
    CHECK(!bc_sm2_parse_path("blink/26-02/30-04-38-40_garage_1.mp4", &c));          /* 30 February */
    CHECK(!bc_sm2_parse_path("blink/26-04/26-04-28/", &c));
    CHECK(!bc_sm2_parse_path("blink/26-04//04-38-40_garage_001.mp4", &c));
    CHECK(!bc_sm2_parse_path("blink/26-04/26-04-28/garage.mp4", &c));
    CHECK(!bc_sm2_parse_path("blink", &c));
    CHECK(!bc_sm2_parse_path("", &c));
    CHECK(!bc_sm2_parse_path(NULL, &c));
}

static void path_sanitize(void)
{
    char out[16];
    CHECK_EQ(bc_sm2_sanitize("front door", 10, out, sizeof(out)), 10);
    CHECK_STR(out, "front_door");
    CHECK_EQ(bc_sm2_sanitize("a/b\\c:d", 7, out, sizeof(out)), 7);
    CHECK_STR(out, "a_b_c_d");
    CHECK_EQ(bc_sm2_sanitize("G\xC3\xA4rten", 7, out, sizeof(out)), 7);
    CHECK_STR(out, "G__rten");
    CHECK_EQ(bc_sm2_sanitize("Ok-1.2_x", 8, out, sizeof(out)), 8);
    CHECK_STR(out, "Ok-1.2_x");
    CHECK_EQ(bc_sm2_sanitize("0123456789abcdefXYZ", 19, out, sizeof(out)), 15);   /* truncated to fit */
    CHECK_STR(out, "0123456789abcde");
}

void suite_sm2path(void)
{
    RUN(path_dates);
    RUN(path_folder_names);
    RUN(path_day_layout_names);
    RUN(path_month_layout_names);
    RUN(path_full_paths);
    RUN(path_sanitize);
}

/* ---- MP4 box check -------------------------------------------------------- */

typedef struct {
    const uint8_t *data;
    uint64_t size;
    uint32_t reads;
    uint32_t bytes;
    uint32_t fail_at;      /* 0 = never; else fail read number N */
} membuf_t;

static int mem_read(void *ctx, uint64_t off, void *buf, uint32_t len)
{
    membuf_t *m = (membuf_t *)ctx;
    m->reads++;
    m->bytes += len;
    if (m->fail_at != 0 && m->reads == m->fail_at) {
        return -1;
    }
    if (off + len > m->size) {
        return -1;
    }
    memcpy(buf, m->data + off, len);
    return 0;
}

static bc_mp4_result_t check_kind(mp4_kind_t kind, uint32_t size, bc_mp4_info_t *info)
{
    uint8_t *buf = mp4gen_make(size, 7, kind);
    membuf_t m = { buf, size, 0, 0, 0 };
    bc_mp4_result_t r = bc_mp4_check(mem_read, &m, size, info);
    free(buf);
    return r;
}

static void mp4_good_files(void)
{
    bc_mp4_info_t in;
    CHECK_EQ(check_kind(MP4_GOOD, 300000, &in), BC_MP4_OK);
    CHECK_EQ(in.boxes, 3);
    CHECK(in.has_ftyp && in.has_moov && in.has_mdat && in.ftyp_first);
    CHECK(!in.moov_before_mdat);
    CHECK_EQ(in.mdat_offset, 24);
    CHECK_EQ(in.moov_offset + in.moov_size, 300000);

    CHECK_EQ(check_kind(MP4_MOOV_FIRST, 300000, &in), BC_MP4_OK);
    CHECK(in.moov_before_mdat);
    CHECK_EQ(check_kind(MP4_WITH_FREE, 300000, &in), BC_MP4_OK);
    CHECK_EQ(in.boxes, 4);
    CHECK_EQ(check_kind(MP4_LARGESIZE_MDAT, 300000, &in), BC_MP4_OK);
    CHECK_EQ(in.boxes, 3);
    CHECK_EQ(check_kind(MP4_MDAT_TO_EOF, 300000, &in), BC_MP4_OK);
    CHECK_EQ(in.mdat_offset + in.mdat_size, 300000);
    CHECK_EQ(check_kind(MP4_FRAGMENTED, 300000, &in), BC_MP4_OK);
    CHECK_EQ(in.boxes, 14);
    CHECK_EQ(check_kind(MP4_GOOD, 256, NULL), BC_MP4_OK);         /* info is optional */
    CHECK_EQ(check_kind(MP4_GOOD, 65536, NULL), BC_MP4_OK);
    CHECK_EQ(check_kind(MP4_GOOD, 65537, NULL), BC_MP4_OK);       /* sizes that are not sector multiples */
    CHECK_EQ(check_kind(MP4_GOOD, 1234567, NULL), BC_MP4_OK);
}

static void mp4_broken_files(void)
{
    bc_mp4_info_t in;
    CHECK_EQ(check_kind(MP4_TRUNCATED, 300000, &in), BC_MP4_OVERRUN);
    CHECK_EQ(in.fail_offset, 300000 - 8192);
    CHECK_EQ(check_kind(MP4_TRAILING_BYTES, 300000, &in), BC_MP4_TOO_SHORT);
    CHECK_EQ(in.fail_offset, 300000 - 5);
    CHECK_EQ(check_kind(MP4_TRAILING_GARBAGE, 300000, &in), BC_MP4_BAD_TYPE);
    CHECK_EQ(check_kind(MP4_NO_MOOV, 300000, &in), BC_MP4_NO_MOOV);
    CHECK_EQ(check_kind(MP4_NO_MDAT, 300000, &in), BC_MP4_NO_MDAT);
    CHECK_EQ(check_kind(MP4_NO_FTYP, 300000, &in), BC_MP4_NO_FTYP);
    CHECK_EQ(check_kind(MP4_BAD_BOX_SIZE, 300000, &in), BC_MP4_BAD_SIZE);
    /* All zeros: a "box" of size 0 runs to the end, but its type is not printable. */
    CHECK_EQ(check_kind(MP4_ZEROS, 300000, &in), BC_MP4_BAD_TYPE);
    CHECK_EQ(in.boxes, 0);
}

static void mp4_edge_cases(void)
{
    bc_mp4_info_t in;
    uint8_t buf[64];
    membuf_t m = { buf, 0, 0, 0, 0 };

    /* Empty file. */
    CHECK_EQ(bc_mp4_check(mem_read, &m, 0, &in), BC_MP4_NO_FTYP);
    CHECK_EQ(m.reads, 0);

    /* 7 bytes cannot hold a box header. */
    memset(buf, 0, sizeof(buf));
    m.size = 7;
    CHECK_EQ(bc_mp4_check(mem_read, &m, 7, &in), BC_MP4_TOO_SHORT);

    /* A 64-bit size with too few bytes left for its header. */
    memcpy(buf, "\0\0\0\1mdat", 8);
    m.size = 12;
    CHECK_EQ(bc_mp4_check(mem_read, &m, 12, &in), BC_MP4_TOO_SHORT);

    /* A 64-bit size smaller than the 16-byte header. */
    memset(buf, 0, sizeof(buf));
    memcpy(buf, "\0\0\0\1mdat", 8);
    buf[15] = 8;
    m.size = 32;
    CHECK_EQ(bc_mp4_check(mem_read, &m, 32, &in), BC_MP4_BAD_SIZE);

    /* A huge 64-bit size. */
    memset(buf + 8, 0xFF, 8);
    CHECK_EQ(bc_mp4_check(mem_read, &m, 32, &in), BC_MP4_OVERRUN);

    /* The read callback failing. */
    uint8_t *good = mp4gen_make(100000, 1, MP4_GOOD);
    membuf_t g = { good, 100000, 0, 0, 2 };
    CHECK_EQ(bc_mp4_check(mem_read, &g, 100000, &in), BC_MP4_IO_ERROR);
    CHECK_EQ(bc_mp4_check(NULL, &g, 100000, &in), BC_MP4_IO_ERROR);

    /* Only headers are read: 3 boxes, 24 bytes. */
    g.reads = 0;
    g.bytes = 0;
    g.fail_at = 0;
    CHECK_EQ(bc_mp4_check(mem_read, &g, 100000, &in), BC_MP4_OK);
    CHECK_EQ(g.reads, 3);
    CHECK_EQ(g.bytes, 24);

    /* The file being one byte shorter or longer than its boxes say. */
    CHECK_EQ(bc_mp4_check(mem_read, &g, 99999, &in), BC_MP4_OVERRUN);
    free(good);

    /* Result names exist. */
    CHECK(strlen(bc_mp4_result_str(BC_MP4_OVERRUN)) > 0);
}

static void mp4_too_many_boxes(void)
{
    /* BC_MP4_MAX_BOXES + 1 empty 'free' boxes. */
    uint32_t n = BC_MP4_MAX_BOXES + 1;
    uint8_t *buf = (uint8_t *)malloc((size_t)n * 8);
    REQUIRE(buf != NULL);
    for (uint32_t i = 0; i < n; i++) {
        memcpy(buf + (size_t)i * 8, "\0\0\0\10free", 8);
    }
    membuf_t m = { buf, (uint64_t)n * 8, 0, 0, 0 };
    CHECK_EQ(bc_mp4_check(mem_read, &m, m.size, NULL), BC_MP4_TOO_MANY_BOXES);
    /* One fewer is walked to the end (and then lacks ftyp). */
    CHECK_EQ(bc_mp4_check(mem_read, &m, m.size - 8, NULL), BC_MP4_NO_FTYP);
    free(buf);
}

void suite_mp4(void)
{
    RUN(mp4_good_files);
    RUN(mp4_broken_files);
    RUN(mp4_edge_cases);
    RUN(mp4_too_many_boxes);
}

/* ---- volume detection on a real card ------------------------------------- */

/*
 * Sector 0 and the partition's boot sector of the 128 GB card first used with
 * the Sync Module (2026-11-21), read on the board with "sd read". Windows-style
 * FAT32 whose file-system type field is "FAT32" followed by NUL bytes, not the
 * usual space padding: the S1 spike's layout command matched the padded text and
 * reported "not recognised", while the Sync Module used the card as it was.
 * The type must come from the BPB fields, never from that text.
 */
#define CARD_SECTORS   251904000u
#define CARD_PART_LBA  32768u

static void card_mbr(uint8_t s[BC_SECTOR_SIZE])
{
    static const uint8_t entry[16] = {
        0x00, 0x0a, 0x09, 0x02, 0x0c, 0xfe, 0xff, 0xff,
        0x00, 0x80, 0x00, 0x00, 0x00, 0x40, 0x03, 0x0f
    };
    memset(s, 0, BC_SECTOR_SIZE);
    s[0x1b8] = 0x00; s[0x1b9] = 0x76; s[0x1ba] = 0x9e; s[0x1bb] = 0x53;   /* disk signature */
    memcpy(s + 0x1be, entry, sizeof(entry));
    s[510] = 0x55;
    s[511] = 0xaa;
}

static void card_vbr(uint8_t s[BC_SECTOR_SIZE])
{
    static const uint8_t head[0x5a] = {
        0xeb, 0x58, 0x90, 'M',  'S',  'W',  'I',  'N',  '4',  '.',  '1',  0x00, 0x02, 0x40, 0x32, 0x00,
        0x02, 0x00, 0x00, 0x00, 0x00, 0xf8, 0x00, 0x00, 0x3f, 0x00, 0xff, 0x00, 0x00, 0x80, 0x00, 0x00,
        0x00, 0x40, 0x03, 0x0f, 0x17, 0x78, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
        0x01, 0x00, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x01, 0x29, 0x14, 0x10, 0x04, 0x20, 'N',  'O',  ' ',  'N',  'A',  'M',  'E',  ' ',  ' ',
        ' ',  ' ',  'F',  'A',  'T',  '3',  '2',  0x00, 0x00, 0x00
    };
    memset(s, 0, BC_SECTOR_SIZE);
    memcpy(s, head, sizeof(head));
    s[510] = 0x55;
    s[511] = 0xaa;
}

static int card_read(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    uint8_t *p = (uint8_t *)buf;
    (void)ctx;
    for (uint32_t i = 0; i < count; i++, p += BC_SECTOR_SIZE) {
        if (lba + i == 0) {
            card_mbr(p);
        } else if (lba + i == CARD_PART_LBA) {
            card_vbr(p);
        } else {
            memset(p, 0, BC_SECTOR_SIZE);
        }
    }
    return 0;
}

static void volume_real_card_fat32_nul_padded_type(void)
{
    uint8_t s[BC_SECTOR_SIZE];
    bc_vbr_info_t info;

    card_vbr(s);
    CHECK(bc_vbr_parse(s, &info));
    CHECK_EQ(info.fs_type, BC_FS_FAT32);
    CHECK_EQ(info.serial, 0x20041014u);
    CHECK_EQ(info.sectors_per_cluster, 64);
    CHECK_EQ(info.fat_lba, 50);                     /* reserved sectors */
    CHECK_EQ(info.data_lba, 50 + 2 * 30743);         /* two FATs of 30743 sectors */
    CHECK_EQ(info.root_cluster, 2);
    CHECK_EQ(info.cluster_count, (251871232u - (50u + 2u * 30743u)) / 64u);

    bc_blkdev_t dev;
    bc_volume_t vol;
    memset(&dev, 0, sizeof(dev));
    dev.sector_count = CARD_SECTORS;
    dev.read = card_read;
    REQUIRE(bc_volume_probe(&dev, &vol) == BC_OK);
    CHECK_EQ(vol.scheme, BC_PT_MBR);
    CHECK_EQ(vol.part_index, 0);
    CHECK_EQ(vol.part_start, CARD_PART_LBA);
    CHECK_EQ(vol.part_sectors, 251871232u);
    CHECK_EQ(vol.vbr.fs_type, BC_FS_FAT32);
    CHECK_EQ(vol.vbr.serial, 0x20041014u);
}

void suite_volume(void)
{
    RUN(volume_real_card_fat32_nul_padded_type);
}
