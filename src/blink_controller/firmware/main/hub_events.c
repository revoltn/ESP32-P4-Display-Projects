/* The hub link task. See hub_events.h.
 * SPDX-License-Identifier: MIT
 *
 * The device side of hub/tools/display_protocol.py (register, get_config with ETag,
 * connect_events/read_hello, status_message) on ESP-IDF. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "nvs.h"

#include "alerts.h"
#include "app.h"
#include "board_display.h"
#include "clip_scan.h"
#include "clip_upload.h"
#include "clock_sync.h"
#include "evlog.h"
#include "hub_client.h"
#include "hub_events.h"
#include "live_audio.h"
#include "live_session.h"
#include "ota.h"
#include "sd_card.h"
#include "settings.h"
#include "stills.h"
#include "usb_drive.h"
#include "wifi_mgr.h"

static const char *TAG = "hub_events";

#define TASK_STACK      8192
#define TASK_PRIO       4
#define TASK_CORE       1
#define WS_TASK_STACK   6144
#define WS_TASK_PRIO    5
#define BODY_CAP        (16 * 1024)
#define MAX_CAMERAS     16
#define WS_RX_CAP       4096
#define QUEUE_LEN       16
#define JOURNAL_QLEN    64      /* PSRAM; holds the journal lines written while the link is down */
#define NVS_KEY_CFG     "cfg_json"
#define REBOOT_WAIT_MS  (10 * 60 * 1000)

enum { HM_TEXT = 0, HM_OPEN, HM_CLOSED };

typedef struct {
    uint8_t  kind;
    uint32_t gen;          /* which socket it came from; stale ones are dropped */
    size_t   len;
    char    *text;
} hm_item_t;

static TaskHandle_t s_task;
static QueueHandle_t s_q;
static QueueHandle_t s_jq;
static esp_websocket_client_handle_t s_ws;
static volatile uint32_t s_ws_gen;
static char s_ws_headers[SET_ID_MAX + SET_KEY_MAX + 40];
static EXT_RAM_BSS_ATTR char s_ws_rx[WS_RX_CAP];   /* websocket task only: frame assembly */
static size_t s_ws_rx_len;

static bc_evlink_t s_evl;
static bc_backoff_t s_rest;
static bool s_registered;
static bool s_cfg_needed = true;
static bool s_cams_needed = true;
static bool s_heartbeat_ok;
static bool s_auth_warned;
static uint32_t s_settings_gen;
static char s_events_path[96] = "/api/v1/device/ws";
static char *s_body;
static EXT_RAM_BSS_ATTR char s_status_json[1024];
static EXT_RAM_BSS_ATTR char s_out[640];
static EXT_RAM_BSS_ATTR bc_devcfg_t s_cfg;
static bool s_have_cfg;
static EXT_RAM_BSS_ATTR bc_camera_t s_cams[MAX_CAMERAS];
static EXT_RAM_BSS_ATTR bc_register_ans_t s_reg;
static EXT_RAM_BSS_ATTR bc_hubmsg_t s_msg;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static hub_status_t s_st = { .ws_state = "down", .last_http_status = -1 };
static bool s_have_sleep;
static uint16_t s_sleep_a, s_sleep_b;

/* ---------- small helpers ---------- */

static void set_error(int status, const char *what)
{
    taskENTER_CRITICAL(&s_mux);
    s_st.last_http_status = status;
    strlcpy(s_st.last_error, what != NULL ? what : "", sizeof(s_st.last_error));
    taskEXIT_CRITICAL(&s_mux);
}

static const char *fs_word(bc_fs_type_t t)
{
    switch (t) {
    case BC_FS_EXFAT: return "exfat";
    case BC_FS_FAT32: return "fat32";
    case BC_FS_FAT16: return "fat16";
    case BC_FS_FAT12: return "fat12";
    default:          return "none";
    }
}

/* ---------- configuration: apply, cache ---------- */

