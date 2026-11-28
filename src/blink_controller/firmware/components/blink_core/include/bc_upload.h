/*
 * blink_core: the upload side that does not depend on HTTP.
 * SPDX-License-Identifier: MIT
 *
 *   - the cursor record kept in NVS (volume identity + "every day of blink/
 *     before D is complete"), as a checksummed blob. It says nothing about
 *     blink_backup/, which has no cursor (bc_scan.h), so the record is the same
 *     version 1 it was before blink_backup/ could be archived;
 *   - asking the hub in batches which ready clips it lacks: the request body,
 *     the parsing of the answer and applying it to the clip table;
 *   - choosing the next clip to send (newest first, FR-CLIP-08), the request
 *     line and headers of the PUT, and turning the hub's answer into the
 *     entry's next state, with back-off;
 *   - reading a clip for upload with a running CRC-32, giving up the moment
 *     the journal shows the host writing into it.
 *
 * clip_upload.c on the device wraps esp_http_client around these calls:
 *
 *   n = bc_upload_query_batch(tab, items, 50);
 *   len = bc_upload_query_json(volume, items, n, body, sizeof(body));
 *   POST /api/v1/clips/query  ->  200 + JSON
 *   bc_upload_parse_query_answer(json, ..., replies, ...)   (on failure: apply nothing)
 *   bc_upload_query_apply(tab, items, n, replies, n_replies);
 *
 *   bc_upload_next(tab, now, &job);
 *   bc_clip_reader_open(&r, fs, journal, &job);
 *   if (!job.crc_valid) { bc_clip_reader_crc32(&r, ...); bc_upload_set_crc(tab, &job, crc); }
 *   bc_upload_put_target(&job, url, ...);  headers from bc_upload_put_headers()
 *   body: bc_clip_reader_read() in 8 KiB chunks from job.offset
 *   bc_upload_parse_put_answer(body, ...);
 *   bc_upload_finish(tab, &job, bc_upload_outcome_from_http(status, &ans), offset, now);
 *
 * Protocol: technical approach section 4 and hub/blink_hub/api_device.py
 * (POST /clips/query, HEAD and PUT /clips/{path}).
 */
#ifndef BC_UPLOAD_H
#define BC_UPLOAD_H

#include "bc_clips.h"
#include "bc_fs.h"
#include "bc_journal.h"
#include "bc_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- cursor record ------------------------------------------------------ */

#define BC_CURSOR_BLOB_SIZE 36u

typedef struct {
    uint8_t  fs_type;              /* bc_fs_type_t */
    uint32_t serial;
    uint32_t part_start;
    uint32_t part_sectors;
    uint32_t sectors_per_cluster;
    uint32_t cluster_count;
    uint32_t cursor_day;           /* blink/ only: yymmdd; 0 = start from the oldest folder */
} bc_cursor_rec_t;

/* The record describing the table's current volume and cursor. False if the
 * table has no volume yet. */
bool bc_cursor_from_table(bc_cliptab_t *t, bc_cursor_rec_t *out);

/* Serialise to BC_CURSOR_BLOB_SIZE bytes (little-endian, magic, version,
 * CRC-32). Returns the size, or 0 if buf is too small. */
size_t bc_cursor_encode(const bc_cursor_rec_t *rec, uint8_t *buf, size_t buf_size);

/* False for a short, foreign, damaged or future-version blob. */
bool bc_cursor_decode(const uint8_t *buf, size_t len, bc_cursor_rec_t *out);

/* At boot: tell the table which volume the stored cursor belongs to. If the
 * first scan finds that very volume, the walk starts at the cursor; any other
 * volume resets it (bc_scan_result_t.volume_changed). */
void bc_cursor_apply(bc_cliptab_t *t, const bc_cursor_rec_t *rec);

/* "%08X" of the volume serial: the "volume" of the query and the X-Volume
 * header. buf needs 9 bytes. */
void bc_volume_serial_str(uint32_t serial, char buf[9]);

