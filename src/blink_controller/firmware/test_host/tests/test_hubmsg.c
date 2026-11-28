/*
 * PC tests: the hub link's messages (bc_hubmsg), its timing rules (bc_hublink) and the crash
 * counter behind safe mode (bc_boot).
 * SPDX-License-Identifier: MIT
 *
 * The JSON below is what hub/blink_hub renders (FastAPI: separators (",", ":"), non-ASCII as is)
 * for the shapes in contract/device-hub.openapi.yaml and contract/ws-messages.schema.json.
 */
#include <stdlib.h>
#include <string.h>

#include "bctest.h"
#include "blink_core.h"

static bc_err_t parse(const char *text, bc_hubmsg_t *m)
{
    return bc_hubmsg_parse(text, strlen(text), m);
}

static bool wellformed(const char *text, size_t len)
{
    bc_json_t j;
    bc_json_init(&j, text, len);
    return bc_json_skip(&j) && bc_json_finish(&j);
}

/* ---- hub -> display ------------------------------------------------------------------------- */

static void hubmsg_every_type(void)
{
    bc_hubmsg_t m;

    REQUIRE(parse("{\"t\":\"hello\",\"ts\":1795000000,\"hub_version\":\"0.1.0\",\"config_etag\":\"9f3c\","
                  "\"blink\":\"not_configured\"}", &m) == BC_OK);
    CHECK_EQ(m.type, BC_HM_HELLO);
    CHECK(m.ts == 1795000000u);
    CHECK_STR(m.hub_version, "0.1.0");
    CHECK_STR(m.config_etag, "9f3c");
    CHECK_EQ(m.blink, BC_BLINK_NOT_CONFIGURED);

    REQUIRE(parse("{\"t\":\"ping\",\"ts\":1795000030}", &m) == BC_OK);
    CHECK_EQ(m.type, BC_HM_PING);

    REQUIRE(parse("{\"t\":\"still\",\"camera\":\"front\",\"etag\":\"a1b2\"}", &m) == BC_OK);
    CHECK_EQ(m.type, BC_HM_STILL);
    CHECK_STR(m.camera, "front");
    CHECK_STR(m.etag, "a1b2");

    REQUIRE(parse("{\"t\":\"event\",\"event\":\"ev_01J\",\"kind\":\"system\",\"camera\":null,\"ts\":1795000000}",
                  &m) == BC_OK);
    CHECK_EQ(m.type, BC_HM_EVENT);
    CHECK_STR(m.event, "ev_01J");
    CHECK_STR(m.kind, "system");
    CHECK_STR(m.camera, "");

    REQUIRE(parse("{\"t\":\"alert\",\"camera\":\"front\",\"kind\":\"motion\",\"ts\":1795000000,\"event\":\"ev_01J\"}",
                  &m) == BC_OK);
    CHECK_EQ(m.type, BC_HM_ALERT);
    CHECK_STR(m.kind, "motion");

    REQUIRE(parse("{\"t\":\"doorbell\",\"camera\":\"door\",\"ts\":1795000100}", &m) == BC_OK);
    CHECK_EQ(m.type, BC_HM_DOORBELL);
    CHECK_STR(m.camera, "door");

    REQUIRE(parse("{\"t\":\"config_changed\",\"etag\":\"9f3d\"}", &m) == BC_OK);
    CHECK_EQ(m.type, BC_HM_CONFIG_CHANGED);
    CHECK_STR(m.etag, "9f3d");

    REQUIRE(parse("{\"t\":\"live\",\"sid\":\"s1\",\"state\":\"ended\",\"reason\":\"\"}", &m) == BC_OK);
    CHECK_EQ(m.type, BC_HM_LIVE);
    CHECK_STR(m.live_state, "ended");

    REQUIRE(parse("{\"t\":\"blink\",\"state\":\"needs_login\"}", &m) == BC_OK);
    CHECK_EQ(m.type, BC_HM_BLINK);
    CHECK_EQ(m.blink, BC_BLINK_NEEDS_LOGIN);

    static const struct { const char *op; bc_cmd_op_t want; } ops[] = {
        { "reboot", BC_CMD_REBOOT }, { "rescan", BC_CMD_RESCAN },
        { "usb_reconnect", BC_CMD_USB_RECONNECT }, { "cleanup", BC_CMD_CLEANUP },
        { "format", BC_CMD_OTHER },
    };
    for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
        char text[96];
        snprintf(text, sizeof(text), "{\"t\":\"cmd\",\"id\":%u,\"op\":\"%s\"}", (unsigned)(7 + i), ops[i].op);
        REQUIRE(parse(text, &m) == BC_OK);
        CHECK_EQ(m.type, BC_HM_CMD);
        CHECK_EQ(m.cmd_id, 7 + i);
        CHECK_EQ(m.op, ops[i].want);
        CHECK_STR(m.op_str, ops[i].op);
    }

    REQUIRE(parse("{\"t\":\"ota\",\"version\":\"0.2.0\",\"url\":\"/api/v1/device/firmware/0.2.0.bin\","
                  "\"sha256\":\"ab\",\"size\":1726528}", &m) == BC_OK);
    CHECK_EQ(m.type, BC_HM_OTA);
    CHECK_STR(m.version, "0.2.0");
    CHECK(m.size == 1726528u);
}