static void apply_config(const bc_devcfg_t *c)
{
    clock_sync_set_tz(c->tz_posix);
    uint16_t a = 0, b = 0;
    bool sleep = bc_time_window_parse(c->screen_sleep, &a, &b);
    taskENTER_CRITICAL(&s_mux);
    s_have_sleep = sleep;
    s_sleep_a = a;
    s_sleep_b = b;
    strlcpy(s_st.device_name, c->name, sizeof(s_st.device_name));
    strlcpy(s_st.config_etag, c->etag, sizeof(s_st.config_etag));
    taskEXIT_CRITICAL(&s_mux);
    stills_set_config(c);
    live_set_config(&c->live);
    alerts_set_config(&c->alerts, c->wake_on_motion);   /* wake_on_motion = wake on an alert */
    /* system.card.archive_backup_folder: the cached configuration at boot, then every one fetched
     * after config_changed or a hello with another ETag. The scan follows without a restart. */
    clip_scan_set_backup(c->archive_backup);
}

typedef struct {
    size_t len;
    char json[];
} cfg_job_t;

static void cfg_save_job(void *arg)
{
    cfg_job_t *job = arg;
    nvs_handle_t h;
    if (nvs_open(APP_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_set_blob(h, NVS_KEY_CFG, job->json, job->len) == ESP_OK) {
            nvs_commit(h);
        }
        nvs_close(h);
    }
    free(job);
}

static void cfg_cache(const char *json, size_t len)
{
    cfg_job_t *job = malloc(sizeof(cfg_job_t) + len);
    if (job == NULL) {
        return;
    }
    job->len = len;
    memcpy(job->json, json, len);
    if (!app_run_async(cfg_save_job, job)) {
        free(job);
    }
}

