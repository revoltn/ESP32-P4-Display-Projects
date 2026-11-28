/*
 * PC tests: the device side of the clip protocol with the hub, byte for byte.
 * SPDX-License-Identifier: MIT
 *
 * The bodies used here are what hub/blink_hub/api_device.py sends and accepts (FastAPI renders
 * JSON with separators (",", ":") and ensure_ascii=False; Python's json.dumps default escapes
 * non-ASCII as \uXXXX, so both forms are tested).
 */
#include <stdlib.h>
#include <string.h>

#include "bctest.h"
#include "blink_core.h"

/* ---- JSON reader ---------------------------------------------------------------- */

static bool parses(const char *text)
{
    bc_json_t j;
    bc_json_init(&j, text, strlen(text));
    return bc_json_skip(&j) && bc_json_finish(&j);
}

static void json_wellformed_and_not(void)
{
    CHECK(parses("{}"));
    CHECK(parses("[]"));
    CHECK(parses(" { \"a\" : [ 1 , -2.5e+3 , true , false , null , \"x\" , { } ] } "));
    CHECK(parses("\"\\u00e4\\ud83d\\ude00\""));
    CHECK(parses("0"));
    CHECK(parses("-0.0E-0"));

    CHECK(!parses(""));
    CHECK(!parses("{"));
    CHECK(!parses("{\"a\":1,}"));            /* trailing comma */
    CHECK(!parses("[1,]"));
    CHECK(!parses("[,1]"));
    CHECK(!parses("{\"a\" 1}"));
    CHECK(!parses("{a:1}"));
    CHECK(!parses("[1 2]"));
    CHECK(!parses("01"));
    CHECK(!parses("1."));
    CHECK(!parses("tru"));
    CHECK(!parses("truex"));
    CHECK(!parses("\"abc"));
    CHECK(!parses("\"a\tb\""));             /* raw control character */
    CHECK(!parses("\"\\x\""));
    CHECK(!parses("\"\\ud83d\""));          /* lone high surrogate */
    CHECK(!parses("\"\\ude00\""));          /* lone low surrogate */
    CHECK(!parses("{} {}"));                /* two documents */
    CHECK(!parses("[[[[[[[[[[[[[[[[[[1]]]]]]]]]]]]]]]]]"));  /* deeper than BC_JSON_MAX_DEPTH */
}

static void json_values(void)
{
    bc_json_t j;
    char s[16];
    size_t len = 0;
    uint64_t v = 0;
    bool b = false;

    const char *t = "[\"a\\\"b\\\\c\\/d\\n\", \"\\u00e4\\u20ac\\ud83d\\ude00\", 18446744073709551615, true]";
    bc_json_init(&j, t, strlen(t));
    REQUIRE(bc_json_enter_array(&j));
    REQUIRE(bc_json_next_element(&j));
    CHECK(bc_json_get_string(&j, s, sizeof(s), &len));
    CHECK_STR(s, "a\"b\\c/d\n");
    CHECK_EQ(len, 8);
    REQUIRE(bc_json_next_element(&j));
    CHECK(bc_json_get_string(&j, s, sizeof(s), &len));
    CHECK_STR(s, "\xC3\xA4\xE2\x82\xAC\xF0\x9F\x98\x80");   /* UTF-8 of the three */
    REQUIRE(bc_json_next_element(&j));
    CHECK(bc_json_get_u64(&j, &v));
    CHECK(v == UINT64_MAX);
    REQUIRE(bc_json_next_element(&j));
    CHECK(bc_json_get_bool(&j, &b));
    CHECK(b);
    CHECK(!bc_json_next_element(&j));
    CHECK(bc_json_finish(&j));

    /* Integers only, no sign, no overflow. */
    static const char *bad_u64[] = { "-1", "1.5", "1e3", "18446744073709551616", "00", "\"1\"" };
    for (size_t i = 0; i < sizeof(bad_u64) / sizeof(bad_u64[0]); i++) {
        bc_json_init(&j, bad_u64[i], strlen(bad_u64[i]));
        CHECK(!bc_json_get_u64(&j, &v));
        CHECK(!bc_json_ok(&j));
    }

    /* A string that does not fit is an error, not a silent truncation. */
    bc_json_init(&j, "\"0123456789abcdef\"", 18);
    CHECK(!bc_json_get_string(&j, s, sizeof(s), NULL));
    /* The error sticks. */
    CHECK(!bc_json_skip(&j));
    /* \u0000 cannot live in a C string. */
    bc_json_init(&j, "\"a\\u0000b\"", 10);
    CHECK(!bc_json_get_string(&j, s, sizeof(s), NULL));
}

