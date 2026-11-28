/*
 * PC tests: live view (milestone M3). The POST /live request and answers, the video socket's
 * text messages, ack and set, the binary frame headers, the JPEG contract check, the audio
 * jitter buffer, the picture ladder and the doorbell limit.
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <string.h>

#include "bctest.h"
#include "bc_hubmsg.h"
#include "bc_live.h"

/* ---- messages --------------------------------------------------------------------------------- */

static void live_request_and_start(void)
{
    char buf[256];
    size_t n = bc_live_request_body("front", 800, 1120, 90, "contain", 15, 60, 16000, buf, sizeof(buf));
    CHECK_STR(buf, "{\"camera\":\"front\",\"video\":{\"w\":800,\"h\":1120,\"rot\":90,\"fit\":\"contain\","
                   "\"fps_max\":15,\"q\":60},\"audio\":{\"rate\":16000}}");
    CHECK_EQ(n, strlen(buf));
    n = bc_live_request_body("door", 800, 1120, 270, "", 5, 40, 16000, buf, sizeof(buf));
    CHECK_STR(buf, "{\"camera\":\"door\",\"video\":{\"w\":800,\"h\":1120,\"rot\":270,\"fit\":\"contain\","
                   "\"fps_max\":5,\"q\":40},\"audio\":{\"rate\":16000}}");
    CHECK_EQ(bc_live_request_body("front", 800, 1120, 90, "cover", 15, 60, 16000, buf, 30), 0);
    CHECK_STR(buf, "");

    bc_live_start_t s;
    const char *ok = "{\"sid\":\"lv_01J\",\"camera\":\"front\",\"state\":\"starting\",\"cap_s\":300,"
                     "\"video_ws\":\"/api/v1/live/lv_01J/video\",\"audio_ws\":\"/api/v1/live/lv_01J/audio\"}";
    REQUIRE(bc_live_parse_start(ok, strlen(ok), &s) == BC_OK);
    CHECK_STR(s.sid, "lv_01J");
    CHECK_STR(s.camera, "front");
    CHECK_STR(s.state, "starting");
    CHECK_EQ(s.cap_s, 300);
    CHECK_STR(s.video_ws, "/api/v1/live/lv_01J/video");
    CHECK_STR(s.audio_ws, "/api/v1/live/lv_01J/audio");

    /* members in any order, unknown members, no audio socket */
    const char *noaudio = "{\"video_ws\":\"/v\",\"extra\":{\"a\":[1,2]},\"sid\":\"s\",\"audio_ws\":null}";
    REQUIRE(bc_live_parse_start(noaudio, strlen(noaudio), &s) == BC_OK);
    CHECK_STR(s.video_ws, "/v");
    CHECK_STR(s.audio_ws, "");
    CHECK_EQ(s.cap_s, 0);
    const char *relaudio = "{\"sid\":\"s\",\"video_ws\":\"/v\",\"audio_ws\":\"ws://elsewhere/a\"}";
    REQUIRE(bc_live_parse_start(relaudio, strlen(relaudio), &s) == BC_OK);
    CHECK_STR(s.audio_ws, "");                     /* only paths on the hub are followed */

    const char *nosid = "{\"video_ws\":\"/v\"}";
    CHECK(bc_live_parse_start(nosid, strlen(nosid), &s) == BC_ERR_ARG);
    const char *novideo = "{\"sid\":\"s\",\"audio_ws\":\"/a\"}";
    CHECK(bc_live_parse_start(novideo, strlen(novideo), &s) == BC_ERR_ARG);
    const char *relvideo = "{\"sid\":\"s\",\"video_ws\":\"video\"}";
    CHECK(bc_live_parse_start(relvideo, strlen(relvideo), &s) == BC_ERR_ARG);
    CHECK(bc_live_parse_start("{\"sid\":", 7, &s) == BC_ERR_ARG);
    CHECK(bc_live_parse_start(NULL, 0, &s) == BC_ERR_ARG);

    /* a path too long for the field would be cut: refused rather than followed */
    char longdoc[400];
    char path[200];
    memset(path, 'a', sizeof(path) - 1);
    path[0] = '/';
    path[sizeof(path) - 1] = '\0';
    snprintf(longdoc, sizeof(longdoc), "{\"sid\":\"s\",\"video_ws\":\"%s\"}", path);
    CHECK(bc_live_parse_start(longdoc, strlen(longdoc), &s) == BC_ERR_ARG);
}

