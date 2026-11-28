/*
 * PC tests: alerts on the display (N1b): the alert and doorbell messages (old and new shapes),
 * device.alerts in the configuration, bc_alert_decide as a table, and the synthesised chime.
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bctest.h"
#include "blink_core.h"

static bc_err_t parse(const char *text, bc_hubmsg_t *m)
{
    return bc_hubmsg_parse(text, strlen(text), m);
}

/* ---- messages --------------------------------------------------------------------------------- */

static void alert_message_old_and_new_shapes(void)
{
    bc_hubmsg_t m;

    /* what 0.2.2-m3 already accepted: no new member */
    REQUIRE(parse("{\"t\":\"alert\",\"camera\":\"front\",\"kind\":\"motion\",\"ts\":1795000000,\"event\":\"ev_01J\"}",
                  &m) == BC_OK);
    CHECK_EQ(m.type, BC_HM_ALERT);
    CHECK_STR(m.event, "ev_01J");
    CHECK_STR(m.label, "");
    CHECK_STR(m.title, "");
    CHECK_STR(m.still, "");
    CHECK_STR(m.etag, "");

    /* the shape of design 1.5 */
    const char *full =
        "{\"t\":\"alert\",\"camera\":\"front\",\"kind\":\"motion\",\"ts\":1795000000,\"event\":\"ev_01JABCDEFGHJKMNPQRSTVWXYZ0\","
        "\"label\":\"person\",\"title\":\"Person at Front door\",\"still\":\"st_01JABCDEFGHJKMNPQRSTVWXYZ0\","
        "\"etag\":\"3f2a9c\",\"rule\":\"people\"}";
    CHECK(strlen(full) < 600);
    REQUIRE(parse(full, &m) == BC_OK);
    CHECK_EQ(m.type, BC_HM_ALERT);
    CHECK_STR(m.camera, "front");
    CHECK_STR(m.kind, "motion");
    CHECK(m.ts == 1795000000u);
    CHECK_STR(m.event, "ev_01JABCDEFGHJKMNPQRSTVWXYZ0");
    CHECK_STR(m.label, "person");
    CHECK_STR(m.title, "Person at Front door");
    CHECK_STR(m.still, "st_01JABCDEFGHJKMNPQRSTVWXYZ0");
    CHECK_STR(m.etag, "3f2a9c");

    /* members in any order, unknown members of any kind skipped, null and wrong types read as absent */
    REQUIRE(parse("{\"rule\":\"r\",\"extra\":{\"a\":[1,{\"b\":null}]},\"title\":null,\"label\":7,\"still\":{\"x\":1},"
                  "\"ts\":5,\"kind\":\"motion\",\"camera\":\"door\",\"t\":\"alert\"}", &m) == BC_OK);
    CHECK_STR(m.title, "");
    CHECK_STR(m.label, "");
    CHECK_STR(m.still, "");
    CHECK_STR(m.camera, "door");

    /* kind stays required for an alert; the doorbell message keeps its shape and ignores the rest */
    CHECK(parse("{\"t\":\"alert\",\"camera\":\"front\",\"ts\":1,\"title\":\"x\"}", &m) == BC_ERR_ARG);
    CHECK(parse("{\"t\":\"alert\",\"kind\":\"motion\",\"ts\":1}", &m) == BC_ERR_ARG);
    REQUIRE(parse("{\"t\":\"doorbell\",\"camera\":\"door\",\"ts\":1795000100}", &m) == BC_OK);
    CHECK_EQ(m.type, BC_HM_DOORBELL);
    CHECK_STR(m.title, "");
    REQUIRE(parse("{\"t\":\"doorbell\",\"camera\":\"door\",\"ts\":1795000100,\"title\":\"Doorbell\",\"event\":\"e\"}",
                  &m) == BC_OK);
    CHECK_STR(m.title, "Doorbell");

    /* the parser's own limits stay as they were: a member key of 24 or more characters fails the
     * whole message (that is what old firmware does, hence the hub's short keys); 23 is fine */
    CHECK(parse("{\"t\":\"alert\",\"camera\":\"f\",\"kind\":\"motion\",\"ts\":1,\"abcdefghijklmnopqrstuvw\":1}", &m) ==
          BC_OK);
    CHECK(parse("{\"t\":\"alert\",\"camera\":\"f\",\"kind\":\"motion\",\"ts\":1,\"abcdefghijklmnopqrstuvwx\":1}", &m) ==
          BC_ERR_ARG);
    CHECK_STR(m.t, "");                                  /* and nothing half-filled is left behind */
    static const char *const keys[] = { "event", "label", "title", "still", "etag", "rule" };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        CHECK(strlen(keys[i]) < 24);
    }
}

