/* The clip upload (technical approach 3.6 "Ledger" and 4.2): ask the hub in batches which
 * ready clips it lacks, then send them newest first with resumable PUTs.
 * SPDX-License-Identifier: MIT
 *
 * The loop is test_host/tests/test_e2e.c's dev_query() and dev_upload_one(), with
 * esp_http_client instead of the hub stand-in and the body streamed from the card in 8 KiB
 * chunks (one SD lock hold each) instead of read into memory. Every decision is blink_core's
 * (bc_upload.h): the batch, the request target and headers, the answer to outcome mapping,
 * the per-clip and whole-link back-off. When a PUT gets no answer at all the hub is asked with
 * HEAD where it got to, as hub/tools/display_protocol.py's upload_clip() does.
 *
 * Task: core 0, priority 3, 8 KiB PSRAM stack (resource plan 3.11). */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool     enabled;
    bool     busy;
    uint32_t stored;              /* 201 this boot */
    uint32_t held;                /* 200: the hub already had it */
    uint32_t failed;              /* attempts that ended FAILED or HUB_BUSY */
    uint32_t refused;             /* REJECTED_FINAL / REFUSED */
    uint32_t queries;
    uint64_t bytes;               /* body bytes sent */
    uint8_t  link_failures;       /* the whole-link back-off step */
    char     last_path[72];       /* tail of the last finished clip's path */
    char     last_outcome[20];
    int64_t  last_epoch;          /* wall time of the last outcome, 0 = unknown */
    uint8_t  last_root;           /* bc_root_t of that clip (the tail may have lost the prefix) */
    char     cur_path[72];
    uint8_t  cur_root;
    uint64_t cur_pos, cur_size;
} clip_upload_status_t;

/* Reader volume and buffers. app_main (before the task starts). */
esp_err_t clip_upload_init(void);
/* Boot step 7. */
esp_err_t clip_upload_start(void);
/* Wake the task (new ready clips, Wi-Fi up). Any task. */
void clip_upload_kick(void);
void clip_upload_get_status(clip_upload_status_t *out);

#ifdef __cplusplus
}
#endif