static void hubmsg_tolerant_and_strict(void)
{
    bc_hubmsg_t m;

    /* Members in any order; unknown members (even nested) skipped. */
    REQUIRE(parse("{\"etag\":\"x\",\"extra\":{\"a\":[1,2,{\"b\":null}],\"c\":-1.5e3},\"camera\":\"g\\u00e4rten\","
                  "\"t\":\"still\"}", &m) == BC_OK);
    CHECK_EQ(m.type, BC_HM_STILL);
    CHECK_STR(m.camera, "g\xC3\xA4rten");

    /* A type from a newer hub is not an error. */
    REQUIRE(parse("{\"t\":\"future_thing\",\"x\":[1,{\"y\":2}]}", &m) == BC_OK);
    CHECK_EQ(m.type, BC_HM_UNKNOWN);
    CHECK_STR(m.t, "future_thing");

    /* A field of the wrong type counts as absent, without breaking the parse. */
    CHECK(parse("{\"t\":\"still\",\"camera\":7,\"etag\":\"x\"}", &m) == BC_ERR_ARG);
    CHECK(parse("{\"t\":\"ping\",\"ts\":\"soon\"}", &m) == BC_ERR_ARG);

    /* Not JSON, not an object, no type, a required member missing. */
    CHECK(parse("", &m) == BC_ERR_ARG);
    CHECK(parse("[1,2]", &m) == BC_ERR_ARG);
    CHECK(parse("{\"t\":\"still\",\"camera\":\"x\"", &m) == BC_ERR_ARG);
    CHECK(parse("{\"camera\":\"x\",\"etag\":\"y\"}", &m) == BC_ERR_ARG);
    CHECK(parse("{\"t\":\"still\",\"camera\":\"x\"}", &m) == BC_ERR_ARG);
    CHECK(parse("{\"t\":\"hello\",\"ts\":1}", &m) == BC_ERR_ARG);
    CHECK(parse("{\"t\":\"cmd\",\"op\":\"reboot\"}", &m) == BC_ERR_ARG);
    CHECK(parse("{\"t\":\"cmd\",\"id\":-1,\"op\":\"reboot\"}", &m) == BC_ERR_ARG);
    CHECK(parse("{\"t\":\"cmd\",\"id\":1.5,\"op\":\"reboot\"}", &m) == BC_ERR_ARG);
    CHECK(parse("{\"t\":\"cmd\",\"id\":4294967296,\"op\":\"reboot\"}", &m) == BC_ERR_ARG);
    CHECK(parse("{\"t\":\"cmd\",\"id\":3,\"op\":\"\"}", &m) == BC_ERR_ARG);
    CHECK(parse("{\"t\":\"ota\",\"version\":\"1\"}", &m) == BC_ERR_ARG);
    CHECK(parse("{\"t\":\"still\",\"camera\":\"x\",\"etag\":\"y\"} trailing", &m) == BC_ERR_ARG);

    /* An id longer than the display keeps is cut, not refused. */
    char text[400];
    char longid[101];
    memset(longid, 'c', 100);
    longid[100] = '\0';
    snprintf(text, sizeof(text), "{\"t\":\"still\",\"camera\":\"%s\",\"etag\":\"e\"}", longid);
    REQUIRE(parse(text, &m) == BC_OK);
    CHECK_EQ(strlen(m.camera), BC_ID_MAX - 1);

    /* A value longer than anything the display keeps is skipped: the member is then missing. */
    char huge[400];
    memset(huge, 'e', 350);
    huge[350] = '\0';
    snprintf(text, sizeof(text), "{\"t\":\"still\",\"camera\":\"c\",\"etag\":\"%s\"}", huge);
    CHECK(parse(text, &m) == BC_ERR_ARG);
}

/* ---- display -> hub ------------------------------------------------------------------------- */