static void alert_message_long_titles(void)
{
    bc_hubmsg_t m;
    char text[1400];
    char title[600];

    /* 96 ASCII characters (the hub's limit) fit whole */
    memset(title, 'A', 96);
    title[96] = '\0';
    snprintf(text, sizeof(text), "{\"t\":\"alert\",\"camera\":\"f\",\"kind\":\"motion\",\"ts\":1,\"title\":\"%s\"}", title);
    REQUIRE(parse(text, &m) == BC_OK);
    CHECK_EQ(strlen(m.title), 96);

    /* 96 three-byte characters = 288 bytes: read, then cut at a character boundary (BC_TITLE_MAX) */
    title[0] = '\0';
    for (int i = 0; i < 96; i++) {
        strcat(title, "\xE2\x82\xAC");                   /* euro sign */
    }
    snprintf(text, sizeof(text), "{\"t\":\"alert\",\"camera\":\"f\",\"kind\":\"motion\",\"ts\":1,\"title\":\"%s\","
                                 "\"label\":\"person\"}", title);
    REQUIRE(parse(text, &m) == BC_OK);
    CHECK_EQ(strlen(m.title), 129);
    CHECK_EQ(strlen(m.title) % 3, 0);                    /* whole characters only */
    CHECK_STR(m.label, "person");

    /* 96 four-byte characters = 384 bytes: still read, cut to 32 characters */
    title[0] = '\0';
    for (int i = 0; i < 96; i++) {
        strcat(title, "\xF0\x9F\x9A\xB6");
    }
    snprintf(text, sizeof(text), "{\"t\":\"alert\",\"camera\":\"f\",\"kind\":\"motion\",\"ts\":1,\"title\":\"%s\"}", title);
    REQUIRE(parse(text, &m) == BC_OK);
    CHECK_EQ(strlen(m.title), 128);

    /* far longer than the hub would send: that member is dropped, the message survives */
    memset(title, 'B', 580);
    title[580] = '\0';
    snprintf(text, sizeof(text), "{\"t\":\"alert\",\"camera\":\"front\",\"kind\":\"motion\",\"ts\":9,\"title\":\"%s\","
                                 "\"label\":\"animal\"}", title);
    REQUIRE(parse(text, &m) == BC_OK);
    CHECK_STR(m.title, "");
    CHECK_STR(m.label, "animal");
    CHECK_STR(m.camera, "front");
    CHECK(m.ts == 9u);

    /* escapes decode: quotes and a non-ASCII letter */
    REQUIRE(parse("{\"t\":\"alert\",\"camera\":\"f\",\"kind\":\"motion\",\"ts\":1,\"title\":\"G\\u00e4rten \\\"hinten\\\"\"}",
                  &m) == BC_OK);
    CHECK_STR(m.title, "G\xC3\xA4rten \"hinten\"");
}

static void alert_message_ota_members(void)
{
    bc_hubmsg_t m;
    char sha[65];
    memset(sha, 'a', 64);
    sha[64] = '\0';
    char text[400];
    snprintf(text, sizeof(text),
             "{\"t\":\"ota\",\"version\":\"0.3.0\",\"size\":2200000,\"url\":\"/api/v1/device/firmware/0.3.0.bin\","
             "\"sha256\":\"%s\"}", sha);
    REQUIRE(parse(text, &m) == BC_OK);
    CHECK_EQ(m.type, BC_HM_OTA);
    CHECK_STR(m.url, "/api/v1/device/firmware/0.3.0.bin");
    CHECK_STR(m.sha256, sha);
    CHECK(m.size == 2200000u);

    /* the message of today carries neither */
    REQUIRE(parse("{\"t\":\"ota\",\"version\":\"0.2.0\",\"size\":5}", &m) == BC_OK);
    CHECK_STR(m.url, "");
    CHECK_STR(m.sha256, "");
}

/* ---- configuration ---------------------------------------------------------------------------- */

static void check_alert_defaults(const bc_alertcfg_t *a)
{
    CHECK(a->banner);
    CHECK_EQ(a->banner_s, 20);
    CHECK(a->chime);
    CHECK_EQ(a->chime_volume, 45);
    CHECK(a->have_quiet);
    CHECK_EQ(a->quiet_start, 22 * 60);
    CHECK_EQ(a->quiet_end, 7 * 60);
    CHECK_EQ(a->n_cameras, 0);
    CHECK_EQ(a->ring_s, 30);
    CHECK_EQ(a->hl_s, 30);
}

static bc_err_t cfg_with_alerts(const char *alerts, bc_devcfg_t *c)
{
    char doc[1500];
    snprintf(doc, sizeof(doc), "{\"etag\":\"e\",\"system\":{},\"device\":{\"name\":\"d\",\"alerts\":%s}}", alerts);
    return bc_hubmsg_parse_config(doc, strlen(doc), c);
}