static void json_writer(void)
{
    char buf[64];
    size_t pos = 0;
    buf[0] = '\0';
    bc_json_put_string(buf, sizeof(buf), &pos, "q\"b\\s\x01\nG\xC3\xA4");
    CHECK_STR(buf, "\"q\\\"b\\\\s\\u0001\\u000aG\xC3\xA4\"");
    /* What was written reads back to the original. */
    bc_json_t j;
    char back[32];
    bc_json_init(&j, buf, pos);
    CHECK(bc_json_get_string(&j, back, sizeof(back), NULL));
    CHECK_STR(back, "q\"b\\s\x01\nG\xC3\xA4");

    /* Overflow is sticky and leaves a terminated buffer. */
    char small[8];
    pos = 0;
    bc_json_put_raw(small, sizeof(small), &pos, "1234567");
    CHECK_EQ(pos, 7);
    bc_json_put_raw(small, sizeof(small), &pos, "8");
    CHECK(pos >= sizeof(small));
    bc_json_put_raw(small, sizeof(small), &pos, "9");
    CHECK(pos >= sizeof(small));
    CHECK_STR(small, "1234567");
    pos = 0;
    bc_json_put_u64(small, sizeof(small), &pos, 0);
    CHECK_STR(small, "0");
}

void suite_json(void)
{
    RUN(json_wellformed_and_not);
    RUN(json_values);
    RUN(json_writer);
}

/* ---- the query: request and answer ---------------------------------------------------- */

static void query_request_body(void)
{
    bc_query_item_t items[3];
    char body[512];
    memset(items, 0, sizeof(items));
    strcpy(items[0].path, "blink/26-04/26-04-28/04-38-40_garage_001.mp4");
    items[0].size = 300000;
    strcpy(items[1].path, "blink/26-04/28-04-38-40_Front\"Door_12.mp4");   /* a quote in a name */
    items[1].size = 65536;
    strcpy(items[2].path, "blink/26-04/26-04-28/05-00-00_G\xC3\xA4rten_001.mp4");
    items[2].size = 4294967296ull;                                         /* beyond 32 bits */

    size_t n = bc_upload_query_json("1234ABCD", items, 3, body, sizeof(body));
    CHECK(n > 0);
    CHECK_EQ(n, strlen(body));
    CHECK_STR(body,
              "{\"volume\":\"1234ABCD\",\"clips\":["
              "{\"path\":\"blink/26-04/26-04-28/04-38-40_garage_001.mp4\",\"size\":300000},"
              "{\"path\":\"blink/26-04/28-04-38-40_Front\\\"Door_12.mp4\",\"size\":65536},"
              "{\"path\":\"blink/26-04/26-04-28/05-00-00_G\xC3\xA4rten_001.mp4\",\"size\":4294967296}]}");
    CHECK(parses(body));

    /* An empty batch is still a valid body; a buffer too small gives 0 and an empty string. */
    CHECK(bc_upload_query_json("1234ABCD", items, 0, body, sizeof(body)) > 0);
    CHECK_STR(body, "{\"volume\":\"1234ABCD\",\"clips\":[]}");
    CHECK_EQ(bc_upload_query_json("1234ABCD", items, 3, body, 100), 0);
    CHECK_STR(body, "");
}

