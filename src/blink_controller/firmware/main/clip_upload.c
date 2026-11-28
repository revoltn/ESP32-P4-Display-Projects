/* The clip upload. See clip_upload.h.
 * SPDX-License-Identifier: MIT */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#include "bc_fatfs_idf.h"

#include "app.h"
#include "clip_scan.h"
#include "clip_upload.h"
#include "evlog.h"
#include "hub_client.h"
#include "sd_card.h"
#include "settings.h"
#include "wifi_mgr.h"

static const char *TAG = "clip_upload";

#define CHUNK            8192u     /* the firmware's transfer chunk: bounds each SD lock hold */
#define TASK_STACK       8192
#define TASK_PRIO        3
#define TASK_CORE        0
#define ANSWER_CAP       (24 * 1024)
#define QUERY_BODY_CAP   (BC_QUERY_BATCH_MAX * (BC_PATH_MAX + 40) + 64)
#define STRBUF_CAP       (BC_QUERY_BATCH_MAX * (BC_PATH_MAX + 1))
#define PUT_ANSWER_CAP   2048
#define TARGET_CAP       (BC_PATH_MAX * 3 + 40)
#define UPLOADS_PER_PASS 8

static TaskHandle_t s_task;
static bc_fatvol_t *s_readvol;     /* the reader's own FatFs volume (the scan has another) */
static uint8_t *s_chunk;           /* 128-byte aligned, DMA-capable: whole sector runs go direct */
static bc_query_item_t *s_items;
static bc_hub_reply_t *s_replies;
static char *s_query_body;
static char *s_answer;
static char *s_strbuf;
static char *s_put_answer;
static bc_backoff_t s_link;
static bool s_ready;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static clip_upload_status_t s_st;

static void path_tail(char *dst, size_t cap, const char *path)
{
    size_t n = strlen(path);
    const char *p = n >= cap ? path + (n - (cap - 1)) : path;
    strlcpy(dst, p, cap);
}