static void hubmsg_builders(void)
{
    char buf[1024];
    size_t n;

    n = bc_hubmsg_cmd_result(7, false, "not supported yet", buf, sizeof(buf));
    CHECK_STR(buf, "{\"t\":\"cmd_result\",\"id\":7,\"ok\":false,\"detail\":\"not supported yet\"}");
    CHECK_EQ(n, strlen(buf));
    n = bc_hubmsg_cmd_result(8, true, NULL, buf, sizeof(buf));
    CHECK_STR(buf, "{\"t\":\"cmd_result\",\"id\":8,\"ok\":true,\"detail\":\"\"}");
    CHECK_EQ(bc_hubmsg_cmd_result(8, true, "x", buf, 20), 0);

    n = bc_hubmsg_journal("usb_reset", "host \"SM2\" left", "warn", 1795000000u, buf, sizeof(buf));
    CHECK_STR(buf, "{\"t\":\"journal\",\"code\":\"usb_reset\",\"msg\":\"host \\\"SM2\\\" left\",\"level\":\"warn\","
                   "\"ts\":1795000000}");
    CHECK(n > 0 && wellformed(buf, n));
    bc_hubmsg_journal("c", "m", "bogus", 0, buf, sizeof(buf));
    CHECK_STR(buf, "{\"t\":\"journal\",\"code\":\"c\",\"msg\":\"m\",\"level\":\"info\"}");
    bc_hubmsg_journal("c", "m", "error", 0, buf, sizeof(buf));
    CHECK(strstr(buf, "\"level\":\"error\"") != NULL);

    /* The contract's limits: code 48, msg 300, never in the middle of a character. */
    char msg[400];
    memset(msg, 'a', 299);
    memcpy(msg + 299, "\xC3\xA4tail", 7);       /* 'a' x 299, then a 2-byte character across 300 */
    n = bc_hubmsg_journal("abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz", msg, "info", 0, buf,
                          sizeof(buf));
    REQUIRE(n > 0);
    bc_json_t j;
    char key[16], val[400];
    bc_json_init(&j, buf, n);
    REQUIRE(bc_json_enter_object(&j));
    while (bc_json_next_member(&j, key, sizeof(key))) {
        if (strcmp(key, "code") == 0) {
            REQUIRE(bc_json_get_string(&j, val, sizeof(val), NULL));
            CHECK_EQ(strlen(val), 48);
        } else if (strcmp(key, "msg") == 0) {
            REQUIRE(bc_json_get_string(&j, val, sizeof(val), NULL));
            CHECK_EQ(strlen(val), 299);
        } else {
            CHECK(bc_json_skip(&j));
        }
    }
    CHECK(bc_json_finish(&j));

    /* Status: everything left out, then everything present. */
    bc_status_t s;
    bc_status_init(&s);
    n = bc_hubmsg_status(&s, buf, sizeof(buf));
    CHECK_STR(buf, "{\"t\":\"status\",\"heap\":{},\"usb\":{},\"sd\":{},\"clips\":{},\"live\":{\"active\":false}}");
    s.uptime_s = 8123;
    s.int_free = 104000;
    s.int_min = 88000;
    s.dma_largest = 30000;
    s.psram_free = 15200000;
    s.have_rssi = true;
    s.rssi = -52;
    s.usb_state = "host_idle";
    s.idle_s = 412;
    s.sd_ok = 1;
    s.sd_fs = "exfat";
    s.sd_size_mb = 61000;
    s.clips_pending = 0;
    s.clips_uploaded = 1284;
    s.clips_failed = 0;
    s.firmware = "0.1.0";
    s.safe_mode = 0;
    n = bc_hubmsg_status(&s, buf, sizeof(buf));
    CHECK_STR(buf, "{\"t\":\"status\",\"uptime\":8123,\"heap\":{\"int_free\":104000,\"int_min\":88000,"
                   "\"dma_largest\":30000,\"psram_free\":15200000},\"wifi\":{\"rssi\":-52},"
                   "\"usb\":{\"state\":\"host_idle\",\"idle_s\":412},\"sd\":{\"ok\":true,\"fs\":\"exfat\","
                   "\"size_mb\":61000},\"clips\":{\"pending\":0,\"uploaded\":1284,\"failed\":0},"
                   "\"live\":{\"active\":false},\"fw\":\"0.1.0\",\"safe_mode\":false}");
    CHECK(n > 0 && wellformed(buf, n));
    CHECK_EQ(bc_hubmsg_status(&s, buf, 64), 0);

    n = bc_hubmsg_register_body("0.1.0", "JC8012P4A1C rev v1.3", "power_on", 90, false, buf, sizeof(buf));
    CHECK_STR(buf, "{\"firmware\":\"0.1.0\",\"hardware\":\"JC8012P4A1C rev v1.3\",\"capabilities\":{\"live\":false,"
                   "\"talk\":false,\"rot\":90,\"stills\":true,\"usb_drive\":true},\"reset_reason\":\"power_on\"}");
    CHECK(n > 0 && wellformed(buf, n));
    n = bc_hubmsg_register_body("0.2.0", "JC8012P4A1C", "sw", 90, true, buf, sizeof(buf));
    CHECK_STR(buf, "{\"firmware\":\"0.2.0\",\"hardware\":\"JC8012P4A1C\",\"capabilities\":{\"live\":true,"
                   "\"talk\":false,\"rot\":90,\"stills\":true,\"usb_drive\":true},\"reset_reason\":\"sw\"}");
    CHECK(n > 0 && wellformed(buf, n));
    CHECK_EQ(bc_hubmsg_register_body("0.2.0", "JC8012P4A1C", "sw", 90, true, buf, 40), 0);

    s.live_active = true;
    n = bc_hubmsg_status(&s, buf, sizeof(buf));
    CHECK(strstr(buf, ",\"live\":{\"active\":true},") != NULL);
    CHECK(n > 0 && wellformed(buf, n));

    /* Wi-Fi link diagnostics and the amplifier. */
    s.have_rssi_window = true;
    s.rssi_min = -98;
    s.rssi_max = -93;
    s.wifi_drops = 14;
    s.wifi_down_s = 1312;
    s.wifi_ps = 1;
    s.amp_on = 0;
    n = bc_hubmsg_status(&s, buf, sizeof(buf));
    CHECK(strstr(buf, "\"wifi\":{\"rssi\":-52,\"rssi_min\":-98,\"rssi_max\":-93,\"drops\":14,\"down_s\":1312,"
                      "\"ps\":true}") != NULL);
    CHECK(strstr(buf, "\"live\":{\"active\":true,\"amp\":false}") != NULL);
    CHECK(n > 0 && wellformed(buf, n));
    /* offline figures alone still make a wifi object */
    s.have_rssi = false;
    s.have_rssi_window = false;
    s.wifi_ps = -1;
    n = bc_hubmsg_status(&s, buf, sizeof(buf));
    CHECK(strstr(buf, "\"wifi\":{\"drops\":14,\"down_s\":1312}") != NULL);
    CHECK(n > 0 && wellformed(buf, n));
}

/* ---- REST answers ---------------------------------------------------------------------------- */