static void alert_config_defaults_and_values(void)
{
    bc_devcfg_t c;

    /* no alerts block (a hub before N1, or the cached configuration of 0.2.2) */
    const char *none = "{\"etag\":\"e\",\"system\":{},\"device\":{\"name\":\"d\"}}";
    REQUIRE(bc_hubmsg_parse_config(none, strlen(none), &c) == BC_OK);
    check_alert_defaults(&c.alerts);
    bc_alertcfg_t d;
    bc_alertcfg_default(&d);
    CHECK(memcmp(&d, &c.alerts, sizeof(d)) == 0);

    /* an empty block, null and non-objects keep the defaults too */
    static const char *const same[] = { "{}", "null", "[1]", "7", "\"x\"" };
    for (size_t i = 0; i < sizeof(same) / sizeof(same[0]); i++) {
        REQUIRE(cfg_with_alerts(same[i], &c) == BC_OK);
        check_alert_defaults(&c.alerts);
        CHECK_STR(c.name, "d");
    }

    /* a full block, members in any order, unknown members skipped */
    REQUIRE(cfg_with_alerts("{\"cameras\":[\"door\",\"front\"],\"future\":{\"a\":[1]},\"hl_s\":90,\"ring_s\":600,"
                            "\"quiet\":\"23:30-06:15\",\"chime_volume\":70,\"chime\":false,\"banner_s\":8,"
                            "\"banner\":false}", &c) == BC_OK);
    CHECK(!c.alerts.banner);
    CHECK_EQ(c.alerts.banner_s, 8);
    CHECK(!c.alerts.chime);
    CHECK_EQ(c.alerts.chime_volume, 70);
    CHECK(c.alerts.have_quiet);
    CHECK_EQ(c.alerts.quiet_start, 23 * 60 + 30);
    CHECK_EQ(c.alerts.quiet_end, 6 * 60 + 15);
    CHECK_EQ(c.alerts.n_cameras, 2);
    CHECK_STR(c.alerts.cameras[0], "door");
    CHECK_STR(c.alerts.cameras[1], "front");
    CHECK_EQ(c.alerts.ring_s, 600);
    CHECK_EQ(c.alerts.hl_s, 90);

    /* clamped */
    REQUIRE(cfg_with_alerts("{\"banner_s\":0,\"chime_volume\":500,\"ring_s\":1,\"hl_s\":99999}", &c) == BC_OK);
    CHECK_EQ(c.alerts.banner_s, 3);
    CHECK_EQ(c.alerts.chime_volume, 100);
    CHECK_EQ(c.alerts.ring_s, 5);
    CHECK_EQ(c.alerts.hl_s, 3600);
    REQUIRE(cfg_with_alerts("{\"banner_s\":100000,\"hl_s\":0}", &c) == BC_OK);
    CHECK_EQ(c.alerts.banner_s, 300);
    CHECK_EQ(c.alerts.hl_s, 5);

    /* wrong types and bad values leave the defaults, and the rest is still read */
    REQUIRE(cfg_with_alerts("{\"banner\":\"yes\",\"banner_s\":\"20\",\"chime\":1,\"chime_volume\":-5,\"ring_s\":4.5,"
                            "\"hl_s\":null,\"quiet\":\"late\",\"cameras\":\"front\"}", &c) == BC_OK);
    check_alert_defaults(&c.alerts);
    CHECK_STR(c.name, "d");
    REQUIRE(cfg_with_alerts("{\"quiet\":null,\"chime_volume\":10}", &c) == BC_OK);
    CHECK(c.alerts.have_quiet);                          /* null is not "no window" */
    CHECK_EQ(c.alerts.chime_volume, 10);

    /* quiet: "" and an empty window switch it off */
    REQUIRE(cfg_with_alerts("{\"quiet\":\"\"}", &c) == BC_OK);
    CHECK(!c.alerts.have_quiet);
    REQUIRE(cfg_with_alerts("{\"quiet\":\"07:00-07:00\"}", &c) == BC_OK);
    CHECK(!c.alerts.have_quiet);
    REQUIRE(cfg_with_alerts("{\"quiet\":\"00:00-23:59\"}", &c) == BC_OK);
    CHECK(c.alerts.have_quiet);

    /* camera list: empty, non-string elements skipped, and too many = no filter */
    REQUIRE(cfg_with_alerts("{\"cameras\":[]}", &c) == BC_OK);
    CHECK_EQ(c.alerts.n_cameras, 0);
    REQUIRE(cfg_with_alerts("{\"cameras\":[null,\"a\",5,\"\",\"b\"]}", &c) == BC_OK);
    CHECK_EQ(c.alerts.n_cameras, 2);
    CHECK_STR(c.alerts.cameras[1], "b");
    char many[400] = "{\"cameras\":[";
    for (unsigned i = 0; i < BC_ALERT_CAMS_MAX + 1; i++) {
        char one[16];
        snprintf(one, sizeof(one), "%s\"c%u\"", i ? "," : "", i);
        strcat(many, one);
    }
    strcat(many, "]}");
    REQUIRE(cfg_with_alerts(many, &c) == BC_OK);
    CHECK_EQ(c.alerts.n_cameras, 0);
    many[strlen(many) - 8] = '\0';                    /* drop the 17th: exactly the 16 kept */
    strcat(many, "]}");
    REQUIRE(cfg_with_alerts(many, &c) == BC_OK);
    CHECK_EQ(c.alerts.n_cameras, BC_ALERT_CAMS_MAX);

    /* the rest of the configuration is unchanged by the new block */
    const char *doc = "{\"etag\":\"abc\",\"version\":3,\"system\":{\"timezone\":\"Australia/Brisbane\","
                      "\"tz_posix\":\"AEST-10\"},\"device\":{\"name\":\"Hall\",\"summary_cameras\":[\"door\"],"
                      "\"alerts\":{\"banner_s\":15},\"screen\":{\"sleep\":\"23:00-06:30\",\"wake_on_motion\":true}}}";
    REQUIRE(bc_hubmsg_parse_config(doc, strlen(doc), &c) == BC_OK);
    CHECK_STR(c.name, "Hall");
    CHECK_EQ(c.n_summary, 1);
    CHECK(c.wake_on_motion);
    CHECK_STR(c.screen_sleep, "23:00-06:30");
    CHECK_EQ(c.alerts.banner_s, 15);
}

static void alert_camera_filter(void)
{
    bc_alertcfg_t a;
    bc_alertcfg_default(&a);
    CHECK(bc_alertcfg_camera_ok(&a, "front"));
    strcpy(a.cameras[0], "door");
    strcpy(a.cameras[1], "garden");
    a.n_cameras = 2;
    CHECK(bc_alertcfg_camera_ok(&a, "garden"));
    CHECK(bc_alertcfg_camera_ok(&a, "door"));
    CHECK(!bc_alertcfg_camera_ok(&a, "front"));
    CHECK(!bc_alertcfg_camera_ok(&a, ""));
}