static void live_error_body(void)
{
    bc_hub_error_t e;
    const char *rest = "{\"error\":\"live_resting\",\"detail\":\"The front camera rests for 40 s\",\"retry_after_s\":40}";
    REQUIRE(bc_hub_parse_error(rest, strlen(rest), &e) == BC_OK);
    CHECK_STR(e.error, "live_resting");
    CHECK_STR(e.detail, "The front camera rests for 40 s");
    CHECK_EQ(e.retry_after_s, 40);

    const char *nulldetail = "{\"detail\":null,\"error\":\"no_camera\"}";
    REQUIRE(bc_hub_parse_error(nulldetail, strlen(nulldetail), &e) == BC_OK);
    CHECK_STR(e.error, "no_camera");
    CHECK_STR(e.detail, "");
    CHECK_EQ(e.retry_after_s, -1);

    /* FastAPI's own 422 has a list as detail: kept as no detail, the error word is required */
    const char *fastapi = "{\"detail\":[{\"loc\":[\"body\",\"camera\"],\"msg\":\"field required\"}]}";
    CHECK(bc_hub_parse_error(fastapi, strlen(fastapi), &e) == BC_ERR_ARG);
    CHECK(bc_hub_parse_error("Internal Server Error", 21, &e) == BC_ERR_ARG);
    CHECK_EQ(e.retry_after_s, -1);
}

static void live_text_messages(void)
{
    bc_live_msg_t m;
    const char *start = "{\"t\":\"live\",\"sid\":\"lv_1\",\"camera\":\"front\",\"state\":\"starting\",\"reason\":\"\","
                        "\"detail\":\"\",\"remaining_s\":null}";
    REQUIRE(bc_live_parse_msg(start, strlen(start), &m) == BC_OK);
    CHECK_STR(m.sid, "lv_1");
    CHECK_STR(m.camera, "front");
    CHECK_EQ(m.state, BC_LIVE_STARTING);
    CHECK_EQ(m.remaining_s, -1);

    const char *stream = "{\"remaining_s\":287,\"state\":\"streaming\",\"t\":\"live\",\"sid\":\"lv_1\"}";
    REQUIRE(bc_live_parse_msg(stream, strlen(stream), &m) == BC_OK);
    CHECK_EQ(m.state, BC_LIVE_STREAMING);
    CHECK_EQ(m.remaining_s, 287);

    const char *ended = "{\"t\":\"live\",\"sid\":\"lv_1\",\"state\":\"ended\",\"reason\":\"cap\","
                        "\"detail\":\"5 minutes\",\"remaining_s\":0}";
    REQUIRE(bc_live_parse_msg(ended, strlen(ended), &m) == BC_OK);
    CHECK_EQ(m.state, BC_LIVE_ENDED);
    CHECK_STR(m.reason, "cap");
    CHECK_STR(m.detail, "5 minutes");
    CHECK_EQ(m.remaining_s, 0);

    const char *err = "{\"t\":\"live\",\"sid\":\"lv_1\",\"state\":\"error\",\"reason\":\"no_video\"}";
    REQUIRE(bc_live_parse_msg(err, strlen(err), &m) == BC_OK);
    CHECK_EQ(m.state, BC_LIVE_ERROR);
    CHECK_STR(m.reason, "no_video");

    const char *odd = "{\"t\":\"live\",\"sid\":\"x\",\"state\":\"paused\",\"remaining_s\":\"12\"}";
    REQUIRE(bc_live_parse_msg(odd, strlen(odd), &m) == BC_OK);
    CHECK_EQ(m.state, BC_LIVE_UNKNOWN);
    CHECK_EQ(m.remaining_s, -1);

    const char *notlive = "{\"t\":\"still\",\"camera\":\"front\",\"etag\":\"e\"}";
    CHECK(bc_live_parse_msg(notlive, strlen(notlive), &m) == BC_ERR_ARG);
    const char *nostate = "{\"t\":\"live\",\"sid\":\"x\"}";
    CHECK(bc_live_parse_msg(nostate, strlen(nostate), &m) == BC_ERR_ARG);
    CHECK(bc_live_parse_msg("{\"t\":\"live\",", 12, &m) == BC_ERR_ARG);

    CHECK_STR(bc_live_reason_text("cap"), "Live view ended: 5-minute limit");
    CHECK_STR(bc_live_reason_text("preempted"), "Another camera on the same Sync Module was opened");
    CHECK(bc_live_reason_text("hub_stopping") != NULL);
    CHECK(bc_live_reason_text("something_new") == NULL);
    CHECK(bc_live_reason_text(NULL) == NULL);
}

