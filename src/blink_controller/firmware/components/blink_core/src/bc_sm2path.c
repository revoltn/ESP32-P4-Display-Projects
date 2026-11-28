/*
 * blink_core: the Sync Module 2's folder and file naming.
 * SPDX-License-Identifier: MIT
 *
 * Layout facts and the file-name pattern are adapted from BlinkPi's sm2.py
 * (MIT, github.com/OVR92/BlinkPi, commit 0e5d5e2). This is a hand-written
 * matcher for that pattern, not a regular-expression engine.
 */
#include <string.h>

#include "bc_sm2path.h"

static bool is_digit(char c)
{
    return c >= '0' && c <= '9';
}

static char lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

/* Two ASCII digits at p. */
static bool two(const char *p, unsigned *v)
{
    if (!is_digit(p[0]) || !is_digit(p[1])) {
        return false;
    }
    *v = (unsigned)(p[0] - '0') * 10u + (unsigned)(p[1] - '0');
    return true;
}

bool bc_sm2_name_equal(const char *a, const char *b)
{
    while (*a != '\0' && *b != '\0') {
        if (lower(*a) != lower(*b)) {
            return false;
        }
        a++;
        b++;
    }
    return *a == *b;
}

static bool equal_n(const char *a, size_t n, const char *b)
{
    for (size_t i = 0; i < n; i++) {
        if (b[i] == '\0' || lower(a[i]) != lower(b[i])) {
            return false;
        }
    }
    return b[n] == '\0';
}