void hub_events_load_cached_config(void)
{
    nvs_handle_t h;
    if (nvs_open(APP_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t len = 0;
    if (nvs_get_blob(h, NVS_KEY_CFG, NULL, &len) == ESP_OK && len > 0 && len <= BODY_CAP) {
        char *buf = heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
        if (buf != NULL && nvs_get_blob(h, NVS_KEY_CFG, buf, &len) == ESP_OK &&
            bc_hubmsg_parse_config(buf, len, &s_cfg) == BC_OK) {
            s_have_cfg = true;
            apply_config(&s_cfg);
            ESP_LOGI(TAG, "cached configuration %s (version %llu)", s_cfg.etag, (unsigned long long)s_cfg.version);
        }
        free(buf);
    }
    nvs_close(h);
}

/* ---------- REST ---------- */

static void do_register(bc_ms_t now)
{
    const app_boot_info_t *bi = app_boot_info();
    char body[384];
    size_t len = bc_hubmsg_register_body(app_version(), APP_HARDWARE, bc_reset_name(bi->reset), LIVE_ROTATION,
                                         board_display_band() != NULL, body, sizeof(body));
    hub_req_t req = {
        .method = "POST",
        .path = "/device/register",
        .content_type = "application/json",
        .body = body,
        .body_len = len,
    };
    hub_resp_t resp;
    hub_resp_init(&resp, s_body, BODY_CAP);
    hub_request(&req, &resp);
    if (resp.status == 200 && bc_hubmsg_parse_register(resp.body, resp.body_len, &s_reg) == BC_OK) {
        clock_sync_from_hub(s_reg.server_time);
        clock_sync_set_tz(s_reg.tz_posix);
        bc_evlink_set_heartbeat(&s_evl, s_reg.heartbeat_s);
        strlcpy(s_events_path, s_reg.events_url, sizeof(s_events_path));
        s_registered = true;
        s_auth_warned = false;
        bc_backoff_reset(&s_rest);
        if (!s_have_cfg || strcmp(s_reg.config_etag, s_cfg.etag) != 0) {
            s_cfg_needed = true;
        }
        s_cams_needed = true;
        taskENTER_CRITICAL(&s_mux);
        s_st.registered = true;
        strlcpy(s_st.hub_version, s_reg.hub_version, sizeof(s_st.hub_version));
        taskEXIT_CRITICAL(&s_mux);
        set_error(200, "");
        evlog(EV_HUB, "registered (hub %s)", s_reg.hub_version);
        return;
    }
    bc_backoff_fail(&s_rest, now);
    if (resp.status == 401 || resp.status == 403) {
        set_error(resp.status, "device id or key refused");
        if (!s_auth_warned) {
            s_auth_warned = true;
            evlog_err(EV_HUB, "hub refused the device id/key (%d)", resp.status);
        }
    } else {
        set_error(resp.status, resp.status < 0 ? "hub not reachable" : "register failed");
    }
}

static void do_config(bc_ms_t now)
{
    hub_req_t req = {
        .method = "GET",
        .path = "/device/config",
        .if_none_match = s_have_cfg ? s_cfg.etag : NULL,
    };
    hub_resp_t resp;
    hub_resp_init(&resp, s_body, BODY_CAP);
    hub_request(&req, &resp);
    if (resp.status == 304) {
        s_cfg_needed = false;
        set_error(304, "");
        return;
    }
    static EXT_RAM_BSS_ATTR bc_devcfg_t fresh;
    if (resp.status == 200 && !resp.body_truncated &&
        bc_hubmsg_parse_config(resp.body, resp.body_len, &fresh) == BC_OK) {
        s_cfg = fresh;
        s_have_cfg = true;
        s_cfg_needed = false;
        apply_config(&s_cfg);
        cfg_cache(resp.body, resp.body_len);
        set_error(200, "");
        evlog(EV_HUB, "configuration %.16s (v%llu)", s_cfg.etag, (unsigned long long)s_cfg.version);
        return;
    }
    bc_backoff_fail(&s_rest, now);
    set_error(resp.status, "configuration fetch failed");
}

static void do_cameras(bc_ms_t now)
{
    hub_req_t req = { .method = "GET", .path = "/cameras" };
    hub_resp_t resp;
    hub_resp_init(&resp, s_body, BODY_CAP);
    hub_request(&req, &resp);
    unsigned n = 0;
    bc_blink_state_t blink = BC_BLINK_UNKNOWN;
    if (resp.status == 200 && !resp.body_truncated &&
        bc_hubmsg_parse_cameras(resp.body, resp.body_len, s_cams, MAX_CAMERAS, &n, &blink) == BC_OK) {
        s_cams_needed = false;
        unsigned kept = n < MAX_CAMERAS ? n : MAX_CAMERAS;
        stills_set_cameras(s_cams, kept, s_have_cfg ? &s_cfg : NULL);
        taskENTER_CRITICAL(&s_mux);
        s_st.cameras = n;
        s_st.blink = blink;
        taskEXIT_CRITICAL(&s_mux);
        set_error(200, "");
        return;
    }
    bc_backoff_fail(&s_rest, now);
    set_error(resp.status, "camera list failed");
}

/* ---------- the events socket ---------- */

static void post_item(uint8_t kind, uint32_t gen, char *text, size_t len)
{
    hm_item_t it = { .kind = kind, .gen = gen, .len = len, .text = text };
    if (xQueueSend(s_q, &it, 0) != pdTRUE) {
        free(text);
    }
}

/* Runs in the websocket client's task. */
static void ws_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)base;
    const uint32_t gen = (uint32_t)(uintptr_t)arg;
    const esp_websocket_event_data_t *d = data;
    switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
        s_ws_rx_len = 0;
        post_item(HM_OPEN, gen, NULL, 0);
        break;
    case WEBSOCKET_EVENT_DISCONNECTED:
    case WEBSOCKET_EVENT_CLOSED:
    case WEBSOCKET_EVENT_ERROR:
        post_item(HM_CLOSED, gen, NULL, 0);
        break;
    case WEBSOCKET_EVENT_DATA:
        /* A text frame larger than the client's buffer arrives as several events with the same
         * opcode and a growing payload_offset. The hub never fragments (opcode 0 frames). */
        if (d == NULL || d->op_code != 0x1 || d->payload_len <= 0 ||
            d->payload_len >= WS_RX_CAP || d->payload_offset < 0 ||
            d->payload_offset + d->data_len > d->payload_len) {
            break;                       /* control frames, binary, or too big for any hub message */
        }
        if (d->payload_offset == 0) {
            s_ws_rx_len = 0;
        }
        memcpy(s_ws_rx + d->payload_offset, d->data_ptr, (size_t)d->data_len);
        s_ws_rx_len = (size_t)(d->payload_offset + d->data_len);
        if (s_ws_rx_len >= (size_t)d->payload_len) {
            char *copy = heap_caps_malloc(s_ws_rx_len + 1, MALLOC_CAP_SPIRAM);
            if (copy != NULL) {
                memcpy(copy, s_ws_rx, s_ws_rx_len);
                copy[s_ws_rx_len] = '\0';
                post_item(HM_TEXT, gen, copy, s_ws_rx_len);
            }
            s_ws_rx_len = 0;
        }
        break;
    default:
        break;
    }
}