/* ---- bc_alert_decide --------------------------------------------------------------------------- */

typedef struct {
    const char *name;
    /* configuration changes from the defaults */
    int banner, chime, quiet_on;          /* -1 keep, else 0/1 */
    /* inputs */
    bool doorbell, camera_ok;
    int64_t age_s;
    int minute;
    bool live;
    int64_t since_chime;
    bool wake_enabled;
    /* wanted */
    bool banner_w, strip_w;
    int chime_w;
    bool wake_w;
    int hl_w;
    uint32_t hl_s_w;
} decide_row_t;

static const decide_row_t rows[] = {
    /* name                        ban chi q  door   cam   age  min   live  since  wake   |  B      S      chime  wake   hl                 s */
    { "fresh camera alert, day",   -1, -1, -1, false, true,  5,  12 * 60, false, -1,  true,  true,  false, 1,     true,  BC_HL_CLIP,     30 },
    { "fresh doorbell, day",       -1, -1, -1, true,  true,  5,  12 * 60, false, -1,  true,  true,  false, 2,     true,  BC_HL_DOORBELL, 30 },
    { "age 119 s is fresh",        -1, -1, -1, false, true,  119, 12 * 60, false, -1, true,  true,  false, 1,     true,  BC_HL_CLIP,     30 },
    { "age 120 s is stale",        -1, -1, -1, false, true,  120, 12 * 60, false, -1, true,  false, false, 0,     false, BC_HL_CLIP,     30 },
    { "stale doorbell: bell only", -1, -1, -1, true,  true,  900, 12 * 60, false, -1, true,  false, false, 0,     false, BC_HL_DOORBELL, 30 },
    { "age unknown is fresh",      -1, -1, -1, false, true,  -1, 12 * 60, false, -1,  true,  true,  false, 1,     true,  BC_HL_CLIP,     30 },
    { "quiet 22:00 starts",        -1, -1, -1, false, true,  5,  22 * 60, false, -1,  true,  true,  false, 0,     true,  BC_HL_CLIP,     30 },
    { "quiet 23:30",               -1, -1, -1, false, true,  5,  23 * 60 + 30, false, -1, true, true, false, 0,   true,  BC_HL_CLIP,     30 },
    { "quiet past midnight 03:00", -1, -1, -1, true,  true,  5,  3 * 60,  false, -1,  true,  true,  false, 0,     true,  BC_HL_DOORBELL, 30 },
    { "quiet 06:59",               -1, -1, -1, false, true,  5,  6 * 60 + 59, false, -1, true, true, false, 0,    true,  BC_HL_CLIP,     30 },
    { "quiet ends 07:00",          -1, -1, -1, false, true,  5,  7 * 60,  false, -1,  true,  true,  false, 1,     true,  BC_HL_CLIP,     30 },
    { "21:59 not quiet",           -1, -1, -1, false, true,  5,  21 * 60 + 59, false, -1, true, true, false, 1,   true,  BC_HL_CLIP,     30 },
    { "no quiet window set",       -1, -1, 0,  false, true,  5,  23 * 60, false, -1,  true,  true,  false, 1,     true,  BC_HL_CLIP,     30 },
    { "clock invalid, window set", -1, -1, -1, false, true,  -1, -1,      false, -1,  true,  true,  false, 0,     true,  BC_HL_CLIP,     30 },
    { "clock invalid, no window",  -1, -1, 0,  false, true,  -1, -1,      false, -1,  true,  true,  false, 1,     true,  BC_HL_CLIP,     30 },
    { "chime 29 s ago: held",      -1, -1, -1, false, true,  5,  12 * 60, false, 29,  true,  true,  false, 0,     true,  BC_HL_CLIP,     30 },
    { "chime 30 s ago: again",     -1, -1, -1, false, true,  5,  12 * 60, false, 30,  true,  true,  false, 1,     true,  BC_HL_CLIP,     30 },
    { "chime just now: held",      -1, -1, -1, true,  true,  5,  12 * 60, false, 0,   true,  true,  false, 0,     true,  BC_HL_DOORBELL, 30 },
    { "live view: strip note",     -1, -1, -1, false, true,  5,  12 * 60, true,  -1,  true,  false, true,  0,     true,  BC_HL_CLIP,     30 },
    { "clip alert 239 s: marked",  -1, -1, -1, false, true,  239, 12 * 60, false, -1, true,  false, false, 0,     false, BC_HL_CLIP,     30 },
    { "clip alert 240 s: nothing", -1, -1, -1, false, true,  240, 12 * 60, false, -1, true,  false, false, 0,     false, BC_HL_NONE,     0 },
    { "stale doorbell keeps bell", -1, -1, -1, true,  true,  900, 12 * 60, false, -1, true,  false, false, 0,     false, BC_HL_DOORBELL, 30 },
    { "live view, stale: nothing", -1, -1, -1, false, true,  200, 12 * 60, true,  -1, true,  false, false, 0,     false, BC_HL_CLIP,     30 },
    { "banner off, chime on",      0,  -1, -1, false, true,  5,  12 * 60, false, -1,  true,  false, false, 1,     true,  BC_HL_CLIP,     30 },
    { "banner off in live view",   0,  -1, -1, false, true,  5,  12 * 60, true,  -1,  true,  false, false, 0,     true,  BC_HL_CLIP,     30 },
    { "chime off, banner on",      -1, 0,  -1, false, true,  5,  12 * 60, false, -1,  true,  true,  false, 0,     true,  BC_HL_CLIP,     30 },
    { "camera not listed",         -1, -1, -1, false, false, 5,  12 * 60, false, -1,  true,  false, false, 0,     false, BC_HL_CLIP,     30 },
    { "doorbell, camera not listed", -1, -1, -1, true, false, 5, 12 * 60, false, -1,  true,  false, false, 0,     false, BC_HL_DOORBELL, 30 },
    { "wake_on_motion off",        -1, -1, -1, false, true,  5,  12 * 60, false, -1,  false, true,  false, 1,     false, BC_HL_CLIP,     30 },
};