static void hubmsg_register_answer(void)
{
    bc_register_ans_t a;
    const char *ok = "{\"server_time\":1795000000,\"server_time_iso\":\"2026-11-21T00:00:00Z\","
                     "\"timezone\":\"Australia/Brisbane\",\"tz_posix\":\"AEST-10\",\"config_etag\":\"9f3c\","
                     "\"events_url\":\"/api/v1/device/ws\",\"caps\":{\"snapshot\":true,\"live\":false,"
                     "\"talk\":false,\"arm\":false},\"hub_version\":\"0.1.0\",\"device_id\":\"display-1\","
                     "\"heartbeat_s\":20}";
    REQUIRE(bc_hubmsg_parse_register(ok, strlen(ok), &a) == BC_OK);
    CHECK(a.server_time == 1795000000u);
    CHECK_STR(a.timezone, "Australia/Brisbane");
    CHECK_STR(a.tz_posix, "AEST-10");
    CHECK_STR(a.config_etag, "9f3c");
    CHECK_STR(a.events_url, "/api/v1/device/ws");
    CHECK_STR(a.device_id, "display-1");
    CHECK_EQ(a.heartbeat_s, 20);
    CHECK(a.cap_snapshot && !a.cap_live && !a.cap_talk);

    const char *nohb = "{\"server_time\":1,\"config_etag\":\"e\",\"events_url\":\"/ws\"}";
    REQUIRE(bc_hubmsg_parse_register(nohb, strlen(nohb), &a) == BC_OK);
    CHECK_EQ(a.heartbeat_s, 30);
    const char *silly = "{\"server_time\":1,\"config_etag\":\"e\",\"events_url\":\"/ws\",\"heartbeat_s\":1}";
    REQUIRE(bc_hubmsg_parse_register(silly, strlen(silly), &a) == BC_OK);
    CHECK_EQ(a.heartbeat_s, 30);
    const char *noweb = "{\"server_time\":1,\"config_etag\":\"e\"}";
    CHECK(bc_hubmsg_parse_register(noweb, strlen(noweb), &a) == BC_ERR_ARG);
    CHECK(bc_hubmsg_parse_register("{\"error\":\"bad_key\"}", 19, &a) == BC_ERR_ARG);
}