static void ws_close(bc_ms_t now)
{
    if (s_ws != NULL) {
        s_ws_gen++;                      /* anything the old socket still posts is ignored */
        esp_websocket_client_destroy(s_ws);
        s_ws = NULL;
        memset(s_ws_headers, 0, sizeof(s_ws_headers));
    }
    bc_evlink_on_closed(&s_evl, now);
}

static void ws_open(bc_ms_t now)
{
    char uri[160];
    settings_t set;
    settings_get(&set);
    if (!hub_client_ws_uri(s_events_path, uri, sizeof(uri))) {
        memset(&set, 0, sizeof(set));
        bc_evlink_on_connecting(&s_evl, now);
        bc_evlink_on_closed(&s_evl, now);
        return;
    }
    snprintf(s_ws_headers, sizeof(s_ws_headers), "X-Device-Id: %s\r\nX-Api-Key: %s\r\n", set.dev_id, set.dev_key);
    memset(&set, 0, sizeof(set));
    s_ws_gen++;
    const esp_websocket_client_config_t cfg = {
        .uri = uri,
        .headers = s_ws_headers,
        .disable_auto_reconnect = true,       /* reconnects follow bc_evlink's back-off */
        .task_prio = WS_TASK_PRIO,
        .task_stack = WS_TASK_STACK,
        .task_name = "ws_events",
        .task_core_id_set = true,
        .task_core_id = TASK_CORE,
        .buffer_size = 2048,
        .network_timeout_ms = 10000,
        .ping_interval_sec = 30,
        .pingpong_timeout_sec = 120,
    };
    bc_evlink_on_connecting(&s_evl, now);
    s_ws = esp_websocket_client_init(&cfg);
    if (s_ws == NULL) {
        bc_evlink_on_closed(&s_evl, now);
        return;
    }
    esp_websocket_register_events(s_ws, WEBSOCKET_EVENT_ANY, ws_event, (void *)(uintptr_t)s_ws_gen);
    if (esp_websocket_client_start(s_ws) != ESP_OK) {
        ws_close(now);
    }
}

static bool ws_send(const char *text, size_t len)
{
    if (s_ws == NULL || len == 0) {
        return false;
    }
    return esp_websocket_client_send_text(s_ws, text, (int)len, pdMS_TO_TICKS(5000)) >= 0;
}