static void query_answer_from_the_hub(void)
{
    bc_hub_reply_t r[8];
    unsigned n = 99;
    char strbuf[512];

    /* FastAPI's rendering of ClipQueryResponse. */
    const char *a = "{\"missing\":[\"blink/26-04/26-04-28/04-38-40_garage_001.mp4\"],"
                    "\"partial\":[{\"path\":\"blink/26-04/26-04-28/05-00-00_garage_001.mp4\",\"offset\":65536}],"
                    "\"rejected\":[{\"path\":\"blink/26-04/26-04-28/bad.mp4\",\"reason\":\"layout\"}]}";
    CHECK_EQ(bc_upload_parse_query_answer(a, strlen(a), r, 8, &n, strbuf, sizeof(strbuf)), BC_OK);
    REQUIRE(n == 3);
    CHECK_EQ(r[0].answer, BC_HUB_MISSING);
    CHECK_STR(r[0].path, "blink/26-04/26-04-28/04-38-40_garage_001.mp4");
    CHECK_EQ(r[1].answer, BC_HUB_PARTIAL);
    CHECK_EQ(r[1].offset, 65536);
    CHECK_STR(r[1].path, "blink/26-04/26-04-28/05-00-00_garage_001.mp4");
    CHECK_EQ(r[2].answer, BC_HUB_REJECTED);
    CHECK_STR(r[2].path, "blink/26-04/26-04-28/bad.mp4");

    /* The design's shorter answer (no "rejected"), members in another order, white space,
     * keys this version does not know, and \u escapes for a non-ASCII camera name. */
    const char *b = " { \"partial\" : [ ] , \"note\" : {\"x\":[1,2]}, \"missing\" : "
                    "[ \"blink/26-04/26-04-28/05-00-00_G\\u00e4rten_001.mp4\" ] } ";
    CHECK_EQ(bc_upload_parse_query_answer(b, strlen(b), r, 8, &n, strbuf, sizeof(strbuf)), BC_OK);
    REQUIRE(n == 1);
    CHECK_STR(r[0].path, "blink/26-04/26-04-28/05-00-00_G\xC3\xA4rten_001.mp4");

    /* Everything held: both lists present and empty. */
    const char *c = "{\"missing\":[],\"partial\":[],\"rejected\":[]}";
    CHECK_EQ(bc_upload_parse_query_answer(c, strlen(c), r, 8, &n, strbuf, sizeof(strbuf)), BC_OK);
    CHECK_EQ(n, 0);

    /* Anything else must not be taken for "all held". */
    static const char *bad[] = {
        "",
        "{}",                                                    /* nothing listed, nothing proven */
        "{\"missing\":[]}",                                      /* "partial" absent */
        "{\"partial\":[]}",
        "{\"missing\":[],\"partial\":[]",                        /* cut short */
        "{\"missing\":[\"a\"],\"partial\":[{\"path\":\"b\"}]}",  /* partial without offset */
        "{\"missing\":[\"a\"],\"partial\":[{\"offset\":5}]}",    /* partial without path */
        "{\"missing\":[1],\"partial\":[]}",
        "{\"missing\":\"a\",\"partial\":[]}",
        "{\"missing\":[],\"partial\":[{\"path\":\"b\",\"offset\":-1}]}",
        "{\"missing\":[],\"partial\":[{\"path\":\"b\",\"offset\":1.5}]}",
        "{\"detail\":\"Not authenticated\"}",                    /* an error body */
        "<html>502 Bad Gateway</html>",
        "[\"a\"]",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        n = 99;
        CHECK_EQ(bc_upload_parse_query_answer(bad[i], strlen(bad[i]), r, 8, &n, strbuf, sizeof(strbuf)),
                 BC_ERR_ARG);
        CHECK_EQ(n, 0);
    }

    /* More replies than room, or more text than room: "no space", and nothing returned. */
    CHECK_EQ(bc_upload_parse_query_answer(a, strlen(a), r, 2, &n, strbuf, sizeof(strbuf)), BC_ERR_NO_SPACE);
    CHECK_EQ(n, 0);
    CHECK_EQ(bc_upload_parse_query_answer(a, strlen(a), r, 8, &n, strbuf, 60), BC_ERR_NO_SPACE);
    CHECK_EQ(n, 0);
}

/* ---- the query applied to the table --------------------------------------------------- */

typedef struct {
    bc_clip_t clips[16];
    bc_cliptab_t tab;
} qtab_t;

static void qtab_init(qtab_t *q)
{
    bc_volume_t v;
    memset(&v, 0, sizeof(v));
    v.vbr.fs_type = BC_FS_EXFAT;
    v.vbr.serial = 0x1234ABCD;
    bc_cliptab_init(&q->tab, q->clips, 16, NULL, 0, NULL);
    bc_cliptab_reset(&q->tab, &v, 0);
}

static bc_clip_t *qtab_ready(qtab_t *q, const char *name, uint64_t size, int64_t epoch)
{
    bc_clip_t *c = bc_cliptab_add_locked(&q->tab, BC_ROOT_BLINK, 260428, BC_SM2_LAYOUT_DAY, name);
    c->state = BC_CLIP_READY;
    c->size = size;
    c->epoch_s = epoch;
    return c;
}