static void hubmsg_config(void)
{
    bc_devcfg_t c;
    const char *doc =
        "{\"etag\":\"abc\",\"version\":3,\"system\":{\"timezone\":\"Australia/Brisbane\",\"tz_posix\":\"AEST-10\","
        "\"cameras\":[{\"id\":\"front\",\"name\":\"Front\",\"blink_name\":\"\",\"type\":\"camera\",\"order\":0,"
        "\"visible\":true}],\"snapshots\":{\"default_interval_min\":0,\"min_interval_min\":15,"
        "\"on_request_min_gap_s\":60},\"live\":{\"cap_s\":300,\"rest_s\":60,\"opens_per_hour\":40,\"linger_s\":8},"
        "\"card\":{\"keep_days\":30,\"min_free_pct\":20,\"warn_free_gb\":4.0,\"cleanup_window\":\"03:00-04:00\","
        "\"archive_backup_folder\":false},\"push_events\":false},\"device\":{\"name\":\"Hall display\","
        "\"summary_cameras\":[\"door\",\"front\"],\"live\":{\"fit\":\"contain\",\"fps_max\":15,\"quality\":60,"
        "\"auto_open_doorbell\":false},\"screen\":{\"sleep\":\"23:00-06:30\",\"wake_on_motion\":true}}}";
    REQUIRE(bc_hubmsg_parse_config(doc, strlen(doc), &c) == BC_OK);
    CHECK_STR(c.etag, "abc");
    CHECK(c.version == 3u);
    CHECK_STR(c.timezone, "Australia/Brisbane");
    CHECK_STR(c.tz_posix, "AEST-10");
    CHECK_STR(c.name, "Hall display");
    CHECK_EQ(c.n_summary, 2);
    CHECK_STR(c.summary[0], "door");
    CHECK_STR(c.summary[1], "front");
    CHECK_STR(c.screen_sleep, "23:00-06:30");
    CHECK(c.wake_on_motion);
    CHECK(!c.archive_backup);
    CHECK_STR(c.live.fit, "contain");
    CHECK_EQ(c.live.fps_max, 15);
    CHECK_EQ(c.live.quality, 60);
    CHECK(!c.live.auto_open_doorbell);
    CHECK_EQ(c.live.doorbell_s, 60);                    /* an older hub: system.live without doorbell_s */

    /* system.live.doorbell_s: how long a doorbell-opened session runs. Clamped to 15..300; a wrong
     * type, null or no live object leave 60; the rest of system.live is the hub's business. It sits
     * in the same struct as device.live, and either block may come first. */
    static const struct { const char *doc; int want; } db[] = {
        { "{\"etag\":\"e\",\"system\":{\"live\":{\"cap_s\":300,\"doorbell_s\":45}},\"device\":{}}", 45 },
        { "{\"etag\":\"e\",\"device\":{\"live\":{\"auto_open_doorbell\":true}},\"system\":{\"live\":{\"doorbell_s\":90}}}", 90 },
        { "{\"etag\":\"e\",\"system\":{\"live\":{\"doorbell_s\":5}},\"device\":{}}", 15 },
        { "{\"etag\":\"e\",\"system\":{\"live\":{\"doorbell_s\":3600}},\"device\":{}}", 300 },
        { "{\"etag\":\"e\",\"system\":{\"live\":{\"doorbell_s\":\"45\"}},\"device\":{}}", 60 },
        { "{\"etag\":\"e\",\"system\":{\"live\":{\"doorbell_s\":null}},\"device\":{}}", 60 },
        { "{\"etag\":\"e\",\"system\":{\"live\":null},\"device\":{}}", 60 },
        { "{\"etag\":\"e\",\"system\":{\"live\":[45]},\"device\":{}}", 60 },
        { "{\"etag\":\"e\",\"system\":{},\"device\":{}}", 60 },
    };
    for (size_t i = 0; i < sizeof(db) / sizeof(db[0]); i++) {
        REQUIRE(bc_hubmsg_parse_config(db[i].doc, strlen(db[i].doc), &c) == BC_OK);
        CHECK_EQ(c.live.doorbell_s, db[i].want);
    }
    CHECK(c.live.auto_open_doorbell == false);
    REQUIRE(bc_hubmsg_parse_config(db[1].doc, strlen(db[1].doc), &c) == BC_OK);
    CHECK(c.live.auto_open_doorbell);                   /* device.live still read beside it */

    /* device.live: read in any order; clamped to the contract's ranges; an unknown fit, a wrong
     * type or no live object at all leave the hub's defaults. */
    static const struct {
        const char *live;
        const char *fit;
        int fps, q;
        bool door;
    } lv[] = {
        { "{\"auto_open_doorbell\":true,\"quality\":45,\"fit\":\"cover\",\"fps_max\":8}", "cover", 8, 45, true },
        { "{\"fps_max\":0,\"quality\":10}", "contain", 1, 30, false },
        { "{\"fps_max\":60,\"quality\":100}", "contain", 15, 90, false },
        { "{\"fit\":\"stretch\",\"fps_max\":\"10\",\"quality\":null}", "contain", 15, 60, false },
        { "{\"fps_max\":-5,\"quality\":55.5}", "contain", 15, 60, false },
        { "null", "contain", 15, 60, false },
        { "[1,2]", "contain", 15, 60, false },
    };
    for (size_t i = 0; i < sizeof(lv) / sizeof(lv[0]); i++) {
        char doc3[256];
        snprintf(doc3, sizeof(doc3), "{\"etag\":\"e\",\"system\":{},\"device\":{\"live\":%s,\"name\":\"d\"}}", lv[i].live);
        REQUIRE(bc_hubmsg_parse_config(doc3, strlen(doc3), &c) == BC_OK);
        CHECK_STR(c.live.fit, lv[i].fit);
        CHECK_EQ(c.live.fps_max, lv[i].fps);
        CHECK_EQ(c.live.quality, lv[i].q);
        CHECK_EQ(c.live.auto_open_doorbell, lv[i].door);
        CHECK_STR(c.name, "d");
    }
    const char *nolive = "{\"etag\":\"e\",\"system\":{},\"device\":{}}";
    REQUIRE(bc_hubmsg_parse_config(nolive, strlen(nolive), &c) == BC_OK);
    CHECK_STR(c.live.fit, "contain");
    CHECK_EQ(c.live.fps_max, 15);
    CHECK_EQ(c.live.quality, 60);

    /* system.card.archive_backup_folder: the blink_backup/ switch. Members in any order; absent,
     * null, a wrong type or no card at all leave it off (the hub's default). */
    static const struct { const char *system; bool want; } sw[] = {
        { "{\"card\":{\"archive_backup_folder\":true}}", true },
        { "{\"card\":{\"keep_days\":30,\"archive_backup_folder\":true,\"cleanup_window\":\"03:00-04:00\"},"
          "\"push_events\":true}", true },
        { "{\"push_events\":false,\"card\":{\"archive_backup_folder\":false}}", false },
        { "{\"card\":{\"keep_days\":30}}", false },
        { "{\"card\":{\"archive_backup_folder\":\"true\"}}", false },
        { "{\"card\":{\"archive_backup_folder\":null}}", false },
        { "{\"card\":null}", false },
        { "{\"card\":[true]}", false },
        { "{}", false },
    };
    for (size_t i = 0; i < sizeof(sw) / sizeof(sw[0]); i++) {
        char doc2[256];
        snprintf(doc2, sizeof(doc2), "{\"etag\":\"e\",\"system\":%s,\"device\":{\"name\":\"d\"}}", sw[i].system);
        REQUIRE(bc_hubmsg_parse_config(doc2, strlen(doc2), &c) == BC_OK);
        CHECK_EQ(c.archive_backup, sw[i].want);
        CHECK_STR(c.name, "d");                         /* the rest of the document still read */
    }

    /* More summary cameras than kept: the first BC_SUMMARY_MAX. */
    const char *many = "{\"etag\":\"e\",\"system\":{},\"device\":{\"summary_cameras\":[\"a\",\"b\",\"c\",\"d\","
                       "\"e\",\"f\",\"g\",\"h\",\"i\",\"j\"]}}";
    REQUIRE(bc_hubmsg_parse_config(many, strlen(many), &c) == BC_OK);
    CHECK_EQ(c.n_summary, BC_SUMMARY_MAX);
    CHECK_STR(c.summary[BC_SUMMARY_MAX - 1], "h");

    const char *nodev = "{\"etag\":\"e\",\"system\":{}}";
    CHECK(bc_hubmsg_parse_config(nodev, strlen(nodev), &c) == BC_ERR_ARG);
    const char *noetag = "{\"system\":{},\"device\":{}}";
    CHECK(bc_hubmsg_parse_config(noetag, strlen(noetag), &c) == BC_ERR_ARG);
}