static void live_ack_and_set(void)
{
    char buf[96];
    size_t n = bc_live_ack(7, 11, false, NULL, buf, sizeof(buf));
    CHECK_STR(buf, "{\"ack\":7,\"dec_ms\":11}");
    CHECK_EQ(n, strlen(buf));
    bc_live_ack(4294967295u, 0, true, "ignored", buf, sizeof(buf));
    CHECK_STR(buf, "{\"ack\":4294967295,\"dec_ms\":0,\"drop\":1}");
    bc_live_ack(9, 3, false, "wrong_size", buf, sizeof(buf));
    CHECK_STR(buf, "{\"ack\":9,\"dec_ms\":3,\"err\":\"wrong_size\"}");
    bc_live_ack(9, 3, false, "", buf, sizeof(buf));
    CHECK_STR(buf, "{\"ack\":9,\"dec_ms\":3}");
    CHECK_EQ(bc_live_ack(9, 3, false, "timeout", buf, 12), 0);

    n = bc_live_set(50, 10, buf, sizeof(buf));
    CHECK_STR(buf, "{\"t\":\"set\",\"q\":50,\"fps\":10}");
    CHECK_EQ(n, strlen(buf));
    CHECK_EQ(bc_live_set(50, 10, buf, 10), 0);
}

/* ---- frame headers ------------------------------------------------------------------------------ */

static void live_headers(void)
{
    /* struct.pack('<2sBBIIHH', b'BJ', 1, 0, 0x01020304, 1000, 800, 1120) */
    const uint8_t v[16] = { 'B', 'J', 1, 0, 0x04, 0x03, 0x02, 0x01, 0xE8, 0x03, 0, 0, 0x20, 0x03, 0x60, 0x04 };
    bc_vhdr_t h;
    REQUIRE(bc_live_parse_vhdr(v, sizeof(v), &h));
    CHECK_EQ(h.ver, 1);
    CHECK_EQ(h.flags, 0);
    CHECK_EQ(h.seq, 0x01020304);
    CHECK_EQ(h.pts_ms, 1000);
    CHECK_EQ(h.w, 800);
    CHECK_EQ(h.h, 1120);
    CHECK(!bc_live_parse_vhdr(v, 15, &h));
    uint8_t bad[16];
    memcpy(bad, v, sizeof(bad));
    bad[1] = 'K';
    CHECK(!bc_live_parse_vhdr(bad, sizeof(bad), &h));

    /* struct.pack('<BBH', 1, 0, 65535) */
    const uint8_t a[4] = { 1, 0, 0xFF, 0xFF };
    uint8_t type = 0;
    uint16_t seq = 0;
    REQUIRE(bc_live_parse_ahdr(a, sizeof(a), &type, &seq));
    CHECK_EQ(type, 1);
    CHECK_EQ(seq, 65535);
    CHECK(!bc_live_parse_ahdr(a, 3, &type, &seq));
}

/* ---- JPEG contract check ----------------------------------------------------------------------- */

static uint8_t s_jpg[BC_LIVE_JPEG_MAX + 16];

/* A minimal JPEG layout (not a decodable picture): SOI, DQT, [DRI], SOF, DHT, SOS, scan bytes,
 * EOI. Only the markers are what the check reads. */
