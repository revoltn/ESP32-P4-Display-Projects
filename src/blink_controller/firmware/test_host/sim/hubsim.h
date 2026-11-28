/*
 * PC test bed: a stand-in for the hub's clip ingest.
 * SPDX-License-Identifier: MIT
 *
 * It answers POST /clips/query, HEAD /clips/{path} and PUT /clips/{path}?offset=N the way
 * hub/blink_hub/ingest.py does, taking and returning the same bytes (JSON bodies, percent-encoded
 * request targets, header values), so that blink_core's side of the protocol is exercised for
 * real. It keeps the hub's promise in miniature: per (volume, path, size) one ledger row, the
 * bytes held so far are the offset, and only a complete clip with the right length, CRC-32 and a
 * playable structure is filed. "Playable" is approximated by bc_mp4_check(); the real hub runs
 * ffprobe.
 *
 * Faults: the hub can be down (every call fails as if the connection was refused), cut the next
 * PUT after a number of body bytes, or answer the next PUT with a fixed status.
 *
 * Like the hub, it refuses blink_backup/ paths ("backup_folder_off") unless archive_backup
 * (system.card.archive_backup_folder) is set, and a complete clip whose bytes it already holds
 * under another key is recorded as a duplicate and answered 200 "held" without being filed twice
 * (ingest.py _finalise(), the twin lookup by SHA-256; here by comparing the bytes).
 */
#ifndef HUBSIM_H
#define HUBSIM_H

#include <stdbool.h>
#include <stdint.h>

#include "bc_config.h"

#define HUBSIM_MAX_CLIPS 256
#define HUBSIM_REJECTS_BEFORE_FINAL 3     /* ingest.py REJECTS_BEFORE_FINAL */

typedef enum { HS_PARTIAL = 0, HS_COMPLETE, HS_REJECTED } hubsim_state_t;

typedef struct {
    char     volume[65];
    char     path[BC_PATH_MAX + 16];
    uint64_t size;
    uint8_t *data;              /* size bytes; the first `have` are what the hub received */
    uint64_t have;
    hubsim_state_t state;
    uint32_t crc_ok;            /* CRC-32 of the filed bytes */
    unsigned reject_count;
    unsigned filed_order;       /* 1, 2, ... in the order clips were filed; 0 = not filed */
    unsigned duplicate_of;      /* complete as a copy of clips[duplicate_of - 1]; 0 = not a copy */
    unsigned puts;              /* PUT requests for this clip */
} hubsim_clip_t;

typedef struct {
    hubsim_clip_t clips[HUBSIM_MAX_CLIPS];
    unsigned n;
    unsigned filed;             /* clips filed so far (copies of held bytes are not filed) */
    unsigned duplicates;        /* complete uploads recorded as copies */
    bool     archive_backup;    /* system.card.archive_backup_folder (the hub's default: false) */
    /* faults */
    bool     down;
    uint64_t cut_after;         /* > 0: the next PUT loses its connection after this many body bytes */
    bool     down_after_cut;    /* ... and the hub is unreachable from then on */
    int      force_status;      /* > 0: the next PUT is answered with this status, nothing stored */
    unsigned force_times;       /* ... this many PUTs in a row (0 counts as 1) */
    const char *force_error;    /* "error" of a forced 400/413/other answer; NULL = "forced" */
    bool     corrupt_next;      /* flip a byte of the next PUT's body "in transit" */
    const char *unplayable;     /* paths containing this fail the "ffprobe" check */
    /* counters */
    unsigned queries, puts, heads;
    uint64_t body_bytes;        /* PUT body bytes received in total */
} hubsim_t;

/* An answer. status < 0: no answer at all (connection refused or lost). */
typedef struct {
    int      status;
    bool     has_upload_offset; /* the Upload-Offset header */
    uint64_t upload_offset;
    bool     complete;          /* HEAD: X-Complete: 1 */
    char     body[16384];
} hubsim_reply_t;

void hubsim_init(hubsim_t *h);
void hubsim_free(hubsim_t *h);

/* POST /api/v1/clips/query with this JSON body. */
void hubsim_query(hubsim_t *h, const char *body, hubsim_reply_t *out);

/* HEAD /api/v1/clips/{path}. target is "/clips/<encoded path>" (a query string is ignored). */
void hubsim_head(hubsim_t *h, const char *target, const char *volume, uint64_t upload_length,
                 hubsim_reply_t *out);

/*
 * PUT /api/v1/clips/{path}?offset=N. target is what bc_upload_put_target() produced; the header
 * values are passed as strings, as an HTTP server would see them.
 */
void hubsim_put(hubsim_t *h, const char *target, const char *volume, const char *upload_length,
                const char *crc32, const uint8_t *body, uint64_t body_len, hubsim_reply_t *out);

/* The ledger row for (volume, path, size), or NULL. */
const hubsim_clip_t *hubsim_find(const hubsim_t *h, const char *volume, const char *path, uint64_t size);

#endif /* HUBSIM_H */