static const char *CAMERAS =
    "{\"cameras\":[{\"id\":\"front\",\"name\":\"Front door\",\"type\":\"camera\",\"order\":1,\"visible\":true,"
    "\"online\":true,\"battery\":\"ok\",\"last_motion\":1795000000,\"still_etag\":\"e1\",\"still_ts\":1795000001,"
    "\"still_source\":\"clip\"},{\"id\":\"door\",\"name\":\"Doorbell\",\"type\":\"doorbell\",\"order\":0,"
    "\"visible\":true,\"online\":null,\"battery\":null,\"last_motion\":null,\"still_etag\":null,\"still_ts\":null,"
    "\"still_source\":null},{\"id\":\"hidden\",\"name\":\"G\xC3\xA4rten\",\"type\":\"camera\",\"order\":2,"
    "\"visible\":false,\"online\":false,\"battery\":\"low\",\"last_motion\":null,\"still_etag\":null,"
    "\"still_ts\":null,\"still_source\":null}],\"blink\":\"ok\"}";

static void hubmsg_cameras_and_tiles(void)
{
    bc_camera_t cams[8];
    unsigned n = 0;
    bc_blink_state_t blink = BC_BLINK_UNKNOWN;

    REQUIRE(bc_hubmsg_parse_cameras(CAMERAS, strlen(CAMERAS), cams, 8, &n, &blink) == BC_OK);
    CHECK_EQ(n, 3);
    CHECK_EQ(blink, BC_BLINK_OK);
    CHECK_STR(cams[0].id, "front");
    CHECK_STR(cams[0].name, "Front door");
    CHECK(!cams[0].doorbell);
    CHECK_EQ(cams[0].online, 1);
    CHECK_EQ(cams[0].battery_low, 0);
    CHECK(cams[0].last_motion == 1795000000u);
    CHECK_STR(cams[0].still_etag, "e1");
    CHECK(cams[1].doorbell);
    CHECK_EQ(cams[1].online, -1);
    CHECK_EQ(cams[1].battery_low, -1);
    CHECK(cams[1].last_motion == 0);
    CHECK_STR(cams[1].still_etag, "");
    CHECK(!cams[2].visible);
    CHECK_EQ(cams[2].online, 0);
    CHECK_EQ(cams[2].battery_low, 1);
    CHECK_STR(cams[2].name, "G\xC3\xA4rten");

    /* Fewer slots than cameras: counted, not kept. */
    bc_camera_t two[2];
    REQUIRE(bc_hubmsg_parse_cameras(CAMERAS, strlen(CAMERAS), two, 2, &n, NULL) == BC_OK);
    CHECK_EQ(n, 3);
    CHECK_STR(two[1].id, "door");
    CHECK(bc_hubmsg_parse_cameras("{\"blink\":\"ok\"}", 14, cams, 8, &n, NULL) == BC_ERR_ARG);

    /* Tiles without summary_cameras: visible ones by order. */
    unsigned idx[BC_TILES_MAX];
    unsigned t = bc_tiles_select(cams, 3, NULL, 0, idx, BC_TILES_MAX);
    CHECK_EQ(t, 2);
    CHECK_EQ(idx[0], 1);                    /* door, order 0 */
    CHECK_EQ(idx[1], 0);                    /* front, order 1 */

    /* With summary_cameras: that order, unknown ids skipped, a hidden camera shown when named,
     * a repeat ignored. */
    static const char summary[4][BC_ID_MAX] = { "front", "nosuch", "hidden", "front" };
    t = bc_tiles_select(cams, 3, summary, 4, idx, BC_TILES_MAX);
    CHECK_EQ(t, 2);
    CHECK_EQ(idx[0], 0);
    CHECK_EQ(idx[1], 2);

    /* Six visible cameras with ties: four tiles, ties in the hub's order. */
    bc_camera_t six[6];
    memset(six, 0, sizeof(six));
    for (unsigned i = 0; i < 6; i++) {
        snprintf(six[i].id, sizeof(six[i].id), "c%u", i);
        six[i].visible = true;
        six[i].order = (i == 5) ? 0 : 1;
    }
    t = bc_tiles_select(six, 6, NULL, 0, idx, BC_TILES_MAX);
    CHECK_EQ(t, 4);
    CHECK_EQ(idx[0], 5);
    CHECK_EQ(idx[1], 0);
    CHECK_EQ(idx[2], 1);
    CHECK_EQ(idx[3], 2);
}