static size_t make_jpeg(uint8_t sof_marker, unsigned w, unsigned h, uint8_t y_hv, bool with_dht, int dri,
                        size_t total)
{
    size_t p = 0;
    uint8_t *b = s_jpg;
    b[p++] = 0xFF; b[p++] = 0xD8;                              /* SOI */
    b[p++] = 0xFF; b[p++] = 0xDB; b[p++] = 0x00; b[p++] = 0x43; /* DQT, 67 bytes */
    b[p++] = 0x00;
    for (int i = 0; i < 64; i++) {
        b[p++] = 1;
    }
    if (dri >= 0) {
        b[p++] = 0xFF; b[p++] = 0xDD; b[p++] = 0x00; b[p++] = 0x04;
        b[p++] = (uint8_t)(dri >> 8); b[p++] = (uint8_t)dri;
    }
    b[p++] = 0xFF; b[p++] = sof_marker; b[p++] = 0x00; b[p++] = 17;   /* SOF, 3 components */
    b[p++] = 8;
    b[p++] = (uint8_t)(h >> 8); b[p++] = (uint8_t)h;
    b[p++] = (uint8_t)(w >> 8); b[p++] = (uint8_t)w;
    b[p++] = 3;
    b[p++] = 1; b[p++] = y_hv; b[p++] = 0;
    b[p++] = 2; b[p++] = 0x11; b[p++] = 1;
    b[p++] = 3; b[p++] = 0x11; b[p++] = 1;
    if (with_dht) {
        b[p++] = 0xFF; b[p++] = 0xC4; b[p++] = 0x00; b[p++] = 0x14;   /* DHT, 20 bytes */
        b[p++] = 0x00;
        for (int i = 0; i < 16; i++) {
            b[p++] = (uint8_t)(i == 0 ? 1 : 0);
        }
        b[p++] = 0x00;
    }
    b[p++] = 0xFF; b[p++] = 0xDA; b[p++] = 0x00; b[p++] = 0x0C;       /* SOS */
    b[p++] = 3;
    b[p++] = 1; b[p++] = 0x00;
    b[p++] = 2; b[p++] = 0x11;
    b[p++] = 3; b[p++] = 0x11;
    b[p++] = 0; b[p++] = 63; b[p++] = 0;
    while (p < total - 2) {
        b[p++] = 0x55;                                              /* entropy-coded data */
    }
    b[p++] = 0xFF; b[p++] = 0xD9;                                  /* EOI */
    return p;
}