static void query_apply_not_listed_is_held(void)
{
    qtab_t q;
    bc_query_item_t items[8];
    bc_hub_reply_t r[8];
    char strbuf[1024];
    unsigned n;
    bc_clip_t c;

    qtab_init(&q);
    qtab_ready(&q, "01-00-00_a_001.mp4", 100000, 1);
    qtab_ready(&q, "02-00-00_a_001.mp4", 200000, 2);
    qtab_ready(&q, "03-00-00_a_001.mp4", 300000, 3);
    qtab_ready(&q, "04-00-00_a_001.mp4", 400000, 4);
    unsigned k = bc_upload_query_batch(&q.tab, items, 8);
    REQUIRE(k == 4);

    const char *a = "{\"missing\":[\"blink/26-04/26-04-28/04-00-00_a_001.mp4\","
                    "\"blink/26-04/26-04-28/99-99-99_not_asked.mp4\"],"
                    "\"partial\":[{\"path\":\"blink/26-04/26-04-28/03-00-00_a_001.mp4\",\"offset\":4096}],"
                    "\"rejected\":[{\"path\":\"blink/26-04/26-04-28/02-00-00_a_001.mp4\",\"reason\":\"in_progress\"}]}";
    REQUIRE(bc_upload_parse_query_answer(a, strlen(a), r, 8, &n, strbuf, sizeof(strbuf)) == BC_OK);
    CHECK_EQ(bc_upload_query_apply(&q.tab, items, k, r, n), 4);

    CHECK(bc_cliptab_find_path(&q.tab, "blink/26-04/26-04-28/04-00-00_a_001.mp4", &c));
    CHECK_EQ(c.state, BC_CLIP_QUEUED);
    CHECK_EQ(c.upload_offset, 0);
    CHECK(bc_cliptab_find_path(&q.tab, "blink/26-04/26-04-28/03-00-00_a_001.mp4", &c));
    CHECK_EQ(c.state, BC_CLIP_QUEUED);
    CHECK_EQ(c.upload_offset, 4096);
    CHECK(bc_cliptab_find_path(&q.tab, "blink/26-04/26-04-28/02-00-00_a_001.mp4", &c));
    CHECK_EQ(c.state, BC_CLIP_QUARANTINED);
    CHECK_EQ(c.why, BC_WHY_HUB_REFUSED);
    CHECK(bc_cliptab_find_path(&q.tab, "blink/26-04/26-04-28/01-00-00_a_001.mp4", &c));
    CHECK_EQ(c.state, BC_CLIP_DONE);                         /* not named: held */

    /* Applying the same answer twice changes nothing the second time. */
    CHECK_EQ(bc_upload_query_apply(&q.tab, items, k, r, n), 0);
}

static void query_apply_paths_compare_exactly(void)
{
    qtab_t q;
    bc_query_item_t items[2];
    bc_hub_reply_t r[2];
    char strbuf[512];
    unsigned n;
    bc_clip_t c;

    /* A camera name with UTF-8, a space, a quote and a percent sign survives the round trip
     * through the JSON writer and the hub's \u-escaped echo. */
    qtab_init(&q);
    qtab_ready(&q, "05-00-00_G\xC3\xA4rten Haus\"%_001.mp4", 100000, 1);
    REQUIRE(bc_upload_query_batch(&q.tab, items, 2) == 1);
    const char *a = "{\"missing\":[\"blink/26-04/26-04-28/05-00-00_G\\u00e4rten Haus\\\"%_001.mp4\"],\"partial\":[]}";
    REQUIRE(bc_upload_parse_query_answer(a, strlen(a), r, 2, &n, strbuf, sizeof(strbuf)) == BC_OK);
    CHECK_EQ(bc_upload_query_apply(&q.tab, items, 1, r, n), 1);
    CHECK(bc_cliptab_get(&q.tab, items[0].slot, &c));
    CHECK_EQ(c.state, BC_CLIP_QUEUED);

    /* The same path in another case is another path for this purpose: had the hub echoed
     * it altered, the clip is taken as held rather than uploaded under a second name.
     * (The hub echoes the path as received; see ingest.py query().) */
    qtab_init(&q);
    qtab_ready(&q, "05-00-00_garage_001.mp4", 100000, 1);
    REQUIRE(bc_upload_query_batch(&q.tab, items, 2) == 1);
    const char *b = "{\"missing\":[\"BLINK/26-04/26-04-28/05-00-00_garage_001.mp4\"],\"partial\":[]}";
    REQUIRE(bc_upload_parse_query_answer(b, strlen(b), r, 2, &n, strbuf, sizeof(strbuf)) == BC_OK);
    (void)bc_upload_query_apply(&q.tab, items, 1, r, n);
    CHECK(bc_cliptab_get(&q.tab, items[0].slot, &c));
    CHECK_EQ(c.state, BC_CLIP_DONE);
}

void suite_query(void)
{
    RUN(query_request_body);
    RUN(query_answer_from_the_hub);
    RUN(query_apply_not_listed_is_held);
    RUN(query_apply_paths_compare_exactly);
}

/* ---- the PUT --------------------------------------------------------------------------- */