static void hubmsg_helpers(void)
{
    char out[16];
    bc_etag_unquote("\"9f3c\"", out, sizeof(out));
    CHECK_STR(out, "9f3c");
    bc_etag_unquote(" W/\"weak\" ", out, sizeof(out));
    CHECK_STR(out, "weak");
    bc_etag_unquote("bare", out, sizeof(out));
    CHECK_STR(out, "bare");
    bc_etag_unquote(NULL, out, sizeof(out));
    CHECK_STR(out, "");
    bc_etag_unquote("\"0123456789abcdefghij\"", out, sizeof(out));
    CHECK_STR(out, "0123456789abcde");

    char s[16];
    strcpy(s, "ab\xC3\xA4" "c");             /* a b a-umlaut c: 5 bytes */
    CHECK_EQ(bc_utf8_trunc(s, 3), 2);       /* cutting at 3 would split the umlaut */
    CHECK_STR(s, "ab");
    strcpy(s, "ab\xC3\xA4" "c");
    CHECK_EQ(bc_utf8_trunc(s, 4), 4);
    CHECK_EQ(bc_utf8_trunc(s, 10), 4);

    uint16_t a = 0, b = 0;
    REQUIRE(bc_time_window_parse("23:00-06:30", &a, &b));
    CHECK_EQ(a, 1380);
    CHECK_EQ(b, 390);
    CHECK(bc_time_in_window(a, b, 1410));
    CHECK(bc_time_in_window(a, b, 0));
    CHECK(bc_time_in_window(a, b, 389));
    CHECK(!bc_time_in_window(a, b, 390));
    CHECK(!bc_time_in_window(a, b, 720));
    REQUIRE(bc_time_window_parse("09:00-17:00", &a, &b));
    CHECK(bc_time_in_window(a, b, 540));
    CHECK(!bc_time_in_window(a, b, 1020));
    CHECK(!bc_time_in_window(600, 600, 600));
    CHECK(!bc_time_window_parse("", &a, &b));
    CHECK(!bc_time_window_parse(NULL, &a, &b));
    CHECK(!bc_time_window_parse("24:00-01:00", &a, &b));
    CHECK(!bc_time_window_parse("9:00-17:00", &a, &b));
    CHECK(!bc_time_window_parse("09:00-17:0x", &a, &b));
    CHECK(!bc_time_window_parse("09:00 17:00", &a, &b));
}

/* ---- the events channel's clock ------------------------------------------------------------------ */

static void hublink_connect_hello_status(void)
{
    bc_evlink_t l;
    bc_ms_t t = 1000;
    bc_evlink_init(&l, t);

    CHECK_EQ(bc_evlink_poll(&l, t), BC_EVA_NONE);          /* not wanted yet */
    bc_evlink_enable(&l, true);
    CHECK_EQ(bc_evlink_poll(&l, t), BC_EVA_CONNECT);
    bc_evlink_on_connecting(&l, t);
    CHECK_EQ(bc_evlink_poll(&l, t + 19999), BC_EVA_NONE);
    CHECK_EQ(bc_evlink_poll(&l, t + 20000), BC_EVA_CLOSE_STUCK);
    bc_evlink_on_closed(&l, t + 20000);
    t += 20000;
    CHECK_EQ(bc_evlink_poll(&l, t + 999), BC_EVA_NONE);     /* back-off 1 s */
    CHECK_EQ(bc_evlink_poll(&l, t + 1000), BC_EVA_CONNECT);
    t += 1000;

    /* Opened, but no hello within 10 s. */
    bc_evlink_on_connecting(&l, t);
    bc_evlink_on_open(&l, t);
    bc_evlink_on_message(&l, false, t + 5000);              /* not a hello: does not count */
    CHECK_EQ(bc_evlink_poll(&l, t + 9999), BC_EVA_NONE);
    CHECK_EQ(bc_evlink_poll(&l, t + 10000), BC_EVA_CLOSE_NO_HELLO);
    bc_evlink_on_closed(&l, t + 10000);
    t += 10000;
    CHECK_EQ(bc_evlink_poll(&l, t + 1999), BC_EVA_NONE);    /* second failure: 2 s */
    CHECK_EQ(bc_evlink_poll(&l, t + 2000), BC_EVA_CONNECT);
    t += 2000;

    /* Hello: status at once, then every heartbeat; silence closes after 120 s. */
    bc_evlink_on_connecting(&l, t);
    bc_evlink_on_open(&l, t);
    bc_evlink_on_message(&l, true, t + 100);
    CHECK_EQ(l.state, BC_EVL_UP);
    CHECK_EQ(l.backoff.failures, 0);
    CHECK_EQ(bc_evlink_poll(&l, t + 100), BC_EVA_SEND_STATUS);
    bc_evlink_status_sent(&l, t + 100);
    CHECK_EQ(bc_evlink_poll(&l, t + 30099), BC_EVA_NONE);
    CHECK_EQ(bc_evlink_poll(&l, t + 30100), BC_EVA_SEND_STATUS);
    bc_evlink_status_sent(&l, t + 30100);
    bc_evlink_on_message(&l, false, t + 60000);              /* a ping keeps it alive */
    CHECK_EQ(bc_evlink_poll(&l, t + 60100), BC_EVA_SEND_STATUS);
    bc_evlink_status_sent(&l, t + 60100);
    CHECK_EQ(bc_evlink_poll(&l, t + 179999), BC_EVA_SEND_STATUS);
    bc_evlink_status_sent(&l, t + 179999);
    CHECK_EQ(bc_evlink_poll(&l, t + 180000), BC_EVA_CLOSE_SILENT);
    bc_evlink_on_closed(&l, t + 180000);
    CHECK_EQ(l.drops, 1);
    CHECK_EQ(bc_evlink_poll(&l, t + 181000), BC_EVA_CONNECT);   /* the hello had reset the back-off */

    /* Frames after we gave up count for nothing. */
    bc_evlink_on_message(&l, true, t + 181000);
    CHECK_EQ(l.state, BC_EVL_DOWN);
}

