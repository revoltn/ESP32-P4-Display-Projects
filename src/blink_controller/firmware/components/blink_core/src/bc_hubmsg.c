/*
 * blink_core: the hub link's messages.
 * SPDX-License-Identifier: MIT
 */
#include <string.h>

#include "bc_hubmsg.h"
#include "bc_json.h"
#include "bc_live.h"

/* ---- small helpers ---------------------------------------------------------------------- */

static bool is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

void bc_etag_unquote(const char *in, char *out, size_t out_size)
{
    if (out == NULL || out_size == 0) {
        return;
    }
    out[0] = '\0';
    if (in == NULL) {
        return;
    }
    while (is_space(*in)) {
        in++;
    }
    if (in[0] == 'W' && in[1] == '/') {
        in += 2;
    }
    size_t len = strlen(in);
    while (len > 0 && is_space(in[len - 1])) {
        len--;
    }
    if (len >= 2 && in[0] == '"' && in[len - 1] == '"') {
        in++;
        len -= 2;
    }
    if (len >= out_size) {
        len = out_size - 1;
    }
    memcpy(out, in, len);
    out[len] = '\0';
}

size_t bc_utf8_trunc(char *s, size_t max_bytes)
{
    size_t len = strlen(s);
    if (len <= max_bytes) {
        return len;
    }
    len = max_bytes;
    /* Step back over continuation bytes (10xxxxxx) to the start of the cut character. */
    while (len > 0 && ((unsigned char)s[len] & 0xC0u) == 0x80u) {
        len--;
    }
    s[len] = '\0';
    return len;
}

static bool two_digits(const char *p, unsigned *v)
{
    if (p[0] < '0' || p[0] > '9' || p[1] < '0' || p[1] > '9') {
        return false;
    }
    *v = (unsigned)(p[0] - '0') * 10u + (unsigned)(p[1] - '0');
    return true;
}

static bool hhmm(const char *p, uint16_t *min)
{
    unsigned h, m;
    if (!two_digits(p, &h) || p[2] != ':' || !two_digits(p + 3, &m) || h > 23 || m > 59) {
        return false;
    }
    *min = (uint16_t)(h * 60u + m);
    return true;
}

bool bc_time_window_parse(const char *s, uint16_t *start_min, uint16_t *end_min)
{
    uint16_t a, b;
    if (s == NULL || strlen(s) != 11 || s[5] != '-' || !hhmm(s, &a) || !hhmm(s + 6, &b)) {
        return false;
    }
    *start_min = a;
    *end_min = b;
    return true;
}

bool bc_time_in_window(uint16_t start_min, uint16_t end_min, uint16_t now_min)
{
    if (start_min == end_min) {
        return false;
    }
    if (start_min < end_min) {
        return now_min >= start_min && now_min < end_min;
    }
    return now_min >= start_min || now_min < end_min;   /* passes midnight */
}

/* ---- tolerant member readers --------------------------------------------------------------
 * A member of an unexpected type is skipped and leaves the field as it was, so a
 * newer hub that changes a type cannot make the whole message unreadable. Only
 * malformed JSON fails the parse. */

static bool get_str_buf(bc_json_t *j, char *out, size_t out_size, char *tmp, size_t tmp_cap)
{
    if (bc_json_peek(j) != BC_JSON_STRING) {
        return bc_json_skip(j);
    }
    bc_json_t saved = *j;
    if (!bc_json_get_string(j, tmp, tmp_cap, NULL)) {
        /* Longer than any value the display keeps (or holds \u0000): skip it. */
        *j = saved;
        return bc_json_skip(j);
    }
    size_t n = bc_utf8_trunc(tmp, out_size - 1);
    memcpy(out, tmp, n);
    out[n] = '\0';
    return true;
}

static bool get_str(bc_json_t *j, char *out, size_t out_size)
{
    char tmp[320];
    return get_str_buf(j, out, out_size, tmp, sizeof(tmp));
}

/* An alert's title: the hub sends at most 96 characters, which is up to 384 bytes of UTF-8. */
static bool get_title(bc_json_t *j, char *out, size_t out_size)
{
    char tmp[416];
    return get_str_buf(j, out, out_size, tmp, sizeof(tmp));
}

static bool get_u64(bc_json_t *j, uint64_t *out, bool *present)
{
    if (bc_json_peek(j) != BC_JSON_NUMBER) {
        return bc_json_skip(j);
    }
    bc_json_t saved = *j;
    uint64_t v = 0;
    if (!bc_json_get_u64(j, &v)) {
        /* negative, fractional or too big: not a value the display uses */
        *j = saved;
        return bc_json_skip(j);
    }
    *out = v;
    if (present != NULL) {
        *present = true;
    }
    return true;
}

static bool get_bool(bc_json_t *j, bool *out, bool *present)
{
    bc_json_type_t t = bc_json_peek(j);
    if (t != BC_JSON_TRUE && t != BC_JSON_FALSE) {
        return bc_json_skip(j);
    }
    if (!bc_json_get_bool(j, out)) {
        return false;
    }
    if (present != NULL) {
        *present = true;
    }
    return true;
}