static void alert_decide_table(void)
{
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        const decide_row_t *r = &rows[i];
        bc_alertcfg_t cfg;
        bc_alertcfg_default(&cfg);
        if (r->banner >= 0) {
            cfg.banner = r->banner != 0;
        }
        if (r->chime >= 0) {
            cfg.chime = r->chime != 0;
        }
        if (r->quiet_on == 0) {
            cfg.have_quiet = false;
        }
        bc_alert_in_t in = {
            .doorbell = r->doorbell, .camera_ok = r->camera_ok, .age_s = r->age_s, .minute_of_day = r->minute,
            .live_active = r->live, .since_chime_s = r->since_chime, .wake_enabled = r->wake_enabled,
        };
        bc_alert_out_t out;
        bc_alert_decide(&cfg, &in, &out);
        if (out.banner != r->banner_w || out.strip_note != r->strip_w || (int)out.chime != r->chime_w ||
            out.wake != r->wake_w || (int)out.highlight != r->hl_w || out.highlight_s != r->hl_s_w) {
            printf("    row \"%s\": banner %d strip %d chime %d wake %d hl %d/%u\n", r->name, out.banner,
                   out.strip_note, (int)out.chime, out.wake, (int)out.highlight, (unsigned)out.highlight_s);
        }
        CHECK_EQ(out.banner, r->banner_w);
        CHECK_EQ(out.strip_note, r->strip_w);
        CHECK_EQ(out.chime, r->chime_w);
        CHECK_EQ(out.wake, r->wake_w);
        CHECK_EQ(out.highlight, r->hl_w);
        CHECK_EQ(out.highlight_s, r->hl_s_w);
    }

    /* the durations come from the configuration */
    bc_alertcfg_t cfg;
    bc_alertcfg_default(&cfg);
    cfg.ring_s = 45;
    cfg.hl_s = 12;
    bc_alert_in_t in = { .doorbell = true, .camera_ok = true, .age_s = 1, .minute_of_day = 600, .since_chime_s = -1 };
    bc_alert_out_t out;
    bc_alert_decide(&cfg, &in, &out);
    CHECK_EQ(out.highlight_s, 45);
    in.doorbell = false;
    bc_alert_decide(&cfg, &in, &out);
    CHECK_EQ(out.highlight_s, 12);
}


/* ---- the quiet highlights ---------------------------------------------------------------------- */

static void hl_seconds_per_camera_with_fallback(void)
{
    bc_alertcfg_t cfg;
    bc_alertcfg_default(&cfg);
    CHECK_EQ(cfg.ring_s, 30);
    CHECK_EQ(cfg.hl_s, 30);

    /* no per-camera block (an older hub, a camera not in the list yet): device.alerts decides */
    bc_camera_hl_t none = { 0 };
    CHECK_EQ(bc_hl_seconds(&cfg, &none, BC_HL_DOORBELL), 30);
    CHECK_EQ(bc_hl_seconds(&cfg, NULL, BC_HL_MOTION), 30);
    cfg.ring_s = 90;
    cfg.hl_s = 45;
    CHECK_EQ(bc_hl_seconds(&cfg, NULL, BC_HL_DOORBELL), 90);
    CHECK_EQ(bc_hl_seconds(&cfg, NULL, BC_HL_MOTION), 45);
    CHECK_EQ(bc_hl_seconds(&cfg, NULL, BC_HL_CLIP), 45);
    CHECK_EQ(bc_hl_seconds(&cfg, NULL, BC_HL_NONE), 0);

    /* the camera's own seconds win, 0 = off */
    bc_camera_hl_t own = { .have = true, .bell_s = 0, .mov_s = 12, .clip_s = 300 };
    CHECK_EQ(bc_hl_seconds(&cfg, &own, BC_HL_DOORBELL), 0);
    CHECK_EQ(bc_hl_seconds(&cfg, &own, BC_HL_MOTION), 12);
    CHECK_EQ(bc_hl_seconds(&cfg, &own, BC_HL_CLIP), 300);

    /* a clip highlight needs a young clip; movement and presses have no age check */
    CHECK_EQ(bc_hl_plan(&cfg, &own, BC_HL_CLIP, 239), 300);
    CHECK_EQ(bc_hl_plan(&cfg, &own, BC_HL_CLIP, 240), 0);
    CHECK_EQ(bc_hl_plan(&cfg, &own, BC_HL_CLIP, -1), 300);
    CHECK_EQ(bc_hl_plan(&cfg, &own, BC_HL_MOTION, 9999), 12);
}