bool bc_date_valid(unsigned year, unsigned month, unsigned day)
{
    static const uint8_t mdays[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (month < 1 || month > 12 || day < 1) {
        return false;
    }
    unsigned max = mdays[month - 1];
    if (month == 2 && (year % 4 == 0) && (year % 100 != 0 || year % 400 == 0)) {
        max = 29;
    }
    return day <= max;
}

int64_t bc_utc_to_epoch(unsigned year, unsigned month, unsigned day,
                        unsigned hour, unsigned minute, unsigned second)
{
    /* Days since 1970-01-01 for a proleptic Gregorian date. */
    int64_t y = (int64_t)year - (month <= 2 ? 1 : 0);
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t mp = ((int64_t)month + 9) % 12;                   /* March = 0 */
    int64_t doy = (153 * mp + 2) / 5 + (int64_t)day - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = era * 146097 + doe - 719468;
    return days * 86400 + (int64_t)hour * 3600 + (int64_t)minute * 60 + (int64_t)second;
}

static bool parse_month_n(const char *s, size_t n, unsigned *yy, unsigned *mm)
{
    if (n != 5 || s[2] != '-' || !two(s, yy) || !two(s + 3, mm)) {
        return false;
    }
    return *mm >= 1 && *mm <= 12;
}

static bool parse_day_n(const char *s, size_t n, unsigned *yy, unsigned *mm, unsigned *dd)
{
    if (n != 8 || s[2] != '-' || s[5] != '-' || !two(s, yy) || !two(s + 3, mm) || !two(s + 6, dd)) {
        return false;
    }
    return bc_date_valid(2000u + *yy, *mm, *dd);
}

bool bc_sm2_parse_month_dir(const char *name, uint8_t *yy, uint8_t *mm)
{
    unsigned y, m;
    if (name == NULL || !parse_month_n(name, strlen(name), &y, &m)) {
        return false;
    }
    *yy = (uint8_t)y;
    *mm = (uint8_t)m;
    return true;
}

bool bc_sm2_parse_day_dir(const char *name, uint8_t *yy, uint8_t *mm, uint8_t *dd)
{
    unsigned y, m, d;
    if (name == NULL || !parse_day_n(name, strlen(name), &y, &m, &d)) {
        return false;
    }
    *yy = (uint8_t)y;
    *mm = (uint8_t)m;
    *dd = (uint8_t)d;
    return true;
}

static bool is_mp4_n(const char *name, size_t n)
{
    return n > 4 && name[n - 4] == '.' && lower(name[n - 3]) == 'm' &&
           lower(name[n - 2]) == 'p' && name[n - 1] == '4';
}

bool bc_sm2_is_mp4_name(const char *name)
{
    return name != NULL && is_mp4_n(name, strlen(name));
}

bool bc_sm2_is_skipped_dir(const char *name)
{
    return name != NULL &&
           (bc_sm2_name_equal(name, BC_SM2_TMP_DIR) || bc_sm2_name_equal(name, BC_SM2_RECS_DIR) ||
            bc_sm2_name_equal(name, BC_SM2_BACKUP_DIR));
}

const char *bc_sm2_root_dir(bc_root_t root)
{
    return root == BC_ROOT_BACKUP ? BC_SM2_BACKUP_DIR : BC_SM2_ROOT_DIR;
}

const char *bc_sm2_root_tag(bc_root_t root)
{
    return root == BC_ROOT_BACKUP ? "backup" : "blink";
}

static bool is_alnum(char c)
{
    return is_digit(c) || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

/*
 * The part after the time prefix: "<camera>_<id>.mp4". prefix is the number
 * of bytes already consumed ("HH-MM-SS_" = 9, "DD-HH-MM-SS_" = 12). The id is
 * digits in the day-folder layout (a sequence number) and letters or digits
 * in the month-folder layout (a camera id), as the hub's patterns have it
 * (hub/blink_hub/sm2.py _FILE_A, _FILE_B). seq is the id's value when it is
 * all digits, else 0.
 */
static bool parse_tail(const char *name, size_t n, size_t prefix, bool alnum_id, bc_sm2_name_t *out)
{
    if (!is_mp4_n(name, n)) {
        return false;
    }
    size_t stem_end = n - 4;                 /* index of the '.' */
    size_t d = stem_end;
    bool all_digits = true;
    while (d > prefix && (alnum_id ? is_alnum(name[d - 1]) : is_digit(name[d - 1]))) {
        all_digits = all_digits && is_digit(name[d - 1]);
        d--;
    }
    size_t nid = stem_end - d;
    /* Need "<camera>_" before the id: at least one camera byte, then '_'. */
    if (nid == 0 || nid > 64 || (!alnum_id && nid > 18) || d < prefix + 2 || name[d - 1] != '_') {
        return false;
    }
    uint64_t seq = 0;
    if (all_digits && nid <= 18) {
        for (size_t i = d; i < stem_end; i++) {
            seq = seq * 10u + (uint64_t)(name[i] - '0');
        }
    }
    size_t cam_len = (d - 1) - prefix;
    if (cam_len > 0xFFFFu) {
        return false;
    }
    out->seq = seq;
    out->camera_off = (uint16_t)prefix;
    out->camera_len = (uint16_t)cam_len;
    return true;
}

static bool parse_day_layout_n(const char *name, size_t n, bc_sm2_name_t *out)
{
    unsigned h, m, s;
    memset(out, 0, sizeof(*out));
    if (n < 9 || name[2] != '-' || name[5] != '-' || name[8] != '_' ||
        !two(name, &h) || !two(name + 3, &m) || !two(name + 6, &s)) {
        return false;
    }
    if (h > 23 || m > 59 || s > 59) {
        return false;
    }
    out->hour = (uint8_t)h;
    out->minute = (uint8_t)m;
    out->second = (uint8_t)s;
    return parse_tail(name, n, 9, false, out);
}

static bool parse_month_layout_n(const char *name, size_t n, bc_sm2_name_t *out)
{
    unsigned d, h, m, s;
    memset(out, 0, sizeof(*out));
    if (n < 12 || name[2] != '-' || name[5] != '-' || name[8] != '-' || name[11] != '_' ||
        !two(name, &d) || !two(name + 3, &h) || !two(name + 6, &m) || !two(name + 9, &s)) {
        return false;
    }
    if (d < 1 || d > 31 || h > 23 || m > 59 || s > 59) {
        return false;
    }
    out->day = (uint8_t)d;
    out->hour = (uint8_t)h;
    out->minute = (uint8_t)m;
    out->second = (uint8_t)s;
    return parse_tail(name, n, 12, true, out);
}

bool bc_sm2_month_file_day(const char *name, uint8_t *dd)
{
    unsigned d;
    size_t n = name != NULL ? strlen(name) : 0;
    if (n < 4 + 4 || !is_mp4_n(name, n) || name[2] != '-' || !two(name, &d) || d < 1 || d > 31) {
        return false;
    }
    *dd = (uint8_t)d;
    return true;
}

bool bc_sm2_parse_day_layout_name(const char *name, bc_sm2_name_t *out)
{
    return name != NULL && out != NULL && parse_day_layout_n(name, strlen(name), out);
}

bool bc_sm2_parse_month_layout_name(const char *name, bc_sm2_name_t *out)
{
    return name != NULL && out != NULL && parse_month_layout_n(name, strlen(name), out);
}

bool bc_sm2_parse_path(const char *path, bc_sm2_clip_t *out)
{
    const char *part[4];
    size_t len[4];
    int n = 0;

    if (path == NULL || out == NULL) {
        return false;
    }
    memset(out, 0, sizeof(*out));

    const char *p = path;
    if (*p == '/') {
        p++;
    }
    while (*p != '\0') {
        const char *slash = strchr(p, '/');
        size_t l = slash != NULL ? (size_t)(slash - p) : strlen(p);
        if (l == 0 || n == 4) {
            return false;                    /* empty component, or too deep */
        }
        part[n] = p;
        len[n] = l;
        n++;
        p += l;
        if (*p == '/') {
            p++;
            if (*p == '\0') {
                return false;                /* trailing slash */
            }
        }
    }
    if (n < 3) {
        return false;
    }
    if (equal_n(part[0], len[0], BC_SM2_ROOT_DIR)) {
        out->root = BC_ROOT_BLINK;
    } else if (equal_n(part[0], len[0], BC_SM2_BACKUP_DIR)) {
        out->root = BC_ROOT_BACKUP;
    } else {
        return false;
    }

    unsigned yy, mm, dd;
    bc_sm2_name_t nm;
    if (!parse_month_n(part[1], len[1], &yy, &mm)) {
        return false;
    }
    if (n == 4) {
        unsigned y2, m2;
        if (!parse_day_n(part[2], len[2], &y2, &m2, &dd) || y2 != yy || m2 != mm) {
            return false;
        }
        if (!parse_day_layout_n(part[3], len[3], &nm)) {
            return false;
        }
        out->layout = BC_SM2_LAYOUT_DAY;
    } else {
        if (!parse_month_layout_n(part[2], len[2], &nm)) {
            return false;
        }
        dd = nm.day;
        if (!bc_date_valid(2000u + yy, mm, dd)) {
            return false;
        }
        out->layout = BC_SM2_LAYOUT_MONTH;
    }

    size_t file_off = (size_t)(part[n - 1] - path);
    if (file_off + nm.camera_off > 0xFFFFu) {
        return false;
    }
    out->year = (uint16_t)(2000u + yy);
    out->month = (uint8_t)mm;
    out->day = (uint8_t)dd;
    out->hour = nm.hour;
    out->minute = nm.minute;
    out->second = nm.second;
    out->seq = nm.seq;
    out->camera_off = (uint16_t)(file_off + nm.camera_off);
    out->camera_len = nm.camera_len;
    out->day_key = BC_DAY_KEY(yy, mm, dd);
    out->epoch_s = bc_utc_to_epoch(out->year, mm, dd, nm.hour, nm.minute, nm.second);
    return true;
}

size_t bc_sm2_sanitize(const char *src, size_t src_len, char *dst, size_t dst_size)
{
    size_t n = 0;
    if (dst == NULL || dst_size == 0) {
        return 0;
    }
    for (size_t i = 0; i < src_len && n + 1 < dst_size; i++) {
        char c = src[i];
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || is_digit(c) ||
                  c == '.' || c == '_' || c == '-';
        dst[n++] = ok ? c : '_';
    }
    dst[n] = '\0';
    return n;
}