/* ---- asking the hub ------------------------------------------------------ */

/* The hub accepts at most 500 clips per query; the reference client sends 50. */
#define BC_QUERY_BATCH_MAX 50u

typedef struct {
    uint32_t slot;
    uint32_t gen;
    uint64_t size;
    char     path[BC_PATH_MAX];
} bc_query_item_t;

typedef enum {
    BC_HUB_HELD = 0,       /* complete copy on the hub (not named in the answer) */
    BC_HUB_MISSING,        /* hub has nothing:                  "missing": [path] */
    BC_HUB_PARTIAL,        /* hub has the first `offset` bytes: "partial": [{path, offset}] */
    BC_HUB_REJECTED        /* hub will not take it:             "rejected": [{path, reason}] */
} bc_hub_answer_t;

/* Up to max ready clips the hub has not been asked about, newest first. */
unsigned bc_upload_query_batch(bc_cliptab_t *t, bc_query_item_t *out, unsigned max);

/*
 * Body of POST /clips/query:
 *   {"volume":"1234ABCD","clips":[{"path":"blink/...mp4","size":300000},...]}
 * Returns the length (without the NUL), or 0 if it does not fit in buf.
 */
size_t bc_upload_query_json(const char *volume, const bc_query_item_t *items, unsigned n,
                            char *buf, size_t buf_size);

/* One clip named in the hub's answer. path points into the caller's string buffer. */
typedef struct {
    const char     *path;
    bc_hub_answer_t answer;       /* MISSING, PARTIAL or REJECTED */
    uint64_t        offset;       /* PARTIAL */
} bc_hub_reply_t;

/*
 * Parse the body of a 200 answer to POST /clips/query:
 *   {"missing":["p",...],"partial":[{"path":"p","offset":N},...],"rejected":[{"path":"p","reason":"r"},...]}
 * "missing" and "partial" must be present (anything not named counts as held,
 * so a body without them must not be taken as "all held"); "rejected" and
 * unknown members are optional. Path strings are unescaped into strbuf.
 *   BC_OK            *n replies in out
 *   BC_ERR_ARG       not JSON, or not this shape: apply nothing, ask again later
 *   BC_ERR_NO_SPACE  more replies than max, or more text than strbuf holds
 */
bc_err_t bc_upload_parse_query_answer(const char *json, size_t len, bc_hub_reply_t *out, unsigned max,
                                      unsigned *n, char *strbuf, size_t strbuf_size);

/*
 * Apply a whole answer to the batch that was asked. A clip of the batch that
 * no reply names is held by the hub; replies naming a path that was not asked
 * are ignored. Entries that changed since the batch was made are left alone.
 * Returns the number of entries updated.
 */
unsigned bc_upload_query_apply(bc_cliptab_t *t, const bc_query_item_t *items, unsigned n,
                               const bc_hub_reply_t *replies, unsigned n_replies);

/* Apply the hub's answer for one item. Returns false if the entry changed in
 * the meantime (the answer is then ignored). */
bool bc_upload_query_answer(bc_cliptab_t *t, const bc_query_item_t *item, bc_hub_answer_t answer,
                            uint64_t offset);

/* ---- sending ------------------------------------------------------------- */

typedef struct {
    uint32_t slot;
    uint32_t gen;
    uint32_t day_key;
    uint32_t start_cluster;
    uint32_t mark;                 /* journal mark the clip was last known clean at */
    uint32_t crc32;                /* valid with crc_valid */
    bool     crc_valid;
    uint64_t size;
    uint64_t offset;               /* first byte the hub still needs */
    uint8_t  root;                 /* bc_root_t, for status lines (path says it too) */
    uint8_t  n_ext;
    bool     ext_bounding;
    bc_extent_t ext[BC_CLIP_MAX_EXT];
    char     path[BC_PATH_MAX];
} bc_upload_job_t;