static void hl_priority_and_restart(void)
{
    const int64_t now = 100000;
    /* nothing on, or it has ended: anything goes */
    CHECK(bc_hl_wins(BC_HL_NONE, 0, BC_HL_CLIP, now));
    CHECK(bc_hl_wins(BC_HL_DOORBELL, now, BC_HL_CLIP, now));            /* ended exactly now */
    CHECK(bc_hl_wins(BC_HL_DOORBELL, now - 1, BC_HL_CLIP, now));
    /* while on: the same or stronger replaces (restart), weaker never */
    CHECK(!bc_hl_wins(BC_HL_DOORBELL, now + 1, BC_HL_MOTION, now));
    CHECK(!bc_hl_wins(BC_HL_DOORBELL, now + 1, BC_HL_CLIP, now));
    CHECK(!bc_hl_wins(BC_HL_MOTION, now + 1, BC_HL_CLIP, now));
    CHECK(bc_hl_wins(BC_HL_DOORBELL, now + 1, BC_HL_DOORBELL, now));
    CHECK(bc_hl_wins(BC_HL_MOTION, now + 1, BC_HL_MOTION, now));
    CHECK(bc_hl_wins(BC_HL_CLIP, now + 1, BC_HL_CLIP, now));
    CHECK(bc_hl_wins(BC_HL_MOTION, now + 1, BC_HL_DOORBELL, now));
    CHECK(bc_hl_wins(BC_HL_CLIP, now + 1, BC_HL_MOTION, now));
    CHECK(bc_hl_wins(BC_HL_CLIP, now + 1, BC_HL_DOORBELL, now));
    /* the order of the enum is the priority */
    CHECK_EQ((int)BC_HL_NONE + 1, (int)BC_HL_CLIP);
    CHECK_EQ((int)BC_HL_CLIP + 1, (int)BC_HL_MOTION);
    CHECK_EQ((int)BC_HL_MOTION + 1, (int)BC_HL_DOORBELL);
}

static void hl_which_events_count(void)
{
    CHECK(bc_hl_event_is_fresh_clip("motion", "clip", true));
    CHECK(!bc_hl_event_is_fresh_clip("motion", "clip", false));      /* a backlog clip */
    CHECK(!bc_hl_event_is_fresh_clip("motion", "", true));           /* a hub that does not say */
    CHECK(!bc_hl_event_is_fresh_clip("doorbell", "push", true));     /* the press recorded from push */
    CHECK(!bc_hl_event_is_fresh_clip("doorbell", "clip", true));     /* a doorbell kind clip: not this highlight */
    CHECK(!bc_hl_event_is_fresh_clip("system", "", true));
    CHECK(!bc_hl_event_is_fresh_clip(NULL, "clip", true));
}

static void hl_pill_words(void)
{
    char t[64];
    bc_hl_pill_text(BC_HL_MOTION, "", "", "now", t, sizeof(t));
    CHECK_STR(t, "Movement - now");
    bc_hl_pill_text(BC_HL_CLIP, "", "", "2 min", t, sizeof(t));
    CHECK_STR(t, "Clip - Movement");
    bc_hl_pill_text(BC_HL_CLIP, "Person", "Person at Front", "3 min", t, sizeof(t));
    CHECK_STR(t, "Person - 3 min");
    bc_hl_pill_text(BC_HL_CLIP, "", "Gate opened", "now", t, sizeof(t));
    CHECK_STR(t, "Gate opened - now");
    bc_hl_pill_text(BC_HL_DOORBELL, "Person", "x", "now", t, sizeof(t));
    CHECK_STR(t, "");                                                 /* the bell says it */
    bc_hl_pill_text(BC_HL_NONE, "", "", "now", t, sizeof(t));
    CHECK_STR(t, "");
    char small[8];
    bc_hl_pill_text(BC_HL_MOTION, "", "", "now", small, sizeof(small));
    CHECK_STR(small, "Movemen");                                      /* cut, never overruns */
}

static void hl_decide_uses_the_cameras_own_settings(void)
{
    bc_alertcfg_t cfg;
    bc_alertcfg_default(&cfg);
    bc_alert_in_t in = { .camera_ok = true, .age_s = 5, .minute_of_day = 600, .since_chime_s = -1 };
    bc_alert_out_t out;

    in.cam_hl = (bc_camera_hl_t){ .have = true, .bell_s = 77, .mov_s = 30, .clip_s = 9 };
    bc_alert_decide(&cfg, &in, &out);
    CHECK_EQ(out.highlight, BC_HL_CLIP);
    CHECK_EQ(out.highlight_s, 9);
    in.doorbell = true;
    bc_alert_decide(&cfg, &in, &out);
    CHECK_EQ(out.highlight, BC_HL_DOORBELL);
    CHECK_EQ(out.highlight_s, 77);

    /* switched off for the camera: no highlight, but the banner, chime and wake are decided as before */
    in.cam_hl = (bc_camera_hl_t){ .have = true, .bell_s = 0, .mov_s = 30, .clip_s = 0 };
    bc_alert_decide(&cfg, &in, &out);
    CHECK_EQ(out.highlight, BC_HL_NONE);
    CHECK_EQ(out.highlight_s, 0);
    CHECK(out.banner);
    CHECK_EQ(out.chime, BC_CHIME_DINGDONG);
    in.doorbell = false;
    bc_alert_decide(&cfg, &in, &out);
    CHECK_EQ(out.highlight, BC_HL_NONE);
    CHECK(out.banner);
    CHECK_EQ(out.chime, BC_CHIME_RISING);
}

