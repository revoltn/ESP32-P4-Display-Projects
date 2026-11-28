/*
 * blink_core: a small pull reader and writer helpers for JSON (RFC 8259).
 * SPDX-License-Identifier: MIT
 *
 * Enough JSON for the device-hub messages the upload path exchanges, with no allocation and no
 * recursion: the caller walks the document with enter/next calls and copies out what it needs.
 * Anything that is not well-formed JSON sets a sticky error, and every later call fails.
 *
 *     bc_json_t j;
 *     char key[16];
 *     bc_json_init(&j, text, len);
 *     if (bc_json_enter_object(&j)) {
 *         while (bc_json_next_member(&j, key, sizeof(key))) {
 *             if (strcmp(key, "offset") == 0) bc_json_get_u64(&j, &offset);
 *             else bc_json_skip(&j);
 *         }
 *     }
 *     ok = bc_json_finish(&j);
 */
#ifndef BC_JSON_H
#define BC_JSON_H

#include "bc_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BC_JSON_MAX_DEPTH 16

typedef enum {
    BC_JSON_NONE = 0,     /* end of input, or an error */
    BC_JSON_OBJECT,
    BC_JSON_ARRAY,
    BC_JSON_STRING,
    BC_JSON_NUMBER,
    BC_JSON_TRUE,
    BC_JSON_FALSE,
    BC_JSON_NULL
} bc_json_type_t;

typedef struct {
    const char *p;
    const char *end;
    unsigned    depth;
    uint32_t    first;     /* bit d: no member/element read yet at depth d */
    bool        err;
} bc_json_t;

void bc_json_init(bc_json_t *j, const char *text, size_t len);

/* Type of the value at the cursor. */
bc_json_type_t bc_json_peek(bc_json_t *j);

/* Consume '{' / '['. False (and the error set) if the value is something else. */
bool bc_json_enter_object(bc_json_t *j);
bool bc_json_enter_array(bc_json_t *j);

/*
 * Inside an object: read the next member's key and leave the cursor on its value. False at the
 * closing '}' (consumed) or on error; check bc_json_ok() to tell them apart. A key longer than
 * key_size - 1 bytes is an error.
 */
bool bc_json_next_member(bc_json_t *j, char *key, size_t key_size);

/* Inside an array: true with the cursor on the next element, false at ']' (consumed) or error. */
bool bc_json_next_element(bc_json_t *j);

/* Read a string value, unescaped to UTF-8 and NUL-terminated. A string that does not fit, or
 * that holds a NUL character (\u0000), is an error. len may be NULL. */
bool bc_json_get_string(bc_json_t *j, char *buf, size_t size, size_t *len);

/* A non-negative integer without fraction or exponent, up to UINT64_MAX. */
bool bc_json_get_u64(bc_json_t *j, uint64_t *v);

bool bc_json_get_bool(bc_json_t *j, bool *v);

/* Skip any value, nested ones included (to BC_JSON_MAX_DEPTH). */
bool bc_json_skip(bc_json_t *j);

/* No error so far. */
bool bc_json_ok(const bc_json_t *j);

/* No error, every container closed and nothing but white space left. */
bool bc_json_finish(bc_json_t *j);

/* ---- writing --------------------------------------------------------------------------- */

/* Append to a NUL-terminated buffer. *pos is the current length; on overflow it is set past
 * size and every later call does nothing, so one check at the end is enough:
 * "ok = pos < size". */
void bc_json_put_raw(char *buf, size_t size, size_t *pos, const char *text);
void bc_json_put_u64(char *buf, size_t size, size_t *pos, uint64_t v);
/* A quoted string: '"' and '\' escaped, control characters as \u00XX, other bytes as they are
 * (the input is expected to be UTF-8, as FatFs returns it). */
void bc_json_put_string(char *buf, size_t size, size_t *pos, const char *s);

#ifdef __cplusplus
}
#endif

#endif /* BC_JSON_H */