static void copy_str(char *dst, size_t dst_size, const char *src)
{
    size_t n = strlen(src);
    if (n >= dst_size) {
        n = dst_size - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* ---- names ----------------------------------------------------------------------------- */

static const struct {
    const char  *name;
    bc_hm_type_t type;
} s_types[] = {
    { "hello", BC_HM_HELLO },
    { "ping", BC_HM_PING },
    { "still", BC_HM_STILL },
    { "event", BC_HM_EVENT },
    { "alert", BC_HM_ALERT },
    { "doorbell", BC_HM_DOORBELL },
    { "motion", BC_HM_MOTION },
    { "config_changed", BC_HM_CONFIG_CHANGED },
    { "live", BC_HM_LIVE },
    { "blink", BC_HM_BLINK },
    { "cmd", BC_HM_CMD },
    { "ota", BC_HM_OTA },
};

const char *bc_hm_type_str(bc_hm_type_t t)
{
    for (size_t i = 0; i < sizeof(s_types) / sizeof(s_types[0]); i++) {
        if (s_types[i].type == t) {
            return s_types[i].name;
        }
    }
    return "unknown";
}

const char *bc_cmd_op_str(bc_cmd_op_t op)
{
    switch (op) {
    case BC_CMD_REBOOT:        return "reboot";
    case BC_CMD_RESCAN:        return "rescan";
    case BC_CMD_USB_RECONNECT: return "usb_reconnect";
    case BC_CMD_CLEANUP:       return "cleanup";
    case BC_CMD_OTHER:         return "other";
    default:                   return "none";
    }
}

static bc_cmd_op_t cmd_op_from_str(const char *s)
{
    if (strcmp(s, "reboot") == 0) {
        return BC_CMD_REBOOT;
    }
    if (strcmp(s, "rescan") == 0) {
        return BC_CMD_RESCAN;
    }
    if (strcmp(s, "usb_reconnect") == 0) {
        return BC_CMD_USB_RECONNECT;
    }
    if (strcmp(s, "cleanup") == 0) {
        return BC_CMD_CLEANUP;
    }
    return s[0] != '\0' ? BC_CMD_OTHER : BC_CMD_NONE;
}

const char *bc_blink_state_str(bc_blink_state_t s)
{
    switch (s) {
    case BC_BLINK_OK:             return "ok";
    case BC_BLINK_NEEDS_LOGIN:    return "needs_login";
    case BC_BLINK_UNREACHABLE:    return "unreachable";
    case BC_BLINK_NOT_CONFIGURED: return "not_configured";
    default:                      return "unknown";
    }
}

bc_blink_state_t bc_blink_state_from_str(const char *s)
{
    if (s == NULL) {
        return BC_BLINK_UNKNOWN;
    }
    if (strcmp(s, "ok") == 0) {
        return BC_BLINK_OK;
    }
    if (strcmp(s, "needs_login") == 0) {
        return BC_BLINK_NEEDS_LOGIN;
    }
    if (strcmp(s, "unreachable") == 0) {
        return BC_BLINK_UNREACHABLE;
    }
    if (strcmp(s, "not_configured") == 0) {
        return BC_BLINK_NOT_CONFIGURED;
    }
    return BC_BLINK_UNKNOWN;
}

/* ---- hub -> display ----------------------------------------------------------------------- */

bc_err_t bc_hubmsg_parse(const char *json, size_t len, bc_hubmsg_t *out)
{
    bc_json_t j;
    char key[24];
    char state[24] = "";
    char blink[24] = "";
    bool have_ts = false, have_id = false, have_size = false;
    uint64_t id = 0;

    memset(out, 0, sizeof(*out));
    if (json == NULL) {
        return BC_ERR_ARG;
    }
    bc_json_init(&j, json, len);
    if (!bc_json_enter_object(&j)) {
        return BC_ERR_ARG;
    }
    /* Members can come in any order, so everything is collected first and the
     * type decides afterwards what was required. */
    while (bc_json_next_member(&j, key, sizeof(key))) {
        bool ok;
        if (strcmp(key, "t") == 0) {
            ok = get_str(&j, out->t, sizeof(out->t));
        } else if (strcmp(key, "ts") == 0) {
            ok = get_u64(&j, &out->ts, &have_ts);
        } else if (strcmp(key, "camera") == 0) {
            ok = get_str(&j, out->camera, sizeof(out->camera));
        } else if (strcmp(key, "etag") == 0) {
            ok = get_str(&j, out->etag, sizeof(out->etag));
        } else if (strcmp(key, "config_etag") == 0) {
            ok = get_str(&j, out->config_etag, sizeof(out->config_etag));
        } else if (strcmp(key, "hub_version") == 0) {
            ok = get_str(&j, out->hub_version, sizeof(out->hub_version));
        } else if (strcmp(key, "blink") == 0) {
            ok = get_str(&j, blink, sizeof(blink));
        } else if (strcmp(key, "state") == 0) {
            ok = get_str(&j, state, sizeof(state));
        } else if (strcmp(key, "event") == 0) {
            ok = get_str(&j, out->event, sizeof(out->event));
        } else if (strcmp(key, "kind") == 0) {
            ok = get_str(&j, out->kind, sizeof(out->kind));
        } else if (strcmp(key, "src") == 0) {
            ok = get_str(&j, out->src, sizeof(out->src));
        } else if (strcmp(key, "fresh") == 0) {
            ok = get_bool(&j, &out->fresh, NULL);
        } else if (strcmp(key, "label") == 0) {
            ok = get_str(&j, out->label, sizeof(out->label));
        } else if (strcmp(key, "title") == 0) {
            ok = get_title(&j, out->title, sizeof(out->title));
        } else if (strcmp(key, "still") == 0) {
            ok = get_str(&j, out->still, sizeof(out->still));
        } else if (strcmp(key, "sid") == 0) {
            ok = get_str(&j, out->sid, sizeof(out->sid));
        } else if (strcmp(key, "id") == 0) {
            ok = get_u64(&j, &id, &have_id);
        } else if (strcmp(key, "op") == 0) {
            ok = get_str(&j, out->op_str, sizeof(out->op_str));
        } else if (strcmp(key, "version") == 0) {
            ok = get_str(&j, out->version, sizeof(out->version));
        } else if (strcmp(key, "size") == 0) {
            ok = get_u64(&j, &out->size, &have_size);
        } else if (strcmp(key, "url") == 0) {
            ok = get_str(&j, out->url, sizeof(out->url));
        } else if (strcmp(key, "sha256") == 0) {
            ok = get_str(&j, out->sha256, sizeof(out->sha256));
        } else {
            ok = bc_json_skip(&j);          /* rule, and whatever a newer hub adds */
        }
        if (!ok) {
            break;
        }
    }
    if (!bc_json_finish(&j) || out->t[0] == '\0') {
        memset(out, 0, sizeof(*out));
        return BC_ERR_ARG;
    }

    out->type = BC_HM_UNKNOWN;
    for (size_t i = 0; i < sizeof(s_types) / sizeof(s_types[0]); i++) {
        if (strcmp(out->t, s_types[i].name) == 0) {
            out->type = s_types[i].type;
            break;
        }
    }

    bool valid = true;
    switch (out->type) {
    case BC_HM_HELLO:
        out->blink = bc_blink_state_from_str(blink);
        valid = have_ts && out->config_etag[0] != '\0';
        break;
    case BC_HM_PING:
        valid = have_ts;
        break;
    case BC_HM_STILL:
        valid = out->camera[0] != '\0' && out->etag[0] != '\0';
        break;
    case BC_HM_EVENT:
        valid = out->event[0] != '\0' && out->kind[0] != '\0' && have_ts;
        break;
    case BC_HM_ALERT:
        valid = out->camera[0] != '\0' && out->kind[0] != '\0' && have_ts;
        break;
    case BC_HM_DOORBELL:
    case BC_HM_MOTION:
        valid = out->camera[0] != '\0' && have_ts;
        break;
    case BC_HM_CONFIG_CHANGED:
        valid = out->etag[0] != '\0';
        break;
    case BC_HM_LIVE:
        copy_str(out->live_state, sizeof(out->live_state), state);
        valid = out->sid[0] != '\0' && out->live_state[0] != '\0';
        break;
    case BC_HM_BLINK:
        out->blink = bc_blink_state_from_str(state);
        valid = state[0] != '\0';
        break;
    case BC_HM_CMD:
        out->op = cmd_op_from_str(out->op_str);
        out->cmd_id = (uint32_t)id;
        valid = have_id && id <= 0xFFFFFFFFu && out->op != BC_CMD_NONE;
        break;
    case BC_HM_OTA:
        valid = out->version[0] != '\0' && have_size;
        break;
    default:
        break;
    }
    return valid ? BC_OK : BC_ERR_ARG;
}

/* ---- display -> hub ----------------------------------------------------------------------- */

/* Copy at most limit bytes of src into dst (limit + 2 bytes), never ending in
 * the middle of a UTF-8 character. */
static void copy_cut(char *dst, const char *src, size_t limit)
{
    size_t n = strlen(src);
    if (n > limit + 1) {
        n = limit + 1;                     /* one byte past the limit lets the cut see a split */
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
    (void)bc_utf8_trunc(dst, limit);
}

static void put_i64(char *buf, size_t size, size_t *pos, int64_t v)
{
    if (v < 0) {
        bc_json_put_raw(buf, size, pos, "-");
        bc_json_put_u64(buf, size, pos, (uint64_t)(-(v + 1)) + 1u);
    } else {
        bc_json_put_u64(buf, size, pos, (uint64_t)v);
    }
}

/* ,"key": */
static void put_key(char *buf, size_t size, size_t *pos, bool *first, const char *key)
{
    if (!*first) {
        bc_json_put_raw(buf, size, pos, ",");
    }
    *first = false;
    bc_json_put_string(buf, size, pos, key);
    bc_json_put_raw(buf, size, pos, ":");
}

static void put_num_opt(char *buf, size_t size, size_t *pos, bool *first, const char *key, int64_t v)
{
    if (v >= 0) {
        put_key(buf, size, pos, first, key);
        put_i64(buf, size, pos, v);
    }
}

void bc_status_init(bc_status_t *s)
{
    memset(s, 0, sizeof(*s));
    s->uptime_s = -1;
    s->int_free = s->int_min = s->dma_largest = s->psram_free = -1;
    s->idle_s = -1;
    s->sd_ok = -1;
    s->sd_size_mb = s->sd_free_mb = -1;
    s->clips_pending = s->clips_uploaded = s->clips_failed = -1;
    s->safe_mode = -1;
    s->wifi_drops = s->wifi_down_s = -1;
    s->wifi_ps = -1;
    s->amp_on = -1;
}

size_t bc_hubmsg_status(const bc_status_t *s, char *buf, size_t buf_size)
{
    size_t pos = 0;
    bool first;

    if (buf == NULL || buf_size == 0) {
        return 0;
    }
    buf[0] = '\0';
    bc_json_put_raw(buf, buf_size, &pos, "{\"t\":\"status\"");
    first = false;
    put_num_opt(buf, buf_size, &pos, &first, "uptime", s->uptime_s);

    bool inner = true;
    put_key(buf, buf_size, &pos, &first, "heap");
    bc_json_put_raw(buf, buf_size, &pos, "{");
    put_num_opt(buf, buf_size, &pos, &inner, "int_free", s->int_free);
    put_num_opt(buf, buf_size, &pos, &inner, "int_min", s->int_min);
    put_num_opt(buf, buf_size, &pos, &inner, "dma_largest", s->dma_largest);
    put_num_opt(buf, buf_size, &pos, &inner, "psram_free", s->psram_free);
    bc_json_put_raw(buf, buf_size, &pos, "}");

    if (s->have_rssi || s->have_rssi_window || s->wifi_drops >= 0 || s->wifi_down_s >= 0 || s->wifi_ps >= 0) {
        inner = true;
        put_key(buf, buf_size, &pos, &first, "wifi");
        bc_json_put_raw(buf, buf_size, &pos, "{");
        if (s->have_rssi) {
            put_key(buf, buf_size, &pos, &inner, "rssi");
            put_i64(buf, buf_size, &pos, s->rssi);
        }
        if (s->have_rssi_window) {
            put_key(buf, buf_size, &pos, &inner, "rssi_min");
            put_i64(buf, buf_size, &pos, s->rssi_min);
            put_key(buf, buf_size, &pos, &inner, "rssi_max");
            put_i64(buf, buf_size, &pos, s->rssi_max);
        }
        put_num_opt(buf, buf_size, &pos, &inner, "drops", s->wifi_drops);
        put_num_opt(buf, buf_size, &pos, &inner, "down_s", s->wifi_down_s);
        if (s->wifi_ps >= 0) {
            put_key(buf, buf_size, &pos, &inner, "ps");
            bc_json_put_raw(buf, buf_size, &pos, s->wifi_ps ? "true" : "false");
        }
        bc_json_put_raw(buf, buf_size, &pos, "}");
    }

    inner = true;
    put_key(buf, buf_size, &pos, &first, "usb");
    bc_json_put_raw(buf, buf_size, &pos, "{");
    if (s->usb_state != NULL) {
        put_key(buf, buf_size, &pos, &inner, "state");
        bc_json_put_string(buf, buf_size, &pos, s->usb_state);
    }
    put_num_opt(buf, buf_size, &pos, &inner, "idle_s", s->idle_s);
    bc_json_put_raw(buf, buf_size, &pos, "}");

    inner = true;
    put_key(buf, buf_size, &pos, &first, "sd");
    bc_json_put_raw(buf, buf_size, &pos, "{");
    if (s->sd_ok >= 0) {
        put_key(buf, buf_size, &pos, &inner, "ok");
        bc_json_put_raw(buf, buf_size, &pos, s->sd_ok ? "true" : "false");
    }
    if (s->sd_fs != NULL) {
        put_key(buf, buf_size, &pos, &inner, "fs");
        bc_json_put_string(buf, buf_size, &pos, s->sd_fs);
    }
    put_num_opt(buf, buf_size, &pos, &inner, "size_mb", s->sd_size_mb);
    put_num_opt(buf, buf_size, &pos, &inner, "free_mb", s->sd_free_mb);
    bc_json_put_raw(buf, buf_size, &pos, "}");

    inner = true;
    put_key(buf, buf_size, &pos, &first, "clips");
    bc_json_put_raw(buf, buf_size, &pos, "{");
    put_num_opt(buf, buf_size, &pos, &inner, "pending", s->clips_pending);
    put_num_opt(buf, buf_size, &pos, &inner, "uploaded", s->clips_uploaded);
    put_num_opt(buf, buf_size, &pos, &inner, "failed", s->clips_failed);
    bc_json_put_raw(buf, buf_size, &pos, "}");

    put_key(buf, buf_size, &pos, &first, "live");
    bc_json_put_raw(buf, buf_size, &pos, s->live_active ? "{\"active\":true" : "{\"active\":false");
    if (s->amp_on >= 0) {
        bc_json_put_raw(buf, buf_size, &pos, s->amp_on ? ",\"amp\":true" : ",\"amp\":false");
    }
    bc_json_put_raw(buf, buf_size, &pos, "}");

    if (s->firmware != NULL) {
        put_key(buf, buf_size, &pos, &first, "fw");
        bc_json_put_string(buf, buf_size, &pos, s->firmware);
    }
    if (s->safe_mode >= 0) {
        put_key(buf, buf_size, &pos, &first, "safe_mode");
        bc_json_put_raw(buf, buf_size, &pos, s->safe_mode ? "true" : "false");
    }
    bc_json_put_raw(buf, buf_size, &pos, "}");
    if (pos >= buf_size) {
        buf[0] = '\0';
        return 0;
    }
    return pos;
}

size_t bc_hubmsg_cmd_result(uint32_t id, bool ok, const char *detail, char *buf, size_t buf_size)
{
    size_t pos = 0;
    if (buf == NULL || buf_size == 0) {
        return 0;
    }
    buf[0] = '\0';
    bc_json_put_raw(buf, buf_size, &pos, "{\"t\":\"cmd_result\",\"id\":");
    bc_json_put_u64(buf, buf_size, &pos, id);
    bc_json_put_raw(buf, buf_size, &pos, ok ? ",\"ok\":true" : ",\"ok\":false");
    bc_json_put_raw(buf, buf_size, &pos, ",\"detail\":");
    bc_json_put_string(buf, buf_size, &pos, detail != NULL ? detail : "");
    bc_json_put_raw(buf, buf_size, &pos, "}");
    if (pos >= buf_size) {
        buf[0] = '\0';
        return 0;
    }
    return pos;
}

size_t bc_hubmsg_journal(const char *code, const char *msg, const char *level, uint64_t ts,
                         char *buf, size_t buf_size)
{
    char c[48 + 2];
    char m[300 + 2];
    size_t pos = 0;

    if (buf == NULL || buf_size == 0) {
        return 0;
    }
    buf[0] = '\0';
    copy_cut(c, code != NULL ? code : "", 48);
    copy_cut(m, msg != NULL ? msg : "", 300);
    if (level == NULL || (strcmp(level, "warn") != 0 && strcmp(level, "error") != 0)) {
        level = "info";
    }
    bc_json_put_raw(buf, buf_size, &pos, "{\"t\":\"journal\",\"code\":");
    bc_json_put_string(buf, buf_size, &pos, c);
    bc_json_put_raw(buf, buf_size, &pos, ",\"msg\":");
    bc_json_put_string(buf, buf_size, &pos, m);
    bc_json_put_raw(buf, buf_size, &pos, ",\"level\":");
    bc_json_put_string(buf, buf_size, &pos, level);
    if (ts != 0) {
        bc_json_put_raw(buf, buf_size, &pos, ",\"ts\":");
        bc_json_put_u64(buf, buf_size, &pos, ts);
    }
    bc_json_put_raw(buf, buf_size, &pos, "}");
    if (pos >= buf_size) {
        buf[0] = '\0';
        return 0;
    }
    return pos;
}

/* ---- POST /device/register ------------------------------------------------------------------ */

size_t bc_hubmsg_register_body(const char *firmware, const char *hardware, const char *reset_reason,
                               int rot, bool live, char *buf, size_t buf_size)
{
    size_t pos = 0;
    if (buf == NULL || buf_size == 0) {
        return 0;
    }
    buf[0] = '\0';
    bc_json_put_raw(buf, buf_size, &pos, "{\"firmware\":");
    bc_json_put_string(buf, buf_size, &pos, firmware != NULL ? firmware : "");
    bc_json_put_raw(buf, buf_size, &pos, ",\"hardware\":");
    bc_json_put_string(buf, buf_size, &pos, hardware != NULL ? hardware : "");
    bc_json_put_raw(buf, buf_size, &pos, live ? ",\"capabilities\":{\"live\":true" : ",\"capabilities\":{\"live\":false");
    bc_json_put_raw(buf, buf_size, &pos, ",\"talk\":false,\"rot\":");
    put_i64(buf, buf_size, &pos, rot);
    bc_json_put_raw(buf, buf_size, &pos, ",\"stills\":true,\"usb_drive\":true},\"reset_reason\":");
    bc_json_put_string(buf, buf_size, &pos, reset_reason != NULL ? reset_reason : "");
    bc_json_put_raw(buf, buf_size, &pos, "}");
    if (pos >= buf_size) {
        buf[0] = '\0';
        return 0;
    }
    return pos;
}

static bool parse_caps(bc_json_t *j, bc_register_ans_t *out)
{
    char key[16];
    if (bc_json_peek(j) != BC_JSON_OBJECT) {
        return bc_json_skip(j);
    }
    if (!bc_json_enter_object(j)) {
        return false;
    }
    while (bc_json_next_member(j, key, sizeof(key))) {
        bool ok;
        if (strcmp(key, "snapshot") == 0) {
            ok = get_bool(j, &out->cap_snapshot, NULL);
        } else if (strcmp(key, "live") == 0) {
            ok = get_bool(j, &out->cap_live, NULL);
        } else if (strcmp(key, "talk") == 0) {
            ok = get_bool(j, &out->cap_talk, NULL);
        } else if (strcmp(key, "arm") == 0) {
            ok = get_bool(j, &out->cap_arm, NULL);
        } else {
            ok = bc_json_skip(j);
        }
        if (!ok) {
            return false;
        }
    }
    return bc_json_ok(j);
}

bc_err_t bc_hubmsg_parse_register(const char *json, size_t len, bc_register_ans_t *out)
{
    bc_json_t j;
    char key[24];
    bool have_time = false;
    uint64_t hb = 0;
    bool have_hb = false;

    memset(out, 0, sizeof(*out));
    if (json == NULL) {
        return BC_ERR_ARG;
    }
    bc_json_init(&j, json, len);
    if (!bc_json_enter_object(&j)) {
        return BC_ERR_ARG;
    }
    while (bc_json_next_member(&j, key, sizeof(key))) {
        bool ok;
        if (strcmp(key, "server_time") == 0) {
            ok = get_u64(&j, &out->server_time, &have_time);
        } else if (strcmp(key, "timezone") == 0) {
            ok = get_str(&j, out->timezone, sizeof(out->timezone));
        } else if (strcmp(key, "tz_posix") == 0) {
            ok = get_str(&j, out->tz_posix, sizeof(out->tz_posix));
        } else if (strcmp(key, "config_etag") == 0) {
            ok = get_str(&j, out->config_etag, sizeof(out->config_etag));
        } else if (strcmp(key, "events_url") == 0) {
            ok = get_str(&j, out->events_url, sizeof(out->events_url));
        } else if (strcmp(key, "hub_version") == 0) {
            ok = get_str(&j, out->hub_version, sizeof(out->hub_version));
        } else if (strcmp(key, "device_id") == 0) {
            ok = get_str(&j, out->device_id, sizeof(out->device_id));
        } else if (strcmp(key, "heartbeat_s") == 0) {
            ok = get_u64(&j, &hb, &have_hb);
        } else if (strcmp(key, "caps") == 0) {
            ok = parse_caps(&j, out);
        } else {
            ok = bc_json_skip(&j);
        }
        if (!ok) {
            break;
        }
    }
    if (!bc_json_finish(&j)) {
        memset(out, 0, sizeof(*out));
        return BC_ERR_ARG;
    }
    out->heartbeat_s = (have_hb && hb >= 5 && hb <= 3600) ? (uint32_t)hb : 30u;
    if (!have_time || out->config_etag[0] == '\0' || out->events_url[0] == '\0') {
        return BC_ERR_ARG;
    }
    return BC_OK;
}

/* ---- GET /device/config ------------------------------------------------------------------------ */

/* system.card: only archive_backup_folder is the display's business today. */
static bool parse_cfg_card(bc_json_t *j, bc_devcfg_t *out)
{
    char key[24];
    if (bc_json_peek(j) != BC_JSON_OBJECT) {
        return bc_json_skip(j);
    }
    if (!bc_json_enter_object(j)) {
        return false;
    }
    while (bc_json_next_member(j, key, sizeof(key))) {
        bool ok;
        if (strcmp(key, "archive_backup_folder") == 0) {
            ok = get_bool(j, &out->archive_backup, NULL);
        } else {
            ok = bc_json_skip(j);           /* keep_days, min_free_pct, cleanup_window, ... */
        }
        if (!ok) {
            return false;
        }
    }
    return bc_json_ok(j);
}

static uint16_t clamp_u16(uint64_t v, uint16_t lo, uint16_t hi)
{
    return v < lo ? lo : (v > hi ? hi : (uint16_t)v);
}

/* system.live: only doorbell_s is the display's business (cap_s, rest_s and the rest are the hub's).
 * A wrong type leaves the default; numbers are clamped to 15..300. */
static bool parse_cfg_syslive(bc_json_t *j, bc_livecfg_t *out)
{
    char key[24];
    if (bc_json_peek(j) != BC_JSON_OBJECT) {
        return bc_json_skip(j);
    }
    if (!bc_json_enter_object(j)) {
        return false;
    }
    while (bc_json_next_member(j, key, sizeof(key))) {
        bool ok;
        if (strcmp(key, "doorbell_s") == 0) {
            uint64_t v = 0;
            bool have = false;
            ok = get_u64(j, &v, &have);
            if (have) {
                out->doorbell_s = clamp_u16(v, BC_DOORBELL_S_MIN, BC_DOORBELL_S_MAX);
            }
        } else {
            ok = bc_json_skip(j);           /* cap_s, rest_s, opens_per_hour, linger_s */
        }
        if (!ok) {
            return false;
        }
    }
    return bc_json_ok(j);
}

static bool parse_cfg_system(bc_json_t *j, bc_devcfg_t *out)
{
    char key[24];
    if (!bc_json_enter_object(j)) {
        return false;
    }
    while (bc_json_next_member(j, key, sizeof(key))) {
        bool ok;
        if (strcmp(key, "timezone") == 0) {
            ok = get_str(j, out->timezone, sizeof(out->timezone));
        } else if (strcmp(key, "tz_posix") == 0) {
            ok = get_str(j, out->tz_posix, sizeof(out->tz_posix));
        } else if (strcmp(key, "card") == 0) {
            ok = parse_cfg_card(j, out);
        } else if (strcmp(key, "live") == 0) {
            ok = parse_cfg_syslive(j, &out->live);
        } else {
            ok = bc_json_skip(j);           /* cameras, snapshots, push_events */
        }
        if (!ok) {
            return false;
        }
    }
    return bc_json_ok(j);
}

static bool parse_cfg_screen(bc_json_t *j, bc_devcfg_t *out)
{
    char key[24];
    if (bc_json_peek(j) != BC_JSON_OBJECT) {
        return bc_json_skip(j);
    }
    if (!bc_json_enter_object(j)) {
        return false;
    }
    while (bc_json_next_member(j, key, sizeof(key))) {
        bool ok;
        if (strcmp(key, "sleep") == 0) {
            ok = get_str(j, out->screen_sleep, sizeof(out->screen_sleep));
        } else if (strcmp(key, "wake_on_motion") == 0) {
            ok = get_bool(j, &out->wake_on_motion, NULL);
        } else {
            ok = bc_json_skip(j);
        }
        if (!ok) {
            return false;
        }
    }
    return bc_json_ok(j);
}

void bc_livecfg_default(bc_livecfg_t *c)
{
    memset(c, 0, sizeof(*c));
    copy_str(c->fit, sizeof(c->fit), "contain");
    c->fps_max = 15;
    c->quality = 60;
    c->auto_open_doorbell = false;
    c->doorbell_s = BC_DOORBELL_S_DEFAULT;
}

static uint8_t clamp_u8(uint64_t v, uint8_t lo, uint8_t hi)
{
    return v < lo ? lo : (v > hi ? hi : (uint8_t)v);
}

/* device.live. Unknown fit values keep "contain"; numbers are clamped to the contract's ranges. */
static bool parse_cfg_live(bc_json_t *j, bc_livecfg_t *out)
{
    char key[24];
    if (bc_json_peek(j) != BC_JSON_OBJECT) {
        return bc_json_skip(j);
    }
    if (!bc_json_enter_object(j)) {
        return false;
    }
    while (bc_json_next_member(j, key, sizeof(key))) {
        bool ok;
        uint64_t v = 0;
        bool have = false;
        if (strcmp(key, "fit") == 0) {
            char fit[16] = "";
            ok = get_str(j, fit, sizeof(fit));
            if (strcmp(fit, "contain") == 0 || strcmp(fit, "cover") == 0) {
                copy_str(out->fit, sizeof(out->fit), fit);
            }
        } else if (strcmp(key, "fps_max") == 0) {
            ok = get_u64(j, &v, &have);
            if (have) {
                out->fps_max = clamp_u8(v, 1, 15);
            }
        } else if (strcmp(key, "quality") == 0) {
            ok = get_u64(j, &v, &have);
            if (have) {
                out->quality = clamp_u8(v, 30, 90);
            }
        } else if (strcmp(key, "auto_open_doorbell") == 0) {
            ok = get_bool(j, &out->auto_open_doorbell, NULL);
        } else {
            ok = bc_json_skip(j);
        }
        if (!ok) {
            return false;
        }
    }
    return bc_json_ok(j);
}

void bc_alertcfg_default(bc_alertcfg_t *c)
{
    memset(c, 0, sizeof(*c));
    c->banner = true;
    c->banner_s = 20;
    c->chime = true;
    c->chime_volume = 45;
    c->have_quiet = true;
    c->quiet_start = 22 * 60;
    c->quiet_end = 7 * 60;
    c->ring_s = 30;
    c->hl_s = 30;
}

/* device.alerts. A member of the wrong type, or a quiet window that does not parse, leaves the
 * default; "quiet":"" switches the window off; an empty or over-long camera list means every camera. */
static bool parse_cfg_alerts(bc_json_t *j, bc_alertcfg_t *out)
{
    char key[24];
    if (bc_json_peek(j) != BC_JSON_OBJECT) {
        return bc_json_skip(j);
    }
    if (!bc_json_enter_object(j)) {
        return false;
    }
    while (bc_json_next_member(j, key, sizeof(key))) {
        bool ok;
        uint64_t v = 0;
        bool have = false;
        if (strcmp(key, "banner") == 0) {
            ok = get_bool(j, &out->banner, NULL);
        } else if (strcmp(key, "banner_s") == 0) {
            ok = get_u64(j, &v, &have);
            if (have) {
                out->banner_s = clamp_u16(v, 3, 300);
            }
        } else if (strcmp(key, "chime") == 0) {
            ok = get_bool(j, &out->chime, NULL);
        } else if (strcmp(key, "chime_volume") == 0) {
            ok = get_u64(j, &v, &have);
            if (have) {
                out->chime_volume = clamp_u8(v, 0, 100);
            }
        } else if (strcmp(key, "quiet") == 0) {
            char q[24] = "";
            bool is_str = bc_json_peek(j) == BC_JSON_STRING;
            ok = get_str(j, q, sizeof(q));
            uint16_t a, b;
            if (is_str && q[0] == '\0') {
                out->have_quiet = false;
            } else if (is_str && bc_time_window_parse(q, &a, &b)) {
                out->have_quiet = a != b;
                out->quiet_start = a;
                out->quiet_end = b;
            }
        } else if (strcmp(key, "cameras") == 0 && bc_json_peek(j) == BC_JSON_ARRAY) {
            unsigned n = 0;
            out->n_cameras = 0;
            ok = bc_json_enter_array(j);
            while (ok && bc_json_next_element(j)) {
                if (bc_json_peek(j) == BC_JSON_STRING && n < BC_ALERT_CAMS_MAX) {
                    char *dst = out->cameras[n];
                    dst[0] = '\0';
                    ok = get_str(j, dst, BC_ID_MAX);
                    if (ok && dst[0] != '\0') {
                        n++;
                    }
                } else {
                    if (bc_json_peek(j) == BC_JSON_STRING) {
                        n = BC_ALERT_CAMS_MAX + 1;       /* more than kept: do not filter */
                    }
                    ok = bc_json_skip(j);
                }
            }
            ok = ok && bc_json_ok(j);
            out->n_cameras = n > BC_ALERT_CAMS_MAX ? 0 : n;
        } else if (strcmp(key, "ring_s") == 0) {
            ok = get_u64(j, &v, &have);
            if (have) {
                out->ring_s = clamp_u16(v, 5, 3600);
            }
        } else if (strcmp(key, "hl_s") == 0) {
            ok = get_u64(j, &v, &have);
            if (have) {
                out->hl_s = clamp_u16(v, 5, 3600);
            }
        } else {
            ok = bc_json_skip(j);
        }
        if (!ok) {
            return false;
        }
    }
    return bc_json_ok(j);
}

static bool parse_cfg_device(bc_json_t *j, bc_devcfg_t *out)
{
    char key[24];
    if (!bc_json_enter_object(j)) {
        return false;
    }
    while (bc_json_next_member(j, key, sizeof(key))) {
        bool ok = true;
        if (strcmp(key, "name") == 0) {
            ok = get_str(j, out->name, sizeof(out->name));
        } else if (strcmp(key, "summary_cameras") == 0 && bc_json_peek(j) == BC_JSON_ARRAY) {
            ok = bc_json_enter_array(j);
            while (ok && bc_json_next_element(j)) {
                if (out->n_summary < BC_SUMMARY_MAX && bc_json_peek(j) == BC_JSON_STRING) {
                    char *dst = out->summary[out->n_summary];
                    dst[0] = '\0';
                    ok = get_str(j, dst, BC_ID_MAX);
                    if (ok && dst[0] != '\0') {
                        out->n_summary++;
                    }
                } else {
                    ok = bc_json_skip(j);
                }
            }
            ok = ok && bc_json_ok(j);
        } else if (strcmp(key, "screen") == 0) {
            ok = parse_cfg_screen(j, out);
        } else if (strcmp(key, "live") == 0) {
            ok = parse_cfg_live(j, &out->live);
        } else if (strcmp(key, "alerts") == 0) {
            ok = parse_cfg_alerts(j, &out->alerts);
        } else {
            ok = bc_json_skip(j);
        }
        if (!ok) {
            return false;
        }
    }
    return bc_json_ok(j);
}

bc_err_t bc_hubmsg_parse_config(const char *json, size_t len, bc_devcfg_t *out)
{
    bc_json_t j;
    char key[24];
    bool have_system = false, have_device = false;

    memset(out, 0, sizeof(*out));
    bc_livecfg_default(&out->live);
    bc_alertcfg_default(&out->alerts);
    if (json == NULL) {
        return BC_ERR_ARG;
    }
    bc_json_init(&j, json, len);
    if (!bc_json_enter_object(&j)) {
        return BC_ERR_ARG;
    }
    while (bc_json_next_member(&j, key, sizeof(key))) {
        bool ok;
        if (strcmp(key, "etag") == 0) {
            ok = get_str(&j, out->etag, sizeof(out->etag));
        } else if (strcmp(key, "version") == 0) {
            ok = get_u64(&j, &out->version, NULL);
        } else if (strcmp(key, "system") == 0 && bc_json_peek(&j) == BC_JSON_OBJECT) {
            ok = parse_cfg_system(&j, out);
            have_system = ok;
        } else if (strcmp(key, "device") == 0 && bc_json_peek(&j) == BC_JSON_OBJECT) {
            ok = parse_cfg_device(&j, out);
            have_device = ok;
        } else {
            ok = bc_json_skip(&j);
        }
        if (!ok) {
            break;
        }
    }
    if (!bc_json_finish(&j)) {
        memset(out, 0, sizeof(*out));
        return BC_ERR_ARG;
    }
    if (out->etag[0] == '\0' || !have_system || !have_device) {
        return BC_ERR_ARG;
    }
    return BC_OK;
}

/* ---- GET /cameras ------------------------------------------------------------------------------- */

/* "hl":{"bell_s":30,"mov_s":30,"clip_s":30}: seconds, 0 = off; 1..4 is raised to 5, over 300 cut to 300.
 * A member of the wrong type, or one that is absent, stays 0: off, never a surprise "on". */
static bool parse_camera_hl(bc_json_t *j, bc_camera_hl_t *hl)
{
    char key[24];
    if (!bc_json_enter_object(j)) {
        return false;
    }
    hl->have = true;
    while (bc_json_next_member(j, key, sizeof(key))) {
        uint64_t v = 0;
        bool have = false;
        uint16_t *dst = NULL;
        if (strcmp(key, "bell_s") == 0) {
            dst = &hl->bell_s;
        } else if (strcmp(key, "mov_s") == 0) {
            dst = &hl->mov_s;
        } else if (strcmp(key, "clip_s") == 0) {
            dst = &hl->clip_s;
        }
        bool ok = dst != NULL ? get_u64(j, &v, &have) : bc_json_skip(j);
        if (!ok) {
            return false;
        }
        if (dst != NULL && have) {
            *dst = v == 0 ? 0 : clamp_u16(v, 5, BC_HL_S_MAX);
        }
    }
    return bc_json_ok(j);
}

static bool parse_camera(bc_json_t *j, bc_camera_t *c)
{
    char key[24];
    char type[16] = "";
    char battery[16] = "";
    bool online = false, have_online = false;
    uint64_t order = 0;

    memset(c, 0, sizeof(*c));
    c->visible = true;
    c->online = -1;
    c->battery_low = -1;
    if (!bc_json_enter_object(j)) {
        return false;
    }
    while (bc_json_next_member(j, key, sizeof(key))) {
        bool ok;
        if (strcmp(key, "id") == 0) {
            ok = get_str(j, c->id, sizeof(c->id));
        } else if (strcmp(key, "name") == 0) {
            ok = get_str(j, c->name, sizeof(c->name));
        } else if (strcmp(key, "type") == 0) {
            ok = get_str(j, type, sizeof(type));
        } else if (strcmp(key, "order") == 0) {
            ok = get_u64(j, &order, NULL);
        } else if (strcmp(key, "visible") == 0) {
            ok = get_bool(j, &c->visible, NULL);
        } else if (strcmp(key, "online") == 0) {
            ok = get_bool(j, &online, &have_online);
        } else if (strcmp(key, "battery") == 0) {
            ok = get_str(j, battery, sizeof(battery));
        } else if (strcmp(key, "last_motion") == 0) {
            ok = get_u64(j, &c->last_motion, NULL);
        } else if (strcmp(key, "still_etag") == 0) {
            ok = get_str(j, c->still_etag, sizeof(c->still_etag));
        } else if (strcmp(key, "still_ts") == 0) {
            ok = get_u64(j, &c->still_ts, NULL);
        } else if (strcmp(key, "hl") == 0 && bc_json_peek(j) == BC_JSON_OBJECT) {
            ok = parse_camera_hl(j, &c->hl);
        } else {
            ok = bc_json_skip(j);
        }
        if (!ok) {
            return false;
        }
    }
    if (!bc_json_ok(j)) {
        return false;
    }
    c->doorbell = strcmp(type, "doorbell") == 0;
    c->order = order > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)order;
    if (have_online) {
        c->online = online ? 1 : 0;
    }
    if (strcmp(battery, "low") == 0) {
        c->battery_low = 1;
    } else if (battery[0] != '\0') {
        c->battery_low = 0;
    }
    if (c->name[0] == '\0') {
        copy_str(c->name, sizeof(c->name), c->id);
    }
    return true;
}

bc_err_t bc_hubmsg_parse_cameras(const char *json, size_t len, bc_camera_t *out, unsigned max,
                                 unsigned *n, bc_blink_state_t *blink)
{
    bc_json_t j;
    char key[16];
    char blink_s[24] = "";
    bool have_list = false;
    unsigned count = 0;
    bc_camera_t spare;

    *n = 0;
    if (blink != NULL) {
        *blink = BC_BLINK_UNKNOWN;
    }
    if (json == NULL) {
        return BC_ERR_ARG;
    }
    bc_json_init(&j, json, len);
    if (!bc_json_enter_object(&j)) {
        return BC_ERR_ARG;
    }
    while (bc_json_next_member(&j, key, sizeof(key))) {
        bool ok = true;
        if (strcmp(key, "cameras") == 0 && bc_json_peek(&j) == BC_JSON_ARRAY) {
            have_list = true;
            ok = bc_json_enter_array(&j);
            while (ok && bc_json_next_element(&j)) {
                if (bc_json_peek(&j) != BC_JSON_OBJECT) {
                    ok = bc_json_skip(&j);
                    continue;
                }
                bc_camera_t *dst = count < max ? &out[count] : &spare;
                ok = parse_camera(&j, dst);
                if (ok && dst->id[0] != '\0') {
                    count++;
                }
            }
            ok = ok && bc_json_ok(&j);
        } else if (strcmp(key, "blink") == 0) {
            ok = get_str(&j, blink_s, sizeof(blink_s));
        } else {
            ok = bc_json_skip(&j);
        }
        if (!ok) {
            break;
        }
    }
    if (!bc_json_finish(&j) || !have_list) {
        return BC_ERR_ARG;
    }
    *n = count;
    if (blink != NULL) {
        *blink = bc_blink_state_from_str(blink_s);
    }
    return BC_OK;
}

unsigned bc_tiles_select(const bc_camera_t *cams, unsigned n, const char (*summary)[BC_ID_MAX],
                         unsigned n_summary, unsigned *out, unsigned max)
{
    unsigned used = 0;

    if (cams == NULL || out == NULL) {
        return 0;
    }
    if (summary != NULL && n_summary > 0) {
        for (unsigned s = 0; s < n_summary && used < max; s++) {
            for (unsigned i = 0; i < n; i++) {
                if (strcmp(cams[i].id, summary[s]) != 0) {
                    continue;
                }
                bool dup = false;
                for (unsigned k = 0; k < used; k++) {
                    dup = dup || out[k] == i;
                }
                if (!dup) {
                    out[used++] = i;
                }
                break;
            }
        }
        return used;
    }
    /* Every visible camera by order; a stable selection sort keeps the hub's
     * order between equal values. */
    bool taken[64] = { false };
    unsigned limit = n < 64 ? n : 64;
    while (used < max) {
        int best = -1;
        for (unsigned i = 0; i < limit; i++) {
            if (taken[i] || !cams[i].visible) {
                continue;
            }
            if (best < 0 || cams[i].order < cams[(unsigned)best].order) {
                best = (int)i;
            }
        }
        if (best < 0) {
            break;
        }
        taken[best] = true;
        out[used++] = (unsigned)best;
    }
    return used;
}

/* ---- live view ---------------------------------------------------------------------------------- */

size_t bc_live_request_body(const char *camera, unsigned w, unsigned h, int rot, const char *fit,
                            unsigned fps_max, unsigned quality, unsigned audio_rate,
                            char *buf, size_t buf_size)
{
    size_t pos = 0;
    if (buf == NULL || buf_size == 0) {
        return 0;
    }
    buf[0] = '\0';
    bc_json_put_raw(buf, buf_size, &pos, "{\"camera\":");
    bc_json_put_string(buf, buf_size, &pos, camera != NULL ? camera : "");
    bc_json_put_raw(buf, buf_size, &pos, ",\"video\":{\"w\":");
    bc_json_put_u64(buf, buf_size, &pos, w);
    bc_json_put_raw(buf, buf_size, &pos, ",\"h\":");
    bc_json_put_u64(buf, buf_size, &pos, h);
    bc_json_put_raw(buf, buf_size, &pos, ",\"rot\":");
    put_i64(buf, buf_size, &pos, rot);
    bc_json_put_raw(buf, buf_size, &pos, ",\"fit\":");
    bc_json_put_string(buf, buf_size, &pos, fit != NULL && fit[0] != '\0' ? fit : "contain");
    bc_json_put_raw(buf, buf_size, &pos, ",\"fps_max\":");
    bc_json_put_u64(buf, buf_size, &pos, fps_max);
    bc_json_put_raw(buf, buf_size, &pos, ",\"q\":");
    bc_json_put_u64(buf, buf_size, &pos, quality);
    bc_json_put_raw(buf, buf_size, &pos, "},\"audio\":{\"rate\":");
    bc_json_put_u64(buf, buf_size, &pos, audio_rate);
    bc_json_put_raw(buf, buf_size, &pos, "}}");
    if (pos >= buf_size) {
        buf[0] = '\0';
        return 0;
    }
    return pos;
}

bc_err_t bc_live_parse_start(const char *json, size_t len, bc_live_start_t *out)
{
    bc_json_t j;
    char key[24];
    uint64_t cap = 0;

    memset(out, 0, sizeof(*out));
    if (json == NULL) {
        return BC_ERR_ARG;
    }
    bc_json_init(&j, json, len);
    if (!bc_json_enter_object(&j)) {
        return BC_ERR_ARG;
    }
    while (bc_json_next_member(&j, key, sizeof(key))) {
        bool ok;
        if (strcmp(key, "sid") == 0) {
            ok = get_str(&j, out->sid, sizeof(out->sid));
        } else if (strcmp(key, "camera") == 0) {
            ok = get_str(&j, out->camera, sizeof(out->camera));
        } else if (strcmp(key, "state") == 0) {
            ok = get_str(&j, out->state, sizeof(out->state));
        } else if (strcmp(key, "cap_s") == 0) {
            ok = get_u64(&j, &cap, NULL);
        } else if (strcmp(key, "video_ws") == 0) {
            ok = get_str(&j, out->video_ws, sizeof(out->video_ws));
        } else if (strcmp(key, "audio_ws") == 0) {
            ok = get_str(&j, out->audio_ws, sizeof(out->audio_ws));
        } else {
            ok = bc_json_skip(&j);
        }
        if (!ok) {
            break;
        }
    }
    if (!bc_json_finish(&j)) {
        memset(out, 0, sizeof(*out));
        return BC_ERR_ARG;
    }
    out->cap_s = cap > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)cap;
    /* A path cut by the field size would point somewhere else: refuse it. */
    bool video_ok = out->video_ws[0] == '/' && strlen(out->video_ws) < BC_LIVE_PATH_MAX - 1;
    if (out->audio_ws[0] != '/' || strlen(out->audio_ws) >= BC_LIVE_PATH_MAX - 1) {
        out->audio_ws[0] = '\0';
    }
    return (out->sid[0] != '\0' && video_ok) ? BC_OK : BC_ERR_ARG;
}

bc_err_t bc_hub_parse_error(const char *json, size_t len, bc_hub_error_t *out)
{
    bc_json_t j;
    char key[24];
    uint64_t retry = 0;
    bool have_retry = false;

    memset(out, 0, sizeof(*out));
    out->retry_after_s = -1;
    if (json == NULL) {
        return BC_ERR_ARG;
    }
    bc_json_init(&j, json, len);
    if (!bc_json_enter_object(&j)) {
        return BC_ERR_ARG;
    }
    while (bc_json_next_member(&j, key, sizeof(key))) {
        bool ok;
        if (strcmp(key, "error") == 0) {
            ok = get_str(&j, out->error, sizeof(out->error));
        } else if (strcmp(key, "detail") == 0) {
            ok = get_str(&j, out->detail, sizeof(out->detail));
        } else if (strcmp(key, "retry_after_s") == 0) {
            ok = get_u64(&j, &retry, &have_retry);
        } else {
            ok = bc_json_skip(&j);
        }
        if (!ok) {
            break;
        }
    }
    if (!bc_json_finish(&j)) {
        memset(out, 0, sizeof(*out));
        out->retry_after_s = -1;
        return BC_ERR_ARG;
    }
    if (have_retry) {
        out->retry_after_s = retry > 86400u ? 86400 : (int64_t)retry;
    }
    return out->error[0] != '\0' ? BC_OK : BC_ERR_ARG;
}

static bc_live_state_t live_state_from_str(const char *s)
{
    if (strcmp(s, "starting") == 0) {
        return BC_LIVE_STARTING;
    }
    if (strcmp(s, "streaming") == 0) {
        return BC_LIVE_STREAMING;
    }
    if (strcmp(s, "ended") == 0) {
        return BC_LIVE_ENDED;
    }
    if (strcmp(s, "error") == 0) {
        return BC_LIVE_ERROR;
    }
    return BC_LIVE_UNKNOWN;
}

bc_err_t bc_live_parse_msg(const char *json, size_t len, bc_live_msg_t *out)
{
    bc_json_t j;
    char key[24];
    char t[16] = "";
    char state[24] = "";
    uint64_t remaining = 0;
    bool have_remaining = false;

    memset(out, 0, sizeof(*out));
    out->remaining_s = -1;
    if (json == NULL) {
        return BC_ERR_ARG;
    }
    bc_json_init(&j, json, len);
    if (!bc_json_enter_object(&j)) {
        return BC_ERR_ARG;
    }
    while (bc_json_next_member(&j, key, sizeof(key))) {
        bool ok;
        if (strcmp(key, "t") == 0) {
            ok = get_str(&j, t, sizeof(t));
        } else if (strcmp(key, "sid") == 0) {
            ok = get_str(&j, out->sid, sizeof(out->sid));
        } else if (strcmp(key, "camera") == 0) {
            ok = get_str(&j, out->camera, sizeof(out->camera));
        } else if (strcmp(key, "state") == 0) {
            ok = get_str(&j, state, sizeof(state));
        } else if (strcmp(key, "reason") == 0) {
            ok = get_str(&j, out->reason, sizeof(out->reason));
        } else if (strcmp(key, "detail") == 0) {
            ok = get_str(&j, out->detail, sizeof(out->detail));
        } else if (strcmp(key, "remaining_s") == 0) {
            ok = get_u64(&j, &remaining, &have_remaining);   /* null is skipped: stays -1 */
        } else {
            ok = bc_json_skip(&j);
        }
        if (!ok) {
            break;
        }
    }
    if (!bc_json_finish(&j) || strcmp(t, "live") != 0 || state[0] == '\0') {
        memset(out, 0, sizeof(*out));
        out->remaining_s = -1;
        return BC_ERR_ARG;
    }
    out->state = live_state_from_str(state);
    if (have_remaining) {
        out->remaining_s = remaining > 86400u ? 86400 : (int32_t)remaining;
    }
    return BC_OK;
}

const char *bc_live_reason_text(const char *reason)
{
    static const struct {
        const char *reason;
        const char *text;
    } s_reasons[] = {
        { "cap", "Live view ended: 5-minute limit" },
        { "stopped", "Live view was stopped" },
        { "preempted", "Another camera on the same Sync Module was opened" },
        { "blink_ended", "Blink ended the live stream" },
        { "no_video", "The camera sent no video (asleep or out of range?)" },
        { "stalled", "The live stream stalled" },
        { "relay_failed", "The hub could not relay the stream" },
        { "blink_refused", "Blink refused the live view" },
        { "camera_offline", "The camera is offline" },
        { "hub_stopping", "The hub is restarting" },
    };
    if (reason == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < sizeof(s_reasons) / sizeof(s_reasons[0]); i++) {
        if (strcmp(reason, s_reasons[i].reason) == 0) {
            return s_reasons[i].text;
        }
    }
    return NULL;
}

size_t bc_live_ack(uint32_t seq, uint32_t dec_ms, bool drop, const char *err, char *buf, size_t buf_size)
{
    size_t pos = 0;
    if (buf == NULL || buf_size == 0) {
        return 0;
    }
    buf[0] = '\0';
    bc_json_put_raw(buf, buf_size, &pos, "{\"ack\":");
    bc_json_put_u64(buf, buf_size, &pos, seq);
    bc_json_put_raw(buf, buf_size, &pos, ",\"dec_ms\":");
    bc_json_put_u64(buf, buf_size, &pos, dec_ms);
    if (drop) {
        bc_json_put_raw(buf, buf_size, &pos, ",\"drop\":1");
    } else if (err != NULL && err[0] != '\0') {
        bc_json_put_raw(buf, buf_size, &pos, ",\"err\":");
        bc_json_put_string(buf, buf_size, &pos, err);
    }
    bc_json_put_raw(buf, buf_size, &pos, "}");
    if (pos >= buf_size) {
        buf[0] = '\0';
        return 0;
    }
    return pos;
}

size_t bc_live_set(unsigned q, unsigned fps, char *buf, size_t buf_size)
{
    size_t pos = 0;
    if (buf == NULL || buf_size == 0) {
        return 0;
    }
    buf[0] = '\0';
    bc_json_put_raw(buf, buf_size, &pos, "{\"t\":\"set\",\"q\":");
    bc_json_put_u64(buf, buf_size, &pos, q);
    bc_json_put_raw(buf, buf_size, &pos, ",\"fps\":");
    bc_json_put_u64(buf, buf_size, &pos, fps);
    bc_json_put_raw(buf, buf_size, &pos, "}");
    if (pos >= buf_size) {
        buf[0] = '\0';
        return 0;
    }
    return pos;
}