static void motion_message_and_the_event_members(void)
{
    bc_hubmsg_t m;

    REQUIRE(parse("{\"t\":\"motion\",\"camera\":\"front\",\"ts\":1795000000}", &m) == BC_OK);
    CHECK_EQ(m.type, BC_HM_MOTION);
    CHECK_STR(m.camera, "front");
    CHECK(m.ts == 1795000000u);
    /* members in any order, unknown ones skipped, the 23-character key limit holds */
    REQUIRE(parse("{\"ts\":5,\"future\":{\"a\":[1]},\"camera\":\"door\",\"t\":\"motion\"}", &m) == BC_OK);
    CHECK_EQ(m.type, BC_HM_MOTION);
    CHECK(parse("{\"t\":\"motion\",\"ts\":5}", &m) == BC_ERR_ARG);            /* no camera */
    CHECK(parse("{\"t\":\"motion\",\"camera\":\"door\"}", &m) == BC_ERR_ARG);  /* no time */

    /* the event message with and without the new members */
    REQUIRE(parse("{\"t\":\"event\",\"event\":\"ev\",\"kind\":\"motion\",\"camera\":\"front\",\"ts\":1}", &m) == BC_OK);
    CHECK_STR(m.src, "");
    CHECK(!m.fresh);
    CHECK(!bc_hl_event_is_fresh_clip(m.kind, m.src, m.fresh));
    REQUIRE(parse("{\"t\":\"event\",\"event\":\"ev\",\"kind\":\"motion\",\"camera\":\"front\",\"ts\":1,\"src\":\"clip\","
                  "\"fresh\":true}", &m) == BC_OK);
    CHECK_STR(m.src, "clip");
    CHECK(m.fresh);
    CHECK(bc_hl_event_is_fresh_clip(m.kind, m.src, m.fresh));
    REQUIRE(parse("{\"t\":\"event\",\"event\":\"ev\",\"kind\":\"doorbell\",\"camera\":\"door\",\"ts\":1,\"src\":\"push\"}", &m) == BC_OK);
    CHECK_STR(m.src, "push");
    CHECK(!bc_hl_event_is_fresh_clip(m.kind, m.src, m.fresh));
    /* wrong types read as absent */
    REQUIRE(parse("{\"t\":\"event\",\"event\":\"ev\",\"kind\":\"motion\",\"camera\":\"front\",\"ts\":1,\"src\":3,\"fresh\":\"yes\"}", &m) == BC_OK);
    CHECK_STR(m.src, "");
    CHECK(!m.fresh);

    /* what an older firmware does with it: a type it does not know parses as BC_HM_UNKNOWN, not an error.
     * Here the same parser sees a made-up type, as the old table did not list "motion". */
    REQUIRE(parse("{\"t\":\"motion_from_the_future\",\"camera\":\"front\",\"ts\":1}", &m) == BC_OK);
    CHECK_EQ(m.type, BC_HM_UNKNOWN);

    /* the message the hub sends is short: all keys under 24 characters, a few dozen bytes */
    const char *worst = "{\"t\":\"motion\",\"camera\":\"cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc\",\"ts\":1795000000}";
    CHECK(strlen(worst) < 120);
    REQUIRE(parse(worst, &m) == BC_OK);
}

static void camera_hl_block(void)
{
    bc_camera_t cams[4];
    unsigned n = 0;
    const char *list =
        "{\"cameras\":["
        "{\"id\":\"door\",\"name\":\"Door\",\"type\":\"doorbell\",\"hl\":{\"bell_s\":45,\"mov_s\":30,\"clip_s\":0}},"
        "{\"id\":\"old\",\"name\":\"Old hub\"},"
        "{\"id\":\"odd\",\"name\":\"Odd\",\"hl\":{\"bell_s\":2,\"mov_s\":9999,\"clip_s\":\"x\",\"future_member\":[1]}},"
        "{\"id\":\"bad\",\"name\":\"Bad\",\"hl\":7}"
        "],\"blink\":\"ok\"}";
    REQUIRE(bc_hubmsg_parse_cameras(list, strlen(list), cams, 4, &n, NULL) == BC_OK);
    CHECK_EQ(n, 4);
    CHECK(cams[0].hl.have);
    CHECK_EQ(cams[0].hl.bell_s, 45);
    CHECK_EQ(cams[0].hl.mov_s, 30);
    CHECK_EQ(cams[0].hl.clip_s, 0);                      /* off */
    CHECK(!cams[1].hl.have);                             /* an older hub: none */
    CHECK(cams[2].hl.have);
    CHECK_EQ(cams[2].hl.bell_s, 5);                      /* 1..4 raised to 5 */
    CHECK_EQ(cams[2].hl.mov_s, 300);                     /* cut to 300 */
    CHECK_EQ(cams[2].hl.clip_s, 0);                      /* a wrong type is off, never a surprise on */
    CHECK(!cams[3].hl.have);                             /* not an object: ignored */

    /* the rest of the list is read as before when hl is present */
    CHECK_STR(cams[0].name, "Door");
    CHECK(cams[0].doorbell);
}

/* ---- chime -------------------------------------------------------------------------------------- */

static unsigned render(int pattern, int16_t *pcm, unsigned cap_frames)
{
    bc_chime_t c;
    unsigned n = 0;
    if (!bc_chime_start(&c, pattern)) {
        return 0;
    }
    while (n < cap_frames && bc_chime_next(&c, pcm + n * BC_CHIME_FRAME)) {
        n++;
    }
    return n;
}

static unsigned crossings(const int16_t *p, unsigned from, unsigned to)
{
    unsigned n = 0;
    for (unsigned i = from + 1; i < to; i++) {
        if ((p[i - 1] < 0) != (p[i] < 0)) {
            n++;
        }
    }
    return n;
}

static int peak_of(const int16_t *p, unsigned from, unsigned to)
{
    int pk = 0;
    for (unsigned i = from; i < to; i++) {
        int a = p[i] < 0 ? -p[i] : p[i];
        pk = a > pk ? a : pk;
    }
    return pk;
}

