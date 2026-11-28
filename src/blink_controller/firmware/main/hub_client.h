/* REST calls to the hub with esp_http_client (technical approach 3.7 and 4).
 * SPDX-License-Identifier: MIT
 *
 * One connection per request, as hub/tools/display_protocol.py's HubLink does. Every request
 * carries X-Device-Id and X-Api-Key from the settings; nothing ever sends a Remote-* header.
 * Base path /api/v1. Plain HTTP on the LAN (NFR-SEC-01).
 *
 * The response headers the protocol needs (ETag, Upload-Offset, X-Complete, X-Still-Time) are
 * collected while esp_http_client parses them. Safe to use from several tasks at once (each
 * call has its own client). */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#include "bc_hubmsg.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HUB_TIMEOUT_MS 20000

typedef struct {
    const char *method;          /* "GET", "POST", "PUT", "HEAD", "DELETE" */
    const char *path;            /* below /api/v1, percent-encoded, may carry a query */
    const char *if_none_match;   /* unquoted ETag, or NULL */
    const char *content_type;    /* with a body */
    const void *body;
    size_t      body_len;
    const char *x_volume;        /* clip calls */
    const char *upload_length;   /* HEAD and PUT of a clip */
    const char *crc32;           /* PUT of a clip */
    int         timeout_ms;      /* 0 = HUB_TIMEOUT_MS */
} hub_req_t;

typedef struct {
    int      status;             /* HTTP status; -1 = no answer (connection failed, timeout) */
    char     etag[BC_ETAG_MAX];  /* ETag header, unquoted */
    bool     has_upload_offset;
    uint64_t upload_offset;
    bool     has_complete;
    bool     complete;           /* X-Complete: 1 */
    uint64_t still_time;         /* X-Still-Time, 0 when absent */
    /* body: the caller's buffer, NUL-terminated after the call */
    char    *body;
    size_t   body_cap;
    size_t   body_len;
    bool     body_truncated;
} hub_resp_t;

/* Point resp at a body buffer (may be NULL / 0 when the body is not wanted). */
void hub_resp_init(hub_resp_t *resp, char *body, size_t body_cap);

/* A whole request. ESP_OK when the hub answered (any status); resp->status is -1 otherwise. */
esp_err_t hub_request(const hub_req_t *req, hub_resp_t *resp);

/* A PUT whose body is streamed (the clip upload). */
typedef struct hub_stream hub_stream_t;
/* Connect and send the request line and headers (Content-Length = content_length). NULL when
 * the connection could not be made (resp->status stays -1). */
hub_stream_t *hub_stream_open(const hub_req_t *req, size_t content_length, hub_resp_t *resp);
/* Send part of the body. False once sending failed (the hub may have answered early). */
bool hub_stream_write(hub_stream_t *s, const void *buf, size_t len);
/* Read the answer into the resp given to open, then close. Frees s. */
void hub_stream_finish(hub_stream_t *s);
/* Close without reading an answer (the body was abandoned). Frees s. */
void hub_stream_abort(hub_stream_t *s);

/* Settings complete enough to talk to the hub. */
bool hub_client_configured(void);
/* "ws://host:port" + path (the register answer's events_url). Returns false if the hub
 * address is not set. */
bool hub_client_ws_uri(const char *path, char *out, size_t cap);

#ifdef __cplusplus
}
#endif