typedef enum {
    BC_UP_STORED = 0,       /* 201: the hub checked and filed the clip */
    BC_UP_ALREADY_HELD,     /* 200: it already held it */
    BC_UP_RESUME_AT,        /* 202, 408, 409: continue from the hub's offset (Upload-Offset) */
    BC_UP_REJECTED,         /* 422: the complete clip failed a check; prove the file again, resend from 0 */
    BC_UP_REJECTED_FINAL,   /* 422 with "final": true: sending this file again cannot help */
    BC_UP_REFUSED,          /* 400 "bad_path", 413: the hub will never take this clip */
    BC_UP_HUB_BUSY,         /* 503, 507: the hub cannot take it now; much later */
    BC_UP_FAILED,           /* connection lost, timeout, 5xx, 401/403, any other 400: try again later */
    BC_UP_SOURCE_CHANGED    /* the file changed or the host wrote into it */
} bc_upload_outcome_t;

/* hub_offset for bc_upload_finish() when the answer carried none: keep the current one. */
#define BC_UPLOAD_OFFSET_UNKNOWN UINT64_MAX

/* 202/408/409 answers in a row that are followed at once; after that the
 * normal back-off applies, so a link that keeps breaking cannot spin. A
 * success, or any other answer, ends the run. */
#define BC_UPLOAD_RESUME_FREE 3u

/* A clip rejected by the hub this many times is quarantined. */
#define BC_UPLOAD_MAX_REJECTS 5u

/* Least wait after a 503 or 507 (the hub sends Retry-After: 60). */
#define BC_UPLOAD_BUSY_MS 60000u

/* Take the newest queued clip whose retry time has come. It becomes
 * "uploading" until bc_upload_finish(). False if there is none. */
bool bc_upload_next(bc_cliptab_t *t, bc_ms_t now, bc_upload_job_t *job);

/* Remember the CRC computed for a job, so that a resumed upload of the same
 * file (same generation) need not read it twice. */
void bc_upload_set_crc(bc_cliptab_t *t, bc_upload_job_t *job, uint32_t crc);

/*
 * Request target of the PUT, relative to the API base:
 *   /clips/<path percent-encoded, '/' kept>?offset=<job->offset>
 * Returns the length, 0 if it does not fit.
 */
size_t bc_upload_put_target(const bc_upload_job_t *job, char *buf, size_t buf_size);

/* Header values of the PUT. */
typedef struct {
    char upload_length[21];        /* "Upload-Length": decimal size of the whole clip */
    char content_length[21];       /* "Content-Length": size - offset */
    char crc32[9];                 /* "X-Clip-Crc32": 8 lower-case hex digits */
} bc_put_headers_t;

/* False if the job has no CRC yet. */
bool bc_upload_put_headers(const bc_upload_job_t *job, bc_put_headers_t *out);

/* What the body of a PUT answer says. */
typedef struct {
    bool     has_offset;           /* "offset" was present */
    uint64_t offset;
    bool     final;                /* "final": true (422) */
    char     error[32];            /* "error", truncated; empty if none */
} bc_put_answer_t;

/* Parse the JSON body of a PUT answer. The Upload-Offset header, when present,
 * takes precedence over the body's "offset". False if the body is not a JSON
 * object (out is then all zero: no offset, not final). */
bool bc_upload_parse_put_answer(const char *json, size_t len, bc_put_answer_t *out);

/*
 * Report how the upload went. hub_offset is the hub's Upload-Offset for
 * RESUME_AT and HUB_BUSY, or BC_UPLOAD_OFFSET_UNKNOWN.
 *
 * After BC_UP_REJECTED or BC_UP_SOURCE_CHANGED the clip has to be proven again
 * from the card (two fresh sightings): call bc_drive_request_scan(), or the
 * next scan waits for a host write or the 5-minute scan. After BC_UP_FAILED or
 * BC_UP_HUB_BUSY, also back the whole link off (bc_backoff_fail).
 *
 * When the PUT got no answer at all, do as the hub's reference client does:
 * HEAD the clip; X-Complete 1 -> ALREADY_HELD, 200 -> RESUME_AT with its
 * Upload-Offset, 404 -> RESUME_AT with 0, no answer -> FAILED.
 */