static void live_jpeg_check(void)
{
    size_t n = make_jpeg(0xC0, 800, 1120, 0x22, true, -1, 4000);
    CHECK(bc_live_jpeg_check(s_jpg, n, 800, 1120) == NULL);
    n = make_jpeg(0xC0, 800, 1120, 0x22, true, 0, 4000);            /* DRI present but 0: no restarts */
    CHECK(bc_live_jpeg_check(s_jpg, n, 800, 1120) == NULL);
    n = make_jpeg(0xC0, 800, 1120, 0x22, true, -1, BC_LIVE_JPEG_MAX);
    CHECK(bc_live_jpeg_check(s_jpg, n, 800, 1120) == NULL);         /* exactly the cap */

    n = make_jpeg(0xC0, 800, 1120, 0x22, true, -1, BC_LIVE_JPEG_MAX + 1);
    CHECK_STR(bc_live_jpeg_check(s_jpg, n, 800, 1120), "size");
    CHECK_STR(bc_live_jpeg_check(s_jpg, 100, 800, 1120), "size");
    CHECK_STR(bc_live_jpeg_check(NULL, 4000, 800, 1120), "size");
    n = make_jpeg(0xC0, 800, 1088, 0x22, true, -1, 4000);
    CHECK_STR(bc_live_jpeg_check(s_jpg, n, 800, 1120), "wrong_size");
    n = make_jpeg(0xC0, 1120, 800, 0x22, true, -1, 4000);           /* not rotated */
    CHECK_STR(bc_live_jpeg_check(s_jpg, n, 800, 1120), "wrong_size");
    n = make_jpeg(0xC0, 800, 1120, 0x11, true, -1, 4000);           /* 4:4:4 */
    CHECK_STR(bc_live_jpeg_check(s_jpg, n, 800, 1120), "not_420");
    n = make_jpeg(0xC0, 800, 1120, 0x21, true, -1, 4000);           /* 4:2:2 */
    CHECK_STR(bc_live_jpeg_check(s_jpg, n, 800, 1120), "not_420");
    n = make_jpeg(0xC2, 800, 1120, 0x22, true, -1, 4000);           /* progressive */
    CHECK_STR(bc_live_jpeg_check(s_jpg, n, 800, 1120), "not_baseline");
    n = make_jpeg(0xC1, 800, 1120, 0x22, true, -1, 4000);           /* extended sequential */
    CHECK_STR(bc_live_jpeg_check(s_jpg, n, 800, 1120), "not_baseline");
    n = make_jpeg(0xC0, 800, 1120, 0x22, false, -1, 4000);
    CHECK_STR(bc_live_jpeg_check(s_jpg, n, 800, 1120), "no_huffman_tables");
    n = make_jpeg(0xC0, 800, 1120, 0x22, true, 16, 4000);
    CHECK_STR(bc_live_jpeg_check(s_jpg, n, 800, 1120), "restart_interval");

    n = make_jpeg(0xC0, 800, 1120, 0x22, true, -1, 4000);
    s_jpg[n - 1] = 0x00;
    CHECK_STR(bc_live_jpeg_check(s_jpg, n, 800, 1120), "no_eoi");
    s_jpg[n - 1] = 0xD9;
    s_jpg[0] = 0x00;
    CHECK_STR(bc_live_jpeg_check(s_jpg, n, 800, 1120), "no_soi");
    s_jpg[0] = 0xFF;
    s_jpg[2] = 0x12;                                                /* garbage where a marker belongs */
    CHECK_STR(bc_live_jpeg_check(s_jpg, n, 800, 1120), "marker");
    s_jpg[2] = 0xFF;
    s_jpg[4] = 0x7F;                                                /* DQT length past the end */
    CHECK_STR(bc_live_jpeg_check(s_jpg, n, 800, 1120), "segment");
    s_jpg[4] = 0x00;
    CHECK(s_jpg[71] == 0xFF && s_jpg[72] == 0xC0);                  /* SOF0 right after the 69-byte DQT */
    s_jpg[75] = 9;                                                  /* its precision byte */
    CHECK_STR(bc_live_jpeg_check(s_jpg, n, 800, 1120), "precision");
}

/* ---- jitter buffer ---------------------------------------------------------------------------- */

static uint8_t s_mem[16 * BC_LIVE_PCM_BYTES];

static void frame_of(uint8_t *f, uint16_t seq)
{
    memset(f, (int)(seq & 0xFF), BC_LIVE_PCM_BYTES);
}