static void put_request(void)
{
    bc_upload_job_t job;
    bc_put_headers_t h;
    char target[256];

    memset(&job, 0, sizeof(job));
    strcpy(job.path, "blink/26-04/26-04-28/04-38-40_front door_G\xC3\xA4rten#1?_001.mp4");
    job.size = 7340032;
    job.offset = 65536;

    CHECK(!bc_upload_put_headers(&job, &h));                 /* no CRC yet */
    job.crc32 = 0x0BF43926u;
    job.crc_valid = true;
    CHECK(bc_upload_put_headers(&job, &h));
    CHECK_STR(h.upload_length, "7340032");
    CHECK_STR(h.content_length, "7274496");
    CHECK_STR(h.crc32, "0bf43926");                          /* 8 digits, leading zero kept */

    /* urllib.parse.quote(path, safe="/") gives the same. */
    CHECK(bc_upload_put_target(&job, target, sizeof(target)) > 0);
    CHECK_STR(target, "/clips/blink/26-04/26-04-28/04-38-40_front%20door_G%C3%A4rten%231%3F_001.mp4?offset=65536");
    CHECK_EQ(bc_upload_put_target(&job, target, 40), 0);
    CHECK_STR(target, "");

    char enc[64];
    CHECK(bc_url_encode_path("a-b.c_d~e/F9", enc, sizeof(enc)) > 0);
    CHECK_STR(enc, "a-b.c_d~e/F9");
    CHECK(bc_url_encode_path("%+&=;", enc, sizeof(enc)) > 0);
    CHECK_STR(enc, "%25%2B%26%3D%3B");
    CHECK_EQ(bc_url_encode_path("abc", enc, 3), 0);           /* no room for the NUL */

    char hex[9];
    bc_volume_serial_str(0xA1B2C3D4u, hex);
    CHECK_STR(hex, "A1B2C3D4");                              /* matches the hub's volume pattern */
}

static void put_answers(void)
{
    bc_put_answer_t a;
    /* Bodies from ingest.py receive() / _finalise(). */
    const char *created = "{\"status\":\"created\",\"event\":\"ev_01J\",\"camera\":\"garage\",\"path\":\"clips/garage/2026/04/28/x.mp4\"}";
    CHECK(bc_upload_parse_put_answer(created, strlen(created), &a));
    CHECK(!a.has_offset);
    CHECK(!a.final);

    const char *conflict = "{\"error\":\"offset_mismatch\",\"offset\":131072}";
    CHECK(bc_upload_parse_put_answer(conflict, strlen(conflict), &a));
    CHECK(a.has_offset);
    CHECK_EQ(a.offset, 131072);
    CHECK_STR(a.error, "offset_mismatch");

    const char *final = "{\"error\":\"not_playable\",\"detail\":\"moov atom not found\",\"attempts\":3,\"final\":true}";
    CHECK(bc_upload_parse_put_answer(final, strlen(final), &a));
    CHECK(a.final);
    CHECK_EQ(bc_upload_outcome_from_http(422, &a), BC_UP_REJECTED_FINAL);
    const char *again = "{\"error\":\"crc_mismatch\",\"detail\":\"computed 1, display sent 2\",\"attempts\":1,\"final\":false}";
    CHECK(bc_upload_parse_put_answer(again, strlen(again), &a));
    CHECK(!a.final);

    const char *longerr = "{\"error\":\"an_error_name_much_longer_than_thirty_one_bytes\"}";
    CHECK(bc_upload_parse_put_answer(longerr, strlen(longerr), &a));
    CHECK_EQ(strlen(a.error), sizeof(a.error) - 1);           /* truncated, not refused */

    const char *nulloff = "{\"offset\":null,\"final\":null}";
    CHECK(bc_upload_parse_put_answer(nulloff, strlen(nulloff), &a));
    CHECK(!a.has_offset);

    CHECK(!bc_upload_parse_put_answer("", 0, &a));
    CHECK(!bc_upload_parse_put_answer("Internal Server Error", 21, &a));
    CHECK(!a.has_offset && !a.final);
}

static void link_backoff(void)
{
    bc_backoff_t b;
    bc_backoff_reset(&b);
    CHECK(bc_backoff_due(&b, 0));
    static const bc_ms_t steps[] = { 1000, 2000, 5000, 10000, 30000, 30000 };
    bc_ms_t t = 100;
    for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
        bc_backoff_fail(&b, t);
        CHECK(!bc_backoff_due(&b, t + steps[i] - 1));
        CHECK(bc_backoff_due(&b, t + steps[i]));
        t += steps[i];
    }
    bc_backoff_reset(&b);
    CHECK(bc_backoff_due(&b, t));
}

void suite_put(void)
{
    RUN(put_request);
    RUN(put_answers);
    RUN(link_backoff);
}