esp_err_t clip_upload_init(void)
{
    s_readvol = heap_caps_calloc(1, sizeof(bc_fatvol_t), MALLOC_CAP_SPIRAM);
    s_chunk = heap_caps_aligned_calloc(128, 1, CHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    if (s_chunk == NULL) {
        s_chunk = heap_caps_aligned_calloc(128, 1, CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    }
    s_items = heap_caps_calloc(BC_QUERY_BATCH_MAX, sizeof(bc_query_item_t), MALLOC_CAP_SPIRAM);
    s_replies = heap_caps_calloc(BC_QUERY_BATCH_MAX, sizeof(bc_hub_reply_t), MALLOC_CAP_SPIRAM);
    s_query_body = heap_caps_malloc(QUERY_BODY_CAP, MALLOC_CAP_SPIRAM);
    s_answer = heap_caps_malloc(ANSWER_CAP, MALLOC_CAP_SPIRAM);
    s_strbuf = heap_caps_malloc(STRBUF_CAP, MALLOC_CAP_SPIRAM);
    s_put_answer = heap_caps_malloc(PUT_ANSWER_CAP, MALLOC_CAP_SPIRAM);
    if (s_readvol == NULL || s_chunk == NULL || s_items == NULL || s_replies == NULL || s_query_body == NULL ||
        s_answer == NULL || s_strbuf == NULL || s_put_answer == NULL) {
        evlog_err(EV_CLIP, "no memory for the uploader");
        return ESP_ERR_NO_MEM;
    }
    if (bc_fatfs_idf_attach(s_readvol, sd_card_blkdev()) != BC_OK) {
        evlog_err(EV_CLIP, "no FatFs drive number for the reader");
        return ESP_ERR_NO_MEM;
    }
    bc_backoff_reset(&s_link);
    s_ready = true;
    return ESP_OK;
}

void clip_upload_kick(void)
{
    if (s_task != NULL) {
        xTaskNotifyGive(s_task);
    }
}

void clip_upload_get_status(clip_upload_status_t *out)
{
    taskENTER_CRITICAL(&s_mux);
    *out = s_st;
    taskEXIT_CRITICAL(&s_mux);
}

/* ---------- asking the hub (dev_query) ---------- */

static void do_query(bc_cliptab_t *tab, const char *volume)
{
    bc_ms_t now = app_now_ms();
    while (bc_backoff_due(&s_link, now)) {
        unsigned n = bc_upload_query_batch(tab, s_items, BC_QUERY_BATCH_MAX);
        unsigned nr = 0;
        if (n == 0) {
            return;
        }
        size_t len = bc_upload_query_json(volume, s_items, n, s_query_body, QUERY_BODY_CAP);
        if (len == 0) {
            return;
        }
        hub_req_t req = {
            .method = "POST",
            .path = "/clips/query",
            .content_type = "application/json",
            .body = s_query_body,
            .body_len = len,
        };
        hub_resp_t resp;
        hub_resp_init(&resp, s_answer, ANSWER_CAP);
        hub_request(&req, &resp);
        taskENTER_CRITICAL(&s_mux);
        s_st.queries++;
        taskEXIT_CRITICAL(&s_mux);
        if (resp.status != 200 || resp.body_truncated ||
            bc_upload_parse_query_answer(resp.body, resp.body_len, s_replies, BC_QUERY_BATCH_MAX, &nr, s_strbuf,
                                         STRBUF_CAP) != BC_OK) {
            /* nothing applied: the clips stay "ready" and are asked about again */
            bc_backoff_fail(&s_link, now);
            if (resp.status != 200) {
                ESP_LOGW(TAG, "clip query: status %d", resp.status);
            }
            return;
        }
        bc_backoff_reset(&s_link);
        (void)bc_upload_query_apply(tab, s_items, n, s_replies, nr);
        now = app_now_ms();
    }
}

/* ---------- sending (dev_upload_one) ---------- */

static void finish(bc_cliptab_t *tab, const bc_upload_job_t *job, bc_upload_outcome_t o, uint64_t off,
                   uint64_t sent)
{
    bc_ms_t now = app_now_ms();
    bc_upload_finish(tab, job, o, off, now);
    clip_scan_after_outcome(o);
    if (o == BC_UP_FAILED || o == BC_UP_HUB_BUSY) {
        bc_backoff_fail(&s_link, now);
    } else {
        bc_backoff_reset(&s_link);
    }
    time_t t = time(NULL);
    taskENTER_CRITICAL(&s_mux);
    s_st.bytes += sent;
    switch (o) {
    case BC_UP_STORED:         s_st.stored++; break;
    case BC_UP_ALREADY_HELD:   s_st.held++; break;
    case BC_UP_FAILED:
    case BC_UP_HUB_BUSY:       s_st.failed++; break;
    case BC_UP_REJECTED_FINAL:
    case BC_UP_REFUSED:        s_st.refused++; break;
    default: break;
    }
    path_tail(s_st.last_path, sizeof(s_st.last_path), job->path);
    s_st.last_root = job->root;
    strlcpy(s_st.last_outcome, bc_upload_outcome_str(o), sizeof(s_st.last_outcome));
    s_st.last_epoch = t > 1735689600 ? (int64_t)t : 0;
    s_st.link_failures = s_link.failures;
    s_st.cur_path[0] = '\0';
    s_st.cur_pos = s_st.cur_size = 0;
    taskEXIT_CRITICAL(&s_mux);
    if (o == BC_UP_STORED || (o == BC_UP_ALREADY_HELD && sent > 0)) {
        /* A 200 after body bytes is usually the hub recognising bytes it holds under another
         * path: a blink_backup/ copy of a clip from blink/, or the other way round. Done either way. */
        /* Serial log only: the hub records every clip, and in the journal these lines pushed
         * everything else out (48 entries lasted under an hour on a busy day). */
        char tail[40];
        path_tail(tail, sizeof(tail), job->path);
        ESP_LOGI(TAG, "%s [%s] %s", o == BC_UP_STORED ? "stored" : "already held",
                 bc_sm2_root_tag((bc_root_t)job->root), tail);
    }
}

/* No answer to the PUT: where did the hub get to? */
static void head_fallback(bc_cliptab_t *tab, const bc_upload_job_t *job, const char *target, const char *volume,
                          const char *upload_length, uint64_t sent)
{
    char path[TARGET_CAP];
    strlcpy(path, target, sizeof(path));
    char *q = strchr(path, '?');
    if (q != NULL) {
        *q = '\0';
    }
    hub_req_t req = {
        .method = "HEAD",
        .path = path,
        .x_volume = volume,
        .upload_length = upload_length,
    };
    hub_resp_t resp;
    hub_resp_init(&resp, NULL, 0);
    hub_request(&req, &resp);
    if (resp.status < 0) {
        finish(tab, job, BC_UP_FAILED, BC_UPLOAD_OFFSET_UNKNOWN, sent);
    } else if (resp.status == 200 && resp.has_complete && resp.complete) {
        finish(tab, job, BC_UP_ALREADY_HELD, job->size, sent);
    } else if (resp.status == 200) {
        finish(tab, job, BC_UP_RESUME_AT, resp.has_upload_offset ? resp.upload_offset : 0, sent);
    } else if (resp.status == 404) {
        finish(tab, job, BC_UP_RESUME_AT, 0, sent);
    } else {
        finish(tab, job, BC_UP_FAILED, BC_UPLOAD_OFFSET_UNKNOWN, sent);
    }
}

static bool upload_one(bc_cliptab_t *tab, const char *volume)
{
    static EXT_RAM_BSS_ATTR bc_upload_job_t job;    /* large (extents + path): kept off the stack */
    static EXT_RAM_BSS_ATTR bc_clip_reader_t rd;
    bc_put_headers_t h;
    char target[TARGET_CAP];
    bc_err_t err;
    bc_ms_t now = app_now_ms();

    if (!clip_scan_upload_allowed() || !bc_backoff_due(&s_link, now) || !bc_upload_next(tab, now, &job)) {
        return false;
    }
    clip_scan_set_uploading(true);
    taskENTER_CRITICAL(&s_mux);
    s_st.busy = true;
    path_tail(s_st.cur_path, sizeof(s_st.cur_path), job.path);
    s_st.cur_root = job.root;
    s_st.cur_pos = job.offset;
    s_st.cur_size = job.size;
    taskEXIT_CRITICAL(&s_mux);

    err = bc_clip_reader_open(&rd, bc_fatvol_fs(s_readvol), clip_scan_journal(), &job);
    if (err == BC_OK && !job.crc_valid) {
        uint32_t crc = 0;
        err = bc_clip_reader_crc32(&rd, s_chunk, CHUNK, &crc);
        if (err == BC_OK) {
            bc_upload_set_crc(tab, &job, crc);
        }
    }
    if (err != BC_OK) {
        bc_clip_reader_close(&rd);
        finish(tab, &job, bc_upload_outcome_from_reader(err), BC_UPLOAD_OFFSET_UNKNOWN, 0);
        goto out;
    }
    if (bc_upload_put_target(&job, target, sizeof(target)) == 0 || !bc_upload_put_headers(&job, &h)) {
        bc_clip_reader_close(&rd);
        finish(tab, &job, BC_UP_FAILED, BC_UPLOAD_OFFSET_UNKNOWN, 0);
        goto out;
    }

    hub_req_t req = {
        .method = "PUT",
        .path = target,
        .content_type = "video/mp4",
        .x_volume = volume,
        .upload_length = h.upload_length,
        .crc32 = h.crc32,
    };
    hub_resp_t resp;
    hub_resp_init(&resp, s_put_answer, PUT_ANSWER_CAP);
    hub_stream_t *stream = hub_stream_open(&req, (size_t)(job.size - job.offset), &resp);
    if (stream == NULL) {
        bc_clip_reader_close(&rd);
        head_fallback(tab, &job, target, volume, h.upload_length, 0);
        goto out;
    }

    /* The body: bytes offset..end. The first chunk ends on an 8 KiB boundary of the file so
     * that every later read starts sector-aligned and goes straight into the DMA buffer. */
    uint64_t pos = job.offset;
    uint64_t sent = 0;
    bool aborted = false;
    while (pos < job.size) {
        uint32_t n = CHUNK - (uint32_t)(pos % CHUNK);
        if ((uint64_t)n > job.size - pos) {
            n = (uint32_t)(job.size - pos);
        }
        err = bc_clip_reader_read(&rd, pos, s_chunk, n);
        if (err != BC_OK) {
            aborted = true;       /* the host wrote into the file: these bytes are never sent */
            break;
        }
        if (!hub_stream_write(stream, s_chunk, n)) {
            break;                /* the hub may have answered early; read it below */
        }
        pos += n;
        sent += n;
        taskENTER_CRITICAL(&s_mux);
        s_st.cur_pos = pos;
        taskEXIT_CRITICAL(&s_mux);
    }
    if (aborted) {
        hub_stream_abort(stream);
        bc_clip_reader_close(&rd);
        finish(tab, &job, bc_upload_outcome_from_reader(err), BC_UPLOAD_OFFSET_UNKNOWN, sent);
        goto out;
    }
    bc_err_t late = bc_clip_reader_check(&rd);
    bc_clip_reader_close(&rd);
    hub_stream_finish(stream);

    if (resp.status < 0) {
        head_fallback(tab, &job, target, volume, h.upload_length, sent);
    } else {
        bc_put_answer_t ans;
        (void)bc_upload_parse_put_answer(resp.body, resp.body_len, &ans);
        uint64_t off = resp.has_upload_offset ? resp.upload_offset
                                              : (ans.has_offset ? ans.offset : BC_UPLOAD_OFFSET_UNKNOWN);
        finish(tab, &job, bc_upload_outcome_from_http(resp.status, &ans), off, sent);
    }
    if (late != BC_OK) {
        /* The host wrote into the clip after its bytes were read: let the scan prove it again. */
        clip_scan_request();
    }

out:
    clip_scan_set_uploading(false);
    taskENTER_CRITICAL(&s_mux);
    s_st.busy = false;
    taskEXIT_CRITICAL(&s_mux);
    return true;
}

/* ---------- the task ---------- */

static void upload_task(void *arg)
{
    (void)arg;
    char volume[9];
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
        bc_cliptab_t *tab = clip_scan_table();
        if (tab == NULL || !settings_provisioned() || !wifi_mgr_is_connected() || !clip_scan_volume(volume)) {
            continue;
        }
        do_query(tab, volume);
        for (int i = 0; i < UPLOADS_PER_PASS && upload_one(tab, volume); i++) {
        }
    }
}

esp_err_t clip_upload_start(void)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_task != NULL) {
        return ESP_OK;
    }
    if (xTaskCreatePinnedToCoreWithCaps(upload_task, "clip_upload", TASK_STACK, NULL, TASK_PRIO, &s_task, TASK_CORE,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    taskENTER_CRITICAL(&s_mux);
    s_st.enabled = true;
    taskEXIT_CRITICAL(&s_mux);
    return ESP_OK;
}