static void send_status(bc_ms_t now)
{
    bc_status_t st;
    bc_status_init(&st);
    st.uptime_s = esp_timer_get_time() / 1000000;
    st.int_free = (int64_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    st.int_min = (int64_t)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    st.dma_largest = (int64_t)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    st.psram_free = (int64_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    int rssi = 0;
    if (wifi_mgr_rssi(&rssi)) {
        st.have_rssi = true;
        st.rssi = rssi;
    }
    wifi_diag_t wd;
    wifi_mgr_get_diag(&wd);
    int wmin = 0, wmax = 0;
    if (wifi_mgr_take_rssi_window(&wmin, &wmax)) {
        st.have_rssi_window = true;
        st.rssi_min = wmin;
        st.rssi_max = wmax;
    }
    st.wifi_drops = wd.drops;
    st.wifi_down_s = wd.down_total_s;
    st.wifi_ps = wd.power_save ? 1 : 0;
    st.amp_on = live_audio_amp_on() ? 1 : 0;
    clip_scan_status_t cs;
    clip_scan_get_status(&cs);
    st.usb_state = bc_drive_state_str(cs.state);
    st.idle_s = cs.idle_s;
    sd_card_info_t ci;
    sd_card_get_info(&ci);
    st.sd_ok = ci.ready ? 1 : 0;
    st.sd_fs = fs_word(cs.fs);
    if (ci.sectors > 0) {
        st.sd_size_mb = (int64_t)(ci.sectors / 2048);
    }
    clip_upload_status_t up;
    clip_upload_get_status(&up);
    st.clips_pending = cs.counts.pending + cs.counts.ready + cs.counts.queued + cs.counts.uploading;
    st.clips_uploaded = up.stored;
    st.clips_failed = cs.counts.quarantined;
    st.live_active = live_active();
    st.firmware = app_version();
    st.safe_mode = 0;
    size_t len = bc_hubmsg_status(&st, s_status_json, sizeof(s_status_json));
    if (!ws_send(s_status_json, len)) {
        ws_close(now);
        return;
    }
    bc_evlink_status_sent(&s_evl, now);
    taskENTER_CRITICAL(&s_mux);
    s_st.statuses_sent++;
    taskEXIT_CRITICAL(&s_mux);
    if (!s_heartbeat_ok && usb_drive_started()) {
        /* Design 3.11: an image is good once USB is up and one heartbeat has gone out. */
        s_heartbeat_ok = true;
        ota_mark_good_async();
    }
}

/* ---------- hub messages ---------- */

static const char *camera_name(const char *id)
{
    for (unsigned i = 0; i < MAX_CAMERAS && i < s_st.cameras; i++) {
        if (strcmp(s_cams[i].id, id) == 0) {
            return s_cams[i].name;
        }
    }
    return id;
}

static void handle_cmd(const bc_hubmsg_t *m)
{
    bool ok = false;
    const char *detail = "unknown op";
    switch (m->op) {
    case BC_CMD_REBOOT:
        ok = true;
        detail = clip_scan_restart_ok() ? "restarting" : "restarting once the Sync Module is idle";
        app_request_restart("hub command", REBOOT_WAIT_MS);
        break;
    case BC_CMD_RESCAN:
        ok = true;
        detail = "scan requested";
        clip_scan_request();
        break;
    case BC_CMD_USB_RECONNECT:
        ok = clip_scan_request_usb_reconnect();
        detail = ok ? "reconnecting (at least 5 s detached)" : "the Sync Module is writing or USB is not up; try later";
        break;
    case BC_CMD_CLEANUP:
        detail = "not supported yet";
        break;
    default:
        break;
    }
    size_t len = bc_hubmsg_cmd_result(m->cmd_id, ok, detail, s_out, sizeof(s_out));
    ws_send(s_out, len);
    taskENTER_CRITICAL(&s_mux);
    s_st.cmds++;
    taskEXIT_CRITICAL(&s_mux);
    evlog(EV_HUB, "cmd %lu %s: %s", (unsigned long)m->cmd_id, m->op_str, ok ? "ok" : "refused");
}

static void handle_text(const char *text, size_t len, bc_ms_t now)
{
    if (bc_hubmsg_parse(text, len, &s_msg) != BC_OK) {
        ESP_LOGW(TAG, "unreadable hub message (%u bytes)", (unsigned)len);
        bc_evlink_on_message(&s_evl, false, now);
        return;
    }
    bc_evlink_on_message(&s_evl, s_msg.type == BC_HM_HELLO, now);
    time_t t = time(NULL);
    taskENTER_CRITICAL(&s_mux);
    s_st.messages++;
    s_st.last_rx_epoch = t > 1735689600 ? (int64_t)t : 0;
    taskEXIT_CRITICAL(&s_mux);

    switch (s_msg.type) {
    case BC_HM_HELLO:
        clock_sync_from_hub(s_msg.ts);
        taskENTER_CRITICAL(&s_mux);
        s_st.blink = s_msg.blink;
        strlcpy(s_st.hub_version, s_msg.hub_version, sizeof(s_st.hub_version));
        taskEXIT_CRITICAL(&s_mux);
        if (!s_have_cfg || strcmp(s_msg.config_etag, s_cfg.etag) != 0) {
            s_cfg_needed = true;
        }
        s_cams_needed = true;            /* events may have been missed while the socket was down */
        break;
    case BC_HM_STILL:
        stills_on_still_event(s_msg.camera, s_msg.etag);
        break;
    case BC_HM_EVENT:
        if (s_msg.camera[0] != '\0' && strcmp(s_msg.kind, "system") != 0) {
            stills_on_motion(s_msg.camera, s_msg.ts);
        }
        alerts_on_event(&s_msg);         /* a fresh clip from the queue: the quiet yellow border */
        break;
    case BC_HM_MOTION:
        alerts_on_motion(&s_msg);        /* immediate movement (Blink push): the quiet green border */
        break;
    case BC_HM_ALERT:
        stills_on_motion(s_msg.camera, s_msg.ts);
        alerts_on_message(&s_msg, camera_name(s_msg.camera));
        break;
    case BC_HM_DOORBELL:
        stills_on_motion(s_msg.camera, s_msg.ts);
        evlog(EV_HUB, "doorbell: %.30s", s_msg.camera);
        alerts_on_message(&s_msg, camera_name(s_msg.camera));
        live_on_doorbell(s_msg.camera, camera_name(s_msg.camera));   /* device.live.auto_open_doorbell */
        break;
    case BC_HM_CONFIG_CHANGED:
        if (!s_have_cfg || strcmp(s_msg.etag, s_cfg.etag) != 0) {
            s_cfg_needed = true;
            s_cams_needed = true;        /* names, order, visibility may have changed */
        }
        break;
    case BC_HM_BLINK:
        taskENTER_CRITICAL(&s_mux);
        s_st.blink = s_msg.blink;
        taskEXIT_CRITICAL(&s_mux);
        /* The hub also sends this when a camera's online or battery state changes. */
        s_cams_needed = true;
        break;
    case BC_HM_CMD:
        handle_cmd(&s_msg);
        break;
    case BC_HM_OTA:
        evlog(EV_HUB, "firmware %.20s offered (no OTA in M1)", s_msg.version);
        break;
    case BC_HM_PING:
    case BC_HM_LIVE:          /* the session's own socket carries what live view needs */
    default:
        break;
    }
}

static void drain_queue(TickType_t wait)
{
    hm_item_t it;
    while (xQueueReceive(s_q, &it, wait) == pdTRUE) {
        wait = 0;
        bc_ms_t now = app_now_ms();
        if (it.gen == s_ws_gen && s_ws != NULL) {
            if (it.kind == HM_OPEN) {
                bc_evlink_on_open(&s_evl, now);
            } else if (it.kind == HM_CLOSED) {
                ws_close(now);
            } else if (it.text != NULL) {
                handle_text(it.text, it.len, now);
            }
        }
        free(it.text);
    }
}

/* Every journal line goes to the hub as a "journal" message; the hub keeps them in the display's
 * log. While the link is down they wait here; when the queue is full the oldest line goes (the
 * device's own ring still has it) and the loss is reported once the link is back. */
static volatile uint32_t s_jdropped;

static void journal_forward(const evlog_entry_t *e)
{
    if (s_jq == NULL) {
        return;
    }
    if (xQueueSend(s_jq, e, 0) != pdTRUE) {
        evlog_entry_t old;
        if (xQueueReceive(s_jq, &old, 0) == pdTRUE) {
            s_jdropped++;
        }
        xQueueSend(s_jq, e, 0);
    }
}

static void drain_journal(void)
{
    evlog_entry_t e;
    if (s_evl.state == BC_EVL_UP && s_jdropped > 0) {
        char note[64];
        snprintf(note, sizeof(note), "%lu journal lines were not forwarded (queue full while offline)",
                 (unsigned long)s_jdropped);
        time_t t = time(NULL);
        size_t len = bc_hubmsg_journal("hub", note, "warn", t > 1735689600 ? (uint64_t)t : 0, s_out, sizeof(s_out));
        if (!ws_send(s_out, len)) {
            return;
        }
        s_jdropped = 0;
    }
    while (s_evl.state == BC_EVL_UP && xQueuePeek(s_jq, &e, 0) == pdTRUE) {
        size_t len = bc_hubmsg_journal(evlog_code_str(e.code), e.text, evlog_level_str(e.level),
                                       e.epoch > 0 ? (uint64_t)e.epoch : 0, s_out, sizeof(s_out));
        if (!ws_send(s_out, len)) {
            return;
        }
        xQueueReceive(s_jq, &e, 0);
    }
}

/* ---------- the task ---------- */

static void hub_task(void *arg)
{
    (void)arg;
    for (;;) {
        drain_queue(pdMS_TO_TICKS(1000));
        bc_ms_t now = app_now_ms();

        uint32_t gen = settings_generation();
        if (gen != s_settings_gen) {
            s_settings_gen = gen;
            s_registered = false;
            s_auth_warned = false;
            bc_backoff_reset(&s_rest);
            if (s_ws != NULL) {
                ws_close(now);
                bc_backoff_reset(&s_evl.backoff);
            }
        }
        bool online = settings_provisioned() && wifi_mgr_is_connected();
        if (!online) {
            if (s_ws != NULL) {
                ws_close(now);
            }
            s_registered = false;
        }
        bc_evlink_enable(&s_evl, online && s_registered);

        if (online) {
            if (!s_registered && bc_backoff_due(&s_rest, now)) {
                do_register(now);
            }
            if (s_registered && s_cfg_needed && bc_backoff_due(&s_rest, now)) {
                do_config(now);
            }
            if (s_registered && s_cams_needed && bc_backoff_due(&s_rest, now)) {
                do_cameras(now);
            }
            if (s_registered && !live_active()) {
                alerts_fetch_pending();   /* the banner's picture first: it is wanted within seconds */
                stills_fetch_pending();   /* both paused during live view: the decoder and Wi-Fi are busy */
            }
            now = app_now_ms();
            switch (bc_evlink_poll(&s_evl, now)) {
            case BC_EVA_CONNECT:
                ws_open(now);
                break;
            case BC_EVA_SEND_STATUS:
                send_status(now);
                break;
            case BC_EVA_CLOSE_NO_HELLO:
                evlog_warn(EV_HUB, "events: no hello within 10 s");
                ws_close(now);
                break;
            case BC_EVA_CLOSE_SILENT:
                evlog_warn(EV_HUB, "events: silent for 120 s");
                ws_close(now);
                break;
            case BC_EVA_CLOSE_STUCK:
                ws_close(now);
                break;
            default:
                break;
            }
            drain_journal();      /* RSSI is sampled by wifi_mgr's own 10 s timer */
        }

        taskENTER_CRITICAL(&s_mux);
        s_st.provisioned = settings_provisioned();
        s_st.registered = s_registered;
        s_st.ws_state = bc_evl_state_str(s_evl.state);
        s_st.ws_connects = s_evl.connects;
        s_st.ws_drops = s_evl.drops;
        taskEXIT_CRITICAL(&s_mux);
    }
}

esp_err_t hub_events_start(void)
{
    if (s_task != NULL) {
        return ESP_OK;
    }
    s_body = heap_caps_malloc(BODY_CAP, MALLOC_CAP_SPIRAM);
    s_q = xQueueCreate(QUEUE_LEN, sizeof(hm_item_t));
    s_jq = xQueueCreateWithCaps(JOURNAL_QLEN, sizeof(evlog_entry_t), MALLOC_CAP_SPIRAM);
    if (s_body == NULL || s_q == NULL || s_jq == NULL) {
        return ESP_ERR_NO_MEM;
    }
    bc_evlink_init(&s_evl, app_now_ms());
    bc_backoff_reset(&s_rest);
    s_settings_gen = settings_generation();
    evlog_set_forward(journal_forward);
    if (xTaskCreatePinnedToCoreWithCaps(hub_task, "hub_link", TASK_STACK, NULL, TASK_PRIO, &s_task, TASK_CORE,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void hub_events_kick(void)
{
    /* the task wakes every second anyway; nothing to do faster */
}

void hub_events_get_status(hub_status_t *out)
{
    taskENTER_CRITICAL(&s_mux);
    *out = s_st;
    taskEXIT_CRITICAL(&s_mux);
    if (out->ws_state == NULL) {
        out->ws_state = "down";
    }
}

bool hub_events_screen_sleep(uint16_t *start_min, uint16_t *end_min)
{
    bool have;
    taskENTER_CRITICAL(&s_mux);
    have = s_have_sleep;
    *start_min = s_sleep_a;
    *end_min = s_sleep_b;
    taskEXIT_CRITICAL(&s_mux);
    return have;
}

void hub_events_print_status(void)
{
    hub_status_t s;
    hub_events_get_status(&s);
    printf("hub: %s, %s; events %s (%lu connects, %lu drops); %lu status sent, %lu messages, %lu commands\n",
           s.provisioned ? "provisioned" : "NOT provisioned", s.registered ? "registered" : "not registered",
           s.ws_state, (unsigned long)s.ws_connects, (unsigned long)s.ws_drops, (unsigned long)s.statuses_sent,
           (unsigned long)s.messages, (unsigned long)s.cmds);
    printf("  hub version %s, config %s, device name \"%s\", %lu cameras, Blink %s; last HTTP %d %s\n",
           s.hub_version[0] ? s.hub_version : "-", s.config_etag[0] ? s.config_etag : "-", s.device_name,
           (unsigned long)s.cameras, bc_blink_state_str(s.blink), s.last_http_status, s.last_error);
}