static void live_jitter(void)
{
    bc_jitter_t j;
    uint8_t f[BC_LIVE_PCM_BYTES];
    uint8_t out[BC_LIVE_PCM_BYTES];

    CHECK(!bc_jitter_init(&j, s_mem, 16, 0, 6, 10, 2000));
    CHECK(!bc_jitter_init(&j, s_mem, 16, 3, 10, 10, 2000));
    CHECK(!bc_jitter_init(&j, s_mem, 8, 3, 6, 10, 2000));
    CHECK(!bc_jitter_init(&j, NULL, 16, 3, 6, 10, 2000));
    CHECK(!bc_jitter_pop(&j, out, 0));                              /* a failed init plays silence */
    REQUIRE(bc_jitter_init(&j, s_mem, 16, 3, 6, 10, 2000));

    /* priming: silence until 60 ms (3 frames) are there, then in order */
    bc_ms_t t = 1000;
    CHECK(!bc_jitter_pop(&j, out, t));
    frame_of(f, 1);
    bc_jitter_push(&j, 1, f, t);
    frame_of(f, 2);
    bc_jitter_push(&j, 2, f, t);
    CHECK(!bc_jitter_pop(&j, out, t));
    frame_of(f, 3);
    bc_jitter_push(&j, 3, f, t);
    CHECK_EQ(bc_jitter_level(&j), 3);
    REQUIRE(bc_jitter_pop(&j, out, t));
    CHECK_EQ(out[0], 1);
    CHECK_EQ(out[BC_LIVE_PCM_BYTES - 1], 1);
    REQUIRE(bc_jitter_pop(&j, out, t));
    CHECK_EQ(out[0], 2);
    REQUIRE(bc_jitter_pop(&j, out, t));
    CHECK_EQ(out[0], 3);
    CHECK_EQ(j.silence, 2);
    CHECK_EQ(j.underruns, 0);

    /* underrun: silence, and playing resumes only after 3 frames again */
    CHECK(!bc_jitter_pop(&j, out, t));
    CHECK_EQ(j.underruns, 1);
    frame_of(f, 4);
    bc_jitter_push(&j, 4, f, t);
    CHECK(!bc_jitter_pop(&j, out, t));
    CHECK_EQ(j.underruns, 1);                                       /* priming, not another underrun */
    frame_of(f, 5);
    bc_jitter_push(&j, 5, f, t);
    frame_of(f, 6);
    bc_jitter_push(&j, 6, f, t);
    REQUIRE(bc_jitter_pop(&j, out, t));
    CHECK_EQ(out[0], 4);

    /* late and repeated frames are dropped; holes are counted */
    bc_jitter_push(&j, 6, f, t);
    bc_jitter_push(&j, 2, f, t);
    CHECK_EQ(j.dropped_late, 2);
    frame_of(f, 9);
    bc_jitter_push(&j, 9, f, t);
    CHECK_EQ(j.gaps, 2);
    CHECK_EQ(bc_jitter_level(&j), 3);

    /* above 200 ms (10 frames) the oldest goes */
    bc_jitter_reset(&j);
    for (uint16_t s = 100; s < 112; s++) {
        frame_of(f, s);
        bc_jitter_push(&j, s, f, t);
    }
    CHECK_EQ(bc_jitter_level(&j), 10);
    CHECK_EQ(j.dropped_full, 2);
    REQUIRE(bc_jitter_pop(&j, out, t));
    CHECK_EQ(out[0], 102);

    /* above 120 ms (6 frames) for 2 s: one frame trimmed, then again 2 s later */
    bc_jitter_reset(&j);
    for (uint16_t s = 200; s < 209; s++) {
        frame_of(f, s);
        bc_jitter_push(&j, s, f, t);
    }
    uint16_t next = 209;
    t = 5000;
    REQUIRE(bc_jitter_pop(&j, out, t));                             /* 9 -> 8, timer starts */
    CHECK_EQ(out[0], 200);
    for (int i = 0; i < 99; i++) {                                  /* steady 20 ms in, 20 ms out */
        t += 20;
        frame_of(f, next);
        bc_jitter_push(&j, next++, f, t);
        REQUIRE(bc_jitter_pop(&j, out, t));
    }
    CHECK_EQ(j.dropped_trim, 0);                                    /* 1.98 s */
    t += 20;
    frame_of(f, next);
    bc_jitter_push(&j, next++, f, t);
    REQUIRE(bc_jitter_pop(&j, out, t));
    CHECK_EQ(j.dropped_trim, 1);
    CHECK_EQ(bc_jitter_level(&j), 7);
    unsigned lowest = bc_jitter_level(&j);
    for (int i = 0; i < 300; i++) {                                 /* 6 more seconds */
        t += 20;
        frame_of(f, next);
        bc_jitter_push(&j, next++, f, t);
        REQUIRE(bc_jitter_pop(&j, out, t));
        if (bc_jitter_level(&j) < lowest) {
            lowest = bc_jitter_level(&j);
        }
    }
    /* settles at 100-120 ms (6 frames before each pop, 5 after) and goes no lower */
    CHECK_EQ(lowest, 5);
    CHECK_EQ(j.dropped_trim, 3);
    CHECK_EQ(j.underruns, 1);

    /* seq wraps at 65535 */
    bc_jitter_reset(&j);
    frame_of(f, 0);
    bc_jitter_push(&j, 65535, f, t);
    bc_jitter_push(&j, 0, f, t);
    bc_jitter_push(&j, 1, f, t);
    CHECK_EQ(bc_jitter_level(&j), 3);
    CHECK_EQ(j.dropped_late, 2);
}