static void hublink_backoff_and_heartbeat(void)
{
    bc_evlink_t l;
    bc_ms_t t = 0;
    static const uint32_t steps[] = { 1000, 2000, 5000, 10000, 30000, 30000 };

    bc_evlink_init(&l, t);
    bc_evlink_enable(&l, true);
    for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
        REQUIRE(bc_evlink_poll(&l, t) == BC_EVA_CONNECT);
        bc_evlink_on_connecting(&l, t);
        bc_evlink_on_closed(&l, t);                          /* refused at once */
        CHECK_EQ(bc_evlink_poll(&l, t + steps[i] - 1), BC_EVA_NONE);
        t += steps[i];
    }
    /* Disabled (Wi-Fi gone): no connects even when due. */
    bc_evlink_enable(&l, false);
    CHECK_EQ(bc_evlink_poll(&l, t + 100000), BC_EVA_NONE);

    bc_evlink_enable(&l, true);
    bc_evlink_set_heartbeat(&l, 10);
    t += 100000;
    bc_evlink_on_connecting(&l, t);
    bc_evlink_on_open(&l, t);
    bc_evlink_on_message(&l, true, t);
    bc_evlink_status_sent(&l, t);
    CHECK_EQ(bc_evlink_poll(&l, t + 9999), BC_EVA_NONE);
    CHECK_EQ(bc_evlink_poll(&l, t + 10000), BC_EVA_SEND_STATUS);
    bc_evlink_set_heartbeat(&l, 0);                           /* nonsense: back to 30 s */
    CHECK_EQ(l.heartbeat_ms, 30000);
}

static void hublink_planned_restart(void)
{
    bc_reboot_t r;
    memset(&r, 0, sizeof(r));
    CHECK(!bc_reboot_due(&r, true, 0));

    bc_reboot_request(&r, "hub cmd", 60000, 1000);
    CHECK(r.pending);
    CHECK_STR(r.reason, "hub cmd");
    CHECK(!bc_reboot_due(&r, false, 30000));                  /* the host is writing */
    CHECK(bc_reboot_due(&r, true, 30000));                    /* idle: now */
    CHECK(bc_reboot_due(&r, false, 61000));                   /* deadline passed */

    /* A second request keeps the reason, takes the sooner deadline. */
    bc_reboot_request(&r, "later one", 10000, 2000);
    CHECK_STR(r.reason, "hub cmd");
    CHECK(r.deadline == 12000);
    bc_reboot_request(&r, "x", 0, 3000);
    CHECK(r.deadline == 12000);

    /* No deadline: only when the drive allows it. */
    memset(&r, 0, sizeof(r));
    bc_reboot_request(&r, "hosted transport failure, a much longer reason than fits", 0, 0);
    CHECK_EQ(strlen(r.reason), sizeof(r.reason) - 1);
    CHECK(!bc_reboot_due(&r, false, 1000000000));
    CHECK(bc_reboot_due(&r, true, 1));
}

/* ---- safe mode ------------------------------------------------------------------------------------ */

static void boot_crash_counter(void)
{
    CHECK(bc_boot_abnormal(BC_RST_PANIC));
    CHECK(bc_boot_abnormal(BC_RST_TASK_WDT));
    CHECK(bc_boot_abnormal(BC_RST_INT_WDT));
    CHECK(bc_boot_abnormal(BC_RST_BROWNOUT));
    CHECK(!bc_boot_abnormal(BC_RST_POWERON));
    CHECK(!bc_boot_abnormal(BC_RST_SW));
    CHECK(!bc_boot_abnormal(BC_RST_USB));

    /* Three crashes in a row switch safe mode on; anything else starts over. */
    uint32_t c = 0;
    c = bc_boot_next_crash_count(c, BC_RST_PANIC);
    CHECK(!bc_boot_safe_mode(c));
    c = bc_boot_next_crash_count(c, BC_RST_TASK_WDT);
    CHECK(!bc_boot_safe_mode(c));
    c = bc_boot_next_crash_count(c, BC_RST_PANIC);
    CHECK_EQ(c, 3);
    CHECK(bc_boot_safe_mode(c));
    c = bc_boot_next_crash_count(c, BC_RST_PANIC);
    CHECK(bc_boot_safe_mode(c));
    CHECK_EQ(bc_boot_next_crash_count(c, BC_RST_POWERON), 0);
    CHECK_EQ(bc_boot_next_crash_count(c, BC_RST_SW), 0);
    CHECK_EQ(bc_boot_next_crash_count(0xFFFFu, BC_RST_PANIC), 0xFFFFu);

    CHECK(!bc_boot_should_clear(0, 1000000));
    CHECK(!bc_boot_should_clear(2, BC_BOOT_STABLE_MS - 1));
    CHECK(bc_boot_should_clear(2, BC_BOOT_STABLE_MS));

    CHECK_STR(bc_reset_name(BC_RST_POWERON), "power_on");
    CHECK_STR(bc_reset_name(BC_RST_PANIC), "panic");
    CHECK_STR(bc_reset_name((bc_reset_t)99), "unknown");
}

void suite_hubmsg(void)
{
    RUN(hubmsg_every_type);
    RUN(hubmsg_tolerant_and_strict);
    RUN(hubmsg_builders);
    RUN(hubmsg_register_answer);
    RUN(hubmsg_config);
    RUN(hubmsg_cameras_and_tiles);
    RUN(hubmsg_helpers);
}

void suite_hublink(void)
{
    RUN(hublink_connect_hello_status);
    RUN(hublink_backoff_and_heartbeat);
    RUN(hublink_planned_restart);
}

void suite_boot(void)
{
    RUN(boot_crash_counter);
}
