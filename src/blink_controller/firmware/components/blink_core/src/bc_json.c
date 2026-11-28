/*
 * blink_core: a small pull reader and writer helpers for JSON (RFC 8259).
 * SPDX-License-Identifier: MIT
 */
#include <string.h>

#include "bc_json.h"

static bool fail(bc_json_t *j)
{
    j->err = true;
    return false;
}

static void skip_ws(bc_json_t *j)
{
    while (j->p < j->end && (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r')) {
        j->p++;
    }
}

static bool at(bc_json_t *j, char c)
{
    return j->p < j->end && *j->p == c;
}

void bc_json_init(bc_json_t *j, const char *text, size_t len)
{
    memset(j, 0, sizeof(*j));
    j->p = text;
    j->end = text != NULL ? text + len : text;
    if (text == NULL) {
        j->err = true;
    }
}

bool bc_json_ok(const bc_json_t *j)
{
    return !j->err;
}

bc_json_type_t bc_json_peek(bc_json_t *j)
{
    if (j->err) {
        return BC_JSON_NONE;
    }
    skip_ws(j);
    if (j->p >= j->end) {
        return BC_JSON_NONE;
    }
    switch (*j->p) {
    case '{': return BC_JSON_OBJECT;
    case '[': return BC_JSON_ARRAY;
    case '"': return BC_JSON_STRING;
    case 't': return BC_JSON_TRUE;
    case 'f': return BC_JSON_FALSE;
    case 'n': return BC_JSON_NULL;
    default:
        return (*j->p == '-' || (*j->p >= '0' && *j->p <= '9')) ? BC_JSON_NUMBER : BC_JSON_NONE;
    }
}

static bool enter(bc_json_t *j, char open)
{
    if (j->err) {
        return false;
    }
    skip_ws(j);
    if (!at(j, open) || j->depth >= BC_JSON_MAX_DEPTH) {
        return fail(j);
    }
    j->p++;
    j->depth++;
    j->first |= 1u << j->depth;
    return true;
}

bool bc_json_enter_object(bc_json_t *j)
{
    return enter(j, '{');
}

bool bc_json_enter_array(bc_json_t *j)
{
    return enter(j, '[');
}

/* The separator before the next item of the innermost container. False at its closing
 * character (consumed) or on error. */
static bool next_item(bc_json_t *j, char close)
{
    if (j->err || j->depth == 0) {
        return fail(j);
    }
    skip_ws(j);
    uint32_t bit = 1u << j->depth;
    if (at(j, close)) {
        j->p++;
        j->first &= ~bit;
        j->depth--;
        return false;
    }
    if ((j->first & bit) == 0) {
        if (!at(j, ',')) {
            return fail(j);
        }
        j->p++;
        skip_ws(j);
        if (at(j, close)) {
            return fail(j);                  /* trailing comma */
        }
    }
    j->first &= ~bit;
    return true;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static bool hex4(bc_json_t *j, uint32_t *v)
{
    if (j->end - j->p < 4) {
        return false;
    }
    uint32_t x = 0;
    for (int i = 0; i < 4; i++) {
        int h = hexval(j->p[i]);
        if (h < 0) {
            return false;
        }
        x = (x << 4) | (uint32_t)h;
    }
    j->p += 4;
    *v = x;
    return true;
}

/* Parse a string at the cursor. buf may be NULL (skip). */
static bool string_value(bc_json_t *j, char *buf, size_t size, size_t *len)
{
    size_t n = 0;

    if (j->err) {
        return false;
    }
    skip_ws(j);
    if (!at(j, '"')) {
        return fail(j);
    }
    j->p++;
    for (;;) {
        if (j->p >= j->end) {
            return fail(j);
        }
        unsigned char c = (unsigned char)*j->p++;
        char out[4];
        size_t k = 0;
        if (c == '"') {
            break;
        }
        if (c < 0x20) {
            return fail(j);                  /* raw control characters are not allowed */
        }
        if (c != '\\') {
            out[k++] = (char)c;
        } else {
            if (j->p >= j->end) {
                return fail(j);
            }
            char e = *j->p++;
            switch (e) {
            case '"':  out[k++] = '"'; break;
            case '\\': out[k++] = '\\'; break;
            case '/':  out[k++] = '/'; break;
            case 'b':  out[k++] = '\b'; break;
            case 'f':  out[k++] = '\f'; break;
            case 'n':  out[k++] = '\n'; break;
            case 'r':  out[k++] = '\r'; break;
            case 't':  out[k++] = '\t'; break;
            case 'u': {
                uint32_t cp;
                if (!hex4(j, &cp)) {
                    return fail(j);
                }
                if (cp >= 0xD800 && cp <= 0xDBFF) {          /* high surrogate: a low one must follow */
                    uint32_t lo;
                    if (j->end - j->p < 6 || j->p[0] != '\\' || j->p[1] != 'u') {
                        return fail(j);
                    }
                    j->p += 2;
                    if (!hex4(j, &lo) || lo < 0xDC00 || lo > 0xDFFF) {
                        return fail(j);
                    }
                    cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    return fail(j);                          /* lone low surrogate */
                }
                if (cp == 0) {
                    return fail(j);                          /* no NUL inside a C string */
                }
                if (cp < 0x80) {
                    out[k++] = (char)cp;
                } else if (cp < 0x800) {
                    out[k++] = (char)(0xC0 | (cp >> 6));
                    out[k++] = (char)(0x80 | (cp & 0x3F));
                } else if (cp < 0x10000) {
                    out[k++] = (char)(0xE0 | (cp >> 12));
                    out[k++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    out[k++] = (char)(0x80 | (cp & 0x3F));
                } else {
                    out[k++] = (char)(0xF0 | (cp >> 18));
                    out[k++] = (char)(0x80 | ((cp >> 12) & 0x3F));
                    out[k++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    out[k++] = (char)(0x80 | (cp & 0x3F));
                }
                break;
            }
            default:
                return fail(j);
            }
        }
        if (buf != NULL) {
            if (n + k >= size) {
                return fail(j);                              /* does not fit with its NUL */
            }
            memcpy(buf + n, out, k);
        }
        n += k;
    }
    if (buf != NULL) {
        buf[n] = '\0';
    }
    if (len != NULL) {
        *len = n;
    }
    return true;
}

bool bc_json_next_member(bc_json_t *j, char *key, size_t key_size)
{
    if (!next_item(j, '}')) {
        return false;
    }
    if (key == NULL || key_size == 0 || !string_value(j, key, key_size, NULL)) {
        return fail(j);
    }
    skip_ws(j);
    if (!at(j, ':')) {
        return fail(j);
    }
    j->p++;
    skip_ws(j);
    if (j->p >= j->end) {
        return fail(j);
    }
    return true;
}

bool bc_json_next_element(bc_json_t *j)
{
    return next_item(j, ']');
}

bool bc_json_get_string(bc_json_t *j, char *buf, size_t size, size_t *len)
{
    if (buf == NULL || size == 0) {
        return fail(j);
    }
    return string_value(j, buf, size, len);
}

bool bc_json_get_u64(bc_json_t *j, uint64_t *v)
{
    uint64_t x = 0;
    const char *start;

    if (j->err) {
        return false;
    }
    skip_ws(j);
    start = j->p;
    while (j->p < j->end && *j->p >= '0' && *j->p <= '9') {
        unsigned d = (unsigned)(*j->p - '0');
        if (x > (UINT64_MAX - d) / 10u) {
            return fail(j);                  /* too large */
        }
        x = x * 10u + d;
        j->p++;
    }
    size_t n = (size_t)(j->p - start);
    if (n == 0 || (n > 1 && *start == '0')) {
        return fail(j);                      /* no digits, a sign, or a leading zero */
    }
    if (j->p < j->end && (*j->p == '.' || *j->p == 'e' || *j->p == 'E')) {
        return fail(j);                      /* not an integer */
    }
    *v = x;
    return true;
}

static bool literal(bc_json_t *j, const char *word)
{
    size_t n = strlen(word);
    if ((size_t)(j->end - j->p) < n || memcmp(j->p, word, n) != 0) {
        return fail(j);
    }
    j->p += n;
    if (j->p < j->end && ((*j->p >= 'a' && *j->p <= 'z') || (*j->p >= '0' && *j->p <= '9'))) {
        return fail(j);
    }
    return true;
}

bool bc_json_get_bool(bc_json_t *j, bool *v)
{
    bc_json_type_t t = bc_json_peek(j);
    if (t == BC_JSON_TRUE && literal(j, "true")) {
        *v = true;
        return true;
    }
    if (t == BC_JSON_FALSE && literal(j, "false")) {
        *v = false;
        return true;
    }
    return fail(j);
}

static bool skip_number(bc_json_t *j)
{
    bool digits = false;
    if (at(j, '-')) {
        j->p++;
    }
    if (at(j, '0')) {
        j->p++;
        digits = true;
    } else {
        while (j->p < j->end && *j->p >= '0' && *j->p <= '9') {
            j->p++;
            digits = true;
        }
    }
    if (!digits) {
        return fail(j);
    }
    if (at(j, '.')) {
        j->p++;
        digits = false;
        while (j->p < j->end && *j->p >= '0' && *j->p <= '9') {
            j->p++;
            digits = true;
        }
        if (!digits) {
            return fail(j);
        }
    }
    if (at(j, 'e') || at(j, 'E')) {
        j->p++;
        if (at(j, '+') || at(j, '-')) {
            j->p++;
        }
        digits = false;
        while (j->p < j->end && *j->p >= '0' && *j->p <= '9') {
            j->p++;
            digits = true;
        }
        if (!digits) {
            return fail(j);
        }
    }
    return true;
}

bool bc_json_skip(bc_json_t *j)
{
    switch (bc_json_peek(j)) {
    case BC_JSON_OBJECT:
        if (!bc_json_enter_object(j)) {
            return false;
        }
        for (;;) {
            /* Keys are skipped without being kept. */
            if (!next_item(j, '}')) {
                return bc_json_ok(j);
            }
            if (!string_value(j, NULL, 0, NULL)) {
                return false;
            }
            skip_ws(j);
            if (!at(j, ':')) {
                return fail(j);
            }
            j->p++;
            if (!bc_json_skip(j)) {
                return false;
            }
        }
    case BC_JSON_ARRAY:
        if (!bc_json_enter_array(j)) {
            return false;
        }
        while (bc_json_next_element(j)) {
            if (!bc_json_skip(j)) {
                return false;
            }
        }
        return bc_json_ok(j);
    case BC_JSON_STRING:
        return string_value(j, NULL, 0, NULL);
    case BC_JSON_NUMBER:
        return skip_number(j);
    case BC_JSON_TRUE:
        return literal(j, "true");
    case BC_JSON_FALSE:
        return literal(j, "false");
    case BC_JSON_NULL:
        return literal(j, "null");
    default:
        return fail(j);
    }
}

bool bc_json_finish(bc_json_t *j)
{
    if (j->err || j->depth != 0) {
        return false;
    }
    skip_ws(j);
    return j->p == j->end;
}

/* ---- writing --------------------------------------------------------------------------- */

static void put_bytes(char *buf, size_t size, size_t *pos, const char *s, size_t n)
{
    if (buf == NULL || *pos >= size) {
        *pos = size;
        return;
    }
    if (n >= size - *pos) {                  /* no room for the bytes and the NUL */
        buf[*pos] = '\0';
        *pos = size;
        return;
    }
    memcpy(buf + *pos, s, n);
    *pos += n;
    buf[*pos] = '\0';
}

void bc_json_put_raw(char *buf, size_t size, size_t *pos, const char *text)
{
    put_bytes(buf, size, pos, text, strlen(text));
}

void bc_json_put_u64(char *buf, size_t size, size_t *pos, uint64_t v)
{
    char tmp[24];
    size_t n = sizeof(tmp);
    do {
        tmp[--n] = (char)('0' + (int)(v % 10u));
        v /= 10u;
    } while (v != 0);
    put_bytes(buf, size, pos, tmp + n, sizeof(tmp) - n);
}

void bc_json_put_string(char *buf, size_t size, size_t *pos, const char *s)
{
    static const char hex[] = "0123456789abcdef";
    put_bytes(buf, size, pos, "\"", 1);
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
        if (*p == '"' || *p == '\\') {
            char esc[2] = { '\\', (char)*p };
            put_bytes(buf, size, pos, esc, 2);
        } else if (*p < 0x20) {
            char esc[6] = { '\\', 'u', '0', '0', hex[*p >> 4], hex[*p & 15] };
            put_bytes(buf, size, pos, esc, 6);
        } else {
            put_bytes(buf, size, pos, (const char *)p, 1);
        }
    }
    put_bytes(buf, size, pos, "\"", 1);
}