/* ---- picture ladder --------------------------------------------------------------------------- */

static void live_rate_ladder(void)
{
    bc_rate_t r;
    unsigned q, fps;
    bc_rate_init(&r, 60, 15);
    bc_rate_at(&r, 0, &q, &fps);
    CHECK_EQ(q, 60);
    CHECK_EQ(fps, 15);
    bc_rate_at(&r, 1, &q, &fps);
    CHECK_EQ(q, 50);
    CHECK_EQ(fps, 15);
    bc_rate_at(&r, 2, &q, &fps);
    CHECK_EQ(q, 40);
    CHECK_EQ(fps, 10);
    bc_rate_at(&r, 3, &q, &fps);
    CHECK_EQ(q, 30);
    CHECK_EQ(fps, 6);
    bc_rate_at(&r, 4, &q, &fps);
    CHECK_EQ(q, 30);
    CHECK_EQ(fps, 3);
    bc_rate_at(&r, 99, &q, &fps);
    CHECK_EQ(fps, 3);
    CHECK(!bc_rate_reduced(&r));

    /* too few frames: nothing to judge */
    CHECK(!bc_rate_window(&r, 1, 1, 990));
    CHECK(!bc_rate_window(&r, 1, 1, 990));
    CHECK_EQ(r.step, 0);

    /* two bad windows in a row step down; one is not enough */
    CHECK(!bc_rate_window(&r, 60, 20, 300));                        /* 25 % replaced */
    CHECK(bc_rate_window(&r, 70, 5, 900));                          /* busy 90 % */
    CHECK_EQ(r.step, 1);
    CHECK(bc_rate_reduced(&r));
    CHECK(!bc_rate_window(&r, 60, 30, 0));
    CHECK(!bc_rate_window(&r, 70, 2, 600));                         /* in between: the run restarts */
    CHECK(!bc_rate_window(&r, 60, 30, 0));
    CHECK(bc_rate_window(&r, 60, 30, 0));
    CHECK_EQ(r.step, 2);

    /* six good windows step back up, one step at a time */
    for (int i = 0; i < 5; i++) {
        CHECK(!bc_rate_window(&r, 50, 1, 400));
    }
    CHECK(bc_rate_window(&r, 50, 1, 400));
    CHECK_EQ(r.step, 1);
    for (int i = 0; i < 5; i++) {
        CHECK(!bc_rate_window(&r, 75, 0, 200));
    }
    CHECK(bc_rate_window(&r, 75, 0, 200));
    CHECK_EQ(r.step, 0);
    CHECK(!bc_rate_reduced(&r));
    for (int i = 0; i < 10; i++) {
        CHECK(!bc_rate_window(&r, 75, 0, 200));                     /* nothing above the configuration */
    }
    CHECK_EQ(r.ups, 2);
    CHECK_EQ(r.downs, 2);

    /* at the bottom it stays */
    r.step = BC_RATE_STEPS - 1;
    CHECK(!bc_rate_window(&r, 10, 10, 990));
    CHECK(!bc_rate_window(&r, 10, 10, 990));
    CHECK_EQ(r.step, BC_RATE_STEPS - 1);

    /* a modest configuration: equal steps collapse */
    bc_rate_init(&r, 40, 10);
    CHECK(!bc_rate_window(&r, 30, 30, 0));
    CHECK(bc_rate_window(&r, 30, 30, 0));
    bc_rate_at(&r, r.step, &q, &fps);
    CHECK_EQ(r.step, 3);                                            /* steps 1 and 2 ask for 40 / 10 too */
    CHECK_EQ(q, 30);
    CHECK_EQ(fps, 6);
    for (int i = 0; i < 6; i++) {
        bc_rate_window(&r, 50, 0, 100);
    }
    CHECK_EQ(r.step, 0);
    CHECK(!bc_rate_reduced(&r));

    /* out-of-range configurations are clamped */
    bc_rate_init(&r, 10, 40);
    bc_rate_at(&r, 0, &q, &fps);
    CHECK_EQ(q, 30);
    CHECK_EQ(fps, 15);
}