static void chime_properties(void)
{
    static int16_t a[64 * BC_CHIME_FRAME], b[64 * BC_CHIME_FRAME];
    CHECK_EQ(bc_chime_frames(1), 35);                    /* 0.7 s */
    CHECK_EQ(bc_chime_frames(2), 40);                    /* 0.8 s */
    CHECK_EQ(bc_chime_frames(0), 0);
    CHECK_EQ(bc_chime_frames(3), 0);
    CHECK_EQ(bc_chime_frames(-1), 0);

    for (int pat = 1; pat <= 2; pat++) {
        memset(a, 0x55, sizeof(a));
        unsigned n = render(pat, a, 64);
        CHECK_EQ(n, bc_chime_frames(pat));
        unsigned len = n * BC_CHIME_FRAME;

        /* loud enough, never clipping */
        int pk = peak_of(a, 0, len);
        CHECK(pk <= BC_CHIME_PEAK);
        CHECK(pk >= 15000);
        CHECK(pk < 32767);

        /* starts and ends in silence, no step at either end */
        CHECK_EQ(a[0], 0);
        CHECK_EQ(a[len - 1], 0);
        CHECK(peak_of(a, 0, 4) < 3000);
        CHECK(peak_of(a, len - 32, len) < 500);
        CHECK_EQ(peak_of(a, len - 1, len), 0);

        /* no DC offset worth the name */
        long long sum = 0;
        for (unsigned i = 0; i < len; i++) {
            sum += a[i];
        }
        CHECK(sum / (long long)len < 400 && sum / (long long)len > -400);

        /* the same bytes every time */
        memset(b, 0xAA, sizeof(b));
        CHECK_EQ(render(pat, b, 64), n);
        CHECK(memcmp(a, b, len * sizeof(int16_t)) == 0);

        /* over: silence and false, repeatedly */
        bc_chime_t c;
        int16_t f[BC_CHIME_FRAME];
        REQUIRE(bc_chime_start(&c, pat));
        for (unsigned i = 0; i < n; i++) {
            CHECK(bc_chime_next(&c, f));
        }
        memset(f, 0x7F, sizeof(f));
        CHECK(!bc_chime_next(&c, f));
        CHECK_EQ(peak_of(f, 0, BC_CHIME_FRAME), 0);
        CHECK(!bc_chime_next(&c, f));
    }

    /* an unknown pattern renders nothing */
    bc_chime_t c;
    int16_t f[BC_CHIME_FRAME];
    memset(f, 0x7F, sizeof(f));
    CHECK(!bc_chime_start(&c, 3));
    CHECK(!bc_chime_next(&c, f));
    CHECK_EQ(peak_of(f, 0, BC_CHIME_FRAME), 0);
    CHECK(!bc_chime_start(&c, 0));
    CHECK(!bc_chime_next(&c, f));
}

static void chime_notes(void)
{
    static int16_t a[64 * BC_CHIME_FRAME];

    /* pattern 1: two notes of 5600 samples; sign changes are twice the frequency x the length */
    unsigned n = render(1, a, 64);
    REQUIRE(n == 35);
    unsigned c1 = crossings(a, 200, 5400);               /* about 784 Hz */
    unsigned c2 = crossings(a, 5800, 11000);             /* about 1175 Hz */
    CHECK(c1 > 2u * 784u * 5200u / 16000u - 20 && c1 < 2u * 784u * 5200u / 16000u + 20);
    CHECK(c2 > 2u * 1175u * 5200u / 16000u - 20 && c2 < 2u * 1175u * 5200u / 16000u + 20);
    CHECK(c2 > c1);                                      /* rising */

    /* each note decays: the end of a note is far quieter than its start */
    CHECK(peak_of(a, 0, 800) > 3 * peak_of(a, 4400, 5400));
    CHECK(peak_of(a, 5600, 6400) > 3 * peak_of(a, 10000, 11000));
    /* and the second note starts from silence again */
    CHECK_EQ(a[5599], 0);
    CHECK_EQ(a[5600], 0);

    /* pattern 2: 988 Hz for 0.35 s, 784 Hz for 0.45 s */
    n = render(2, a, 64);
    REQUIRE(n == 40);
    unsigned d1 = crossings(a, 200, 5400);
    unsigned d2 = crossings(a, 5800, 12600);
    CHECK(d1 > 2u * 988u * 5200u / 16000u - 20 && d1 < 2u * 988u * 5200u / 16000u + 20);
    CHECK(d2 > 2u * 784u * 6800u / 16000u - 20 && d2 < 2u * 784u * 6800u / 16000u + 20);
    CHECK_EQ(a[5599], 0);
    CHECK_EQ(a[12799], 0);
}

void suite_alert(void)
{
    RUN(alert_message_old_and_new_shapes);
    RUN(alert_message_long_titles);
    RUN(alert_message_ota_members);
    RUN(alert_config_defaults_and_values);
    RUN(alert_camera_filter);
    RUN(alert_decide_table);
    RUN(hl_seconds_per_camera_with_fallback);
    RUN(hl_priority_and_restart);
    RUN(hl_which_events_count);
    RUN(hl_pill_words);
    RUN(hl_decide_uses_the_cameras_own_settings);
    RUN(motion_message_and_the_event_members);
    RUN(camera_hl_block);
}

void suite_chime(void)
{
    RUN(chime_properties);
    RUN(chime_notes);
}