void bc_upload_finish(bc_cliptab_t *t, const bc_upload_job_t *job, bc_upload_outcome_t outcome,
                      uint64_t hub_offset, bc_ms_t now);

/* HTTP status of the PUT to an outcome. ans: the parsed answer body (its
 * "final" decides a 422, its "error" a 400), or NULL when there was none.
 * Only a 400 whose error is "bad_path" refuses the clip; any other 400 is a
 * malformed request (a device fault that would hit every clip) and is
 * BC_UP_FAILED. A status below 0 (no answer at all) is BC_UP_FAILED. */
bc_upload_outcome_t bc_upload_outcome_from_http(int status, const bc_put_answer_t *ans);

const char *bc_upload_outcome_str(bc_upload_outcome_t o);

/* Delay before retry number `attempts` (1-based): 1, 2, 5, 10, then 30 s. */
uint32_t bc_upload_backoff_ms(unsigned attempts);

/* Nothing ready, queued or uploading ("upload queue empty" for cleanup). */
bool bc_upload_queue_empty(bc_cliptab_t *t);

/* "%XX" every byte of a path except unreserved characters and '/' (what
 * Python's urllib.parse.quote(path, safe="/") does). Returns the length, 0 if
 * it does not fit. */
size_t bc_url_encode_path(const char *path, char *buf, size_t buf_size);

/* ---- the hub link as a whole ------------------------------------------------ */

/*
 * Back-off for the hub as a whole (connection refused, timeouts, 5xx on the
 * query): the same 1, 2, 5, 10, 30 s steps as the events channel (design
 * 4.4). Per-clip back-off (bc_upload_finish) stops one bad clip from blocking
 * the queue; this one stops an outage from being hammered.
 */
typedef struct {
    uint8_t failures;
    bc_ms_t next_ms;
} bc_backoff_t;

void bc_backoff_reset(bc_backoff_t *b);
void bc_backoff_fail(bc_backoff_t *b, bc_ms_t now);
bool bc_backoff_due(const bc_backoff_t *b, bc_ms_t now);

/* ---- reading a clip ------------------------------------------------------ */

typedef struct {
    bc_fs_t fs;
    const bc_journal_t *journal;
    bc_upload_job_t job;
    bool open;
} bc_clip_reader_t;

/*
 * Mount fs afresh (use a volume object of its own, not the scan's), open the
 * job's file and check that it is still the file that was validated.
 *   BC_ERR_STATE    size, first cluster or extents differ
 *   BC_ERR_ABORTED  the journal shows a host write into the file since job->mark
 *   other           filesystem errors
 * On any error the reader is closed again. journal may be NULL.
 */
bc_err_t bc_clip_reader_open(bc_clip_reader_t *r, bc_fs_t fs, const bc_journal_t *journal,
                             const bc_upload_job_t *job);

/* Read len bytes at offset. BC_ERR_ABORTED if the host wrote into the file
 * before the read finished; the data must then be thrown away. */
bc_err_t bc_clip_reader_read(bc_clip_reader_t *r, uint64_t offset, void *buf, uint32_t len);

/* CRC-32 of the whole file, read through a scratch buffer. */
bc_err_t bc_clip_reader_crc32(bc_clip_reader_t *r, void *scratch, uint32_t scratch_len, uint32_t *crc);

/* A last look at the journal after the final byte was sent. */
bc_err_t bc_clip_reader_check(const bc_clip_reader_t *r);

void bc_clip_reader_close(bc_clip_reader_t *r);

/* The outcome to report when a reader call failed: SOURCE_CHANGED for
 * BC_ERR_STATE / BC_ERR_ABORTED / BC_ERR_NOT_FOUND, FAILED otherwise (card or
 * filesystem trouble: try again later). */
bc_upload_outcome_t bc_upload_outcome_from_reader(bc_err_t err);

#ifdef __cplusplus
}
#endif

#endif /* BC_UPLOAD_H */