/* ---- doorbell limit ----------------------------------------------------------------------------- */

static void live_doorbell_limit(void)
{
    bc_live_limit_t l;

    /* A tile's session: no limit, a touch changes nothing; the countdown is the hub's. */
    bc_live_limit_open(&l, false, 60);
    bc_live_limit_picture(&l, 1000);
    CHECK_EQ(bc_live_limit_left_s(&l, 1000), -1);
    CHECK(!bc_live_limit_due(&l, 10000000));
    CHECK(!bc_live_limit_touch(&l));
    CHECK_EQ(l.touches, 0);
    CHECK_EQ(bc_live_countdown_s(290, bc_live_limit_left_s(&l, 5000)), 290);

    /* A press: the clock starts with the first frame, not with the request. */
    bc_live_limit_open(&l, true, 60);
    CHECK_EQ(bc_live_limit_left_s(&l, 0), -1);                  /* waking the camera: no picture yet */
    CHECK(!bc_live_limit_due(&l, 999999));
    bc_live_limit_picture(&l, 20000);
    bc_live_limit_picture(&l, 25000);                           /* only the first frame counts */
    CHECK_EQ(bc_live_limit_left_s(&l, 20000), 60);
    CHECK_EQ(bc_live_limit_left_s(&l, 20001), 60);              /* rounded up */
    CHECK_EQ(bc_live_limit_left_s(&l, 21000), 59);
    CHECK_EQ(bc_live_limit_left_s(&l, 79999), 1);
    CHECK(!bc_live_limit_due(&l, 79999));
    CHECK_EQ(bc_live_limit_left_s(&l, 80000), 0);
    CHECK(bc_live_limit_due(&l, 80000));
    CHECK(bc_live_limit_due(&l, 900000));

    /* The strip shows the sooner end: the doorbell's 42 s against the hub's 4:50, the hub's when it is
     * sooner, the doorbell's while the hub has not said yet. */
    CHECK_EQ(bc_live_countdown_s(290, bc_live_limit_left_s(&l, 38000)), 42);
    CHECK_EQ(bc_live_countdown_s(10, 42), 10);
    CHECK_EQ(bc_live_countdown_s(-1, 42), 42);
    CHECK_EQ(bc_live_countdown_s(-1, -1), -1);

    /* Someone touches the screen: an ordinary session from then on, to the hub's cap. */
    CHECK(bc_live_limit_touch(&l));
    CHECK(!bc_live_limit_touch(&l));                            /* once */
    CHECK_EQ(l.touches, 1);
    CHECK_EQ(bc_live_limit_left_s(&l, 30000), -1);
    CHECK(!bc_live_limit_due(&l, 900000));
    CHECK_EQ(bc_live_countdown_s(250, bc_live_limit_left_s(&l, 30000)), 250);

    /* A touch before the first frame converts it too. */
    bc_live_limit_open(&l, true, 60);
    CHECK(bc_live_limit_touch(&l));
    bc_live_limit_picture(&l, 1000);
    CHECK(!bc_live_limit_due(&l, 1000000));

    /* The limit is clamped to 15..300; 0 (not configured) is the default 60. */
    static const struct { unsigned in, want; } lim[] = { { 0, 60 }, { 1, 15 }, { 15, 15 }, { 45, 45 }, { 300, 300 }, { 301, 300 }, { 65535, 300 } };
    for (size_t i = 0; i < sizeof(lim) / sizeof(lim[0]); i++) {
        bc_live_limit_open(&l, true, lim[i].in);
        CHECK_EQ(l.limit_s, lim[i].want);
        bc_live_limit_picture(&l, 0);
        CHECK_EQ(bc_live_limit_left_s(&l, 0), (long long)lim[i].want);
        CHECK(bc_live_limit_due(&l, (bc_ms_t)lim[i].want * 1000u));
    }
}

void suite_live(void)
{
    RUN(live_request_and_start);
    RUN(live_error_body);
    RUN(live_text_messages);
    RUN(live_ack_and_set);
    RUN(live_headers);
    RUN(live_jpeg_check);
    RUN(live_jitter);
    RUN(live_rate_ladder);
    RUN(live_doorbell_limit);
}
