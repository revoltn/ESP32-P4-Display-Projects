/* Live view: the session task. See live_session.h.
 * SPDX-License-Identifier: MIT
 *
 * Session flow after spike S4's control task (app_main.c start_session/end_session), with the
 * hub's REST side added: POST /live before the sockets, DELETE /live/<sid> when the display ends
 * the session. Message shapes are blink_core's (bc_hubmsg.h, bc_live.h; PC-tested). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "app.h"
#include "bc_hubmsg.h"
#include "bc_live.h"
#include "bc_upload.h"
#include "board_display.h"
#include "evlog.h"
#include "hub_client.h"
#include "live_audio.h"
#include "live_session.h"
#include "live_video.h"
#include "media_jpeg.h"
#include "settings.h"
#include "ui.h"
#include "ui_live.h"
#include "wifi_mgr.h"

static const char *TAG = "live";

#define TASK_STACK        6144            /* PSRAM: HTTP and sockets only, never flash */
#define TASK_PRIO         5
#define CORE              1
#define QUEUE_LEN         16
#define POLL_MS           200
#define POST_TIMEOUT_MS   15000
#define DELETE_TIMEOUT_MS 5000
#define CONNECT_MS        10000           /* the hub drops a viewer not connected within 10 s */
#define FIRST_FRAME_MS    45000           /* the hub gives up after 30 s (no_video); this is the backstop */
#define SILENCE_MS        15000           /* the hub sends a "live" message every 5 s */
#define WINDOW_MS         5000
#define BODY_CAP          2048
#define AUDIO_RATE        16000
#define URI_CAP           192

enum { M_OPEN = 100, M_STOP, M_TOUCH };   /* besides live_ev_t */

typedef struct {
    int      kind;
    uint32_t gen;
    int      a, b;
    char    *text;
    char     camera[BC_ID_MAX];
    char     name[BC_LABEL_MAX];
} ls_msg_t;

static QueueHandle_t s_q;
static bool s_ready;

/* published (s_mux); plain data in PSRAM, never touched from an ISR */
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static EXT_RAM_BSS_ATTR live_status_t s_pub;   /* zero = idle; remaining_s is only read while a session runs */
static int64_t s_remaining_at_ms;
static bc_live_limit_t s_limit;                /* the doorbell limit; written by the session task */
static bc_livecfg_t s_cfg;
static bool s_cfg_set;

/* session task only */
static uint32_t s_gen;
static EXT_RAM_BSS_ATTR bc_live_start_t s_start;
static EXT_RAM_BSS_ATTR char s_headers[SET_ID_MAX + SET_KEY_MAX + 40];
static int64_t s_t_open_ms;
static int64_t s_deadline_ms;
static int64_t s_next_window_ms;
static bc_rate_t s_rate;
static char *s_body;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

const char *live_state_str(live_state_t s)
{
    switch (s) {
    case LIVE_REQUESTING: return "requesting";
    case LIVE_CONNECTING: return "connecting";
    case LIVE_STARTING:   return "starting";
    case LIVE_STREAMING:  return "streaming";
    case LIVE_STOPPING:   return "stopping";
    default:              return "idle";
    }
}

static void set_state(live_state_t st)
{
    taskENTER_CRITICAL(&s_mux);
    s_pub.state = st;
    taskEXIT_CRITICAL(&s_mux);
}

static live_state_t get_state(void)
{
    live_state_t st;
    taskENTER_CRITICAL(&s_mux);
    st = s_pub.state;
    taskEXIT_CRITICAL(&s_mux);
    return st;
}

static bool running(live_state_t st)
{
    return st == LIVE_CONNECTING || st == LIVE_STARTING || st == LIVE_STREAMING;
}

/* ---------- public, any task ---------- */

bool live_available(void)
{
    return s_ready;
}

bool live_active(void)
{
    return get_state() != LIVE_IDLE;
}

void live_session_post(live_ev_t ev, uint32_t gen, int a, int b, char *text)
{
    ls_msg_t m = { .kind = (int)ev, .gen = gen, .a = a, .b = b, .text = text };
    if (s_q == NULL || xQueueSend(s_q, &m, 0) != pdTRUE) {
        free(text);
    }
}

static bool open_session(const char *camera_id, const char *name, bool by_doorbell, const char **why)
{
    const char *no = NULL;
    if (!s_ready) {
        no = "Live view is not available on this display";
    } else if (camera_id == NULL || camera_id[0] == '\0') {
        no = "No camera on this tile";
    } else if (!settings_provisioned() || !wifi_mgr_is_connected()) {
        no = "Live view needs Wi-Fi and the hub";
    }
    if (no != NULL) {
        if (why != NULL) {
            *why = no;
        }
        return false;
    }
    ls_msg_t m = { .kind = M_OPEN, .a = by_doorbell ? 1 : 0 };
    strlcpy(m.camera, camera_id, sizeof(m.camera));
    strlcpy(m.name, name != NULL && name[0] != '\0' ? name : camera_id, sizeof(m.name));
    bool ok = false;
    taskENTER_CRITICAL(&s_mux);
    if (s_pub.state == LIVE_IDLE) {
        s_pub.state = LIVE_REQUESTING;     /* from now on live_active(): a second tap is refused */
        memcpy(s_pub.camera, m.camera, sizeof(s_pub.camera));
        memcpy(s_pub.name, m.name, sizeof(s_pub.name));
        s_pub.remaining_s = -1;
        ok = true;
    }
    taskEXIT_CRITICAL(&s_mux);
    if (!ok) {
        if (why != NULL) {
            *why = "Live view is already open";
        }
        return false;
    }
    if (xQueueSend(s_q, &m, 0) != pdTRUE) {
        set_state(LIVE_IDLE);
        if (why != NULL) {
            *why = "Busy, try again";
        }
        return false;
    }
    return true;
}

bool live_open(const char *camera_id, const char *name, const char **why)
{
    return open_session(camera_id, name, false, why);
}

void live_touch(void)
{
    ls_msg_t m = { .kind = M_TOUCH };
    bool doorbell;
    taskENTER_CRITICAL(&s_mux);
    doorbell = s_limit.doorbell;
    taskEXIT_CRITICAL(&s_mux);
    if (doorbell && s_q != NULL) {
        xQueueSend(s_q, &m, 0);            /* only a doorbell session cares: no queue traffic per tap otherwise */
    }
}

void live_stop(void)
{
    ls_msg_t m = { .kind = M_STOP };
    if (s_q != NULL) {
        xQueueSend(s_q, &m, 0);
    }
}

void live_set_config(const bc_livecfg_t *cfg)
{
    if (cfg == NULL) {
        return;
    }
    taskENTER_CRITICAL(&s_mux);
    s_cfg = *cfg;
    s_cfg_set = true;
    taskEXIT_CRITICAL(&s_mux);
}

void live_on_doorbell(const char *camera_id, const char *name)
{
    bool want;
    taskENTER_CRITICAL(&s_mux);
    want = s_cfg_set && s_cfg.auto_open_doorbell;
    taskEXIT_CRITICAL(&s_mux);
    if (!want || live_active()) {
        return;
    }
    const char *why = NULL;
    if (open_session(camera_id, name, true, &why)) {
        evlog(EV_HUB, "live: doorbell %.24s opens live view", camera_id);
    } else if (why != NULL) {
        ESP_LOGI(TAG, "doorbell: no live view (%s)", why);
    }
}

void live_get_status(live_status_t *out)
{
    int64_t at;
    bc_live_limit_t lim;
    taskENTER_CRITICAL(&s_mux);
    *out = s_pub;
    at = s_remaining_at_ms;
    lim = s_limit;
    taskEXIT_CRITICAL(&s_mux);
    if (out->remaining_s >= 0 && at > 0) {
        int64_t left = (int64_t)out->remaining_s - (now_ms() - at) / 1000;
        out->remaining_s = left > 0 ? (int32_t)left : 0;
    }
    out->doorbell = out->state != LIVE_IDLE && lim.doorbell;
    out->doorbell_s = lim.limit_s;
    if (out->state != LIVE_IDLE) {
        /* the strip counts down to whichever end comes first */
        out->remaining_s = bc_live_countdown_s(out->remaining_s, bc_live_limit_left_s(&lim, (bc_ms_t)now_ms()));
    }
}

/* ---------- session task ---------- */

static void finish(const char *msg, bool failed)
{
    taskENTER_CRITICAL(&s_mux);
    strlcpy(s_pub.last_end, msg != NULL ? msg : "stopped", sizeof(s_pub.last_end));
    s_pub.sessions++;
    if (failed) {
        s_pub.failed++;
    }
    s_pub.state = LIVE_IDLE;
    s_pub.remaining_s = -1;
    s_pub.audio_up = false;
    s_pub.audio_heard = false;
    s_pub.reduced = false;
    s_pub.shown_fps10 = 0;
    s_pub.kbit_s = 0;
    s_remaining_at_ms = 0;
    bc_live_limit_open(&s_limit, false, 0);
    taskEXIT_CRITICAL(&s_mux);
}

static void send_delete(void)
{
    char enc[BC_LIVE_SID_MAX * 3];
    char path[BC_LIVE_SID_MAX * 3 + 8];
    if (s_start.sid[0] == '\0' || bc_url_encode_path(s_start.sid, enc, sizeof(enc)) == 0) {
        return;
    }
    snprintf(path, sizeof(path), "/live/%s", enc);
    hub_req_t req = { .method = "DELETE", .path = path, .timeout_ms = DELETE_TIMEOUT_MS };
    hub_resp_t resp;
    hub_resp_init(&resp, NULL, 0);
    hub_request(&req, &resp);
    if (resp.status != 204 && resp.status != 200 && resp.status != 404) {
        ESP_LOGW(TAG, "DELETE %s: %d", path, resp.status);
    }
}

/* Back to the summary. msg: what the screen says (NULL = nothing, the user stopped it);
 * delete_it: the display ends the session, so the hub is told (DELETE) before the sockets go. */
static void end_session(const char *msg, bool delete_it, bool failed)
{
    set_state(LIVE_STOPPING);
    s_gen++;                               /* events of this session's sockets are stale now */
    live_video_stop_frames();              /* no decode after this: the band is LVGL's again */
    live_audio_stop();
    ui_live_leave(msg);
    if (delete_it) {
        send_delete();
    }
    live_video_close();
    live_audio_close();
    wifi_mgr_set_power_save(true);         /* back to the default */
    live_video_stats_t vs;
    live_video_get_stats(&vs);
    if (msg != NULL) {
        evlog(EV_HUB, "live: %.40s (%lu shown)", msg, (unsigned long)vs.shown);
    } else {
        evlog(EV_HUB, "live: stopped (%lu shown)", (unsigned long)vs.shown);
    }
    memset(&s_start, 0, sizeof(s_start));
    finish(msg, failed);
}

/* The POST /live error, as a sentence for the summary. */
static void open_failed(const hub_resp_t *resp)
{
    char msg[BC_LIVE_TEXT_MAX + 32];
    bc_hub_error_t e;
    if (resp->status < 0) {
        snprintf(msg, sizeof(msg), "Live view: the hub is not reachable");
    } else if (resp->body != NULL && bc_hub_parse_error(resp->body, resp->body_len, &e) == BC_OK) {
        if (e.detail[0] != '\0') {
            snprintf(msg, sizeof(msg), "%s", e.detail);
        } else if (e.retry_after_s > 0) {
            snprintf(msg, sizeof(msg), "Live view: %s, try again in %lld s", e.error, (long long)e.retry_after_s);
        } else {
            snprintf(msg, sizeof(msg), "Live view refused: %s", e.error);
        }
        evlog_warn(EV_HUB, "live: %d %.24s", resp->status, e.error);
    } else {
        snprintf(msg, sizeof(msg), "Live view failed (HTTP %d)", resp->status);
        evlog_warn(EV_HUB, "live: POST /live %d", resp->status);
    }
    ui_toast(msg, 6000);
    finish(msg, true);
}

static void do_open(const ls_msg_t *m)
{
    bc_livecfg_t cfg;
    taskENTER_CRITICAL(&s_mux);
    cfg = s_cfg;
    taskEXIT_CRITICAL(&s_mux);
    s_gen++;
    const uint32_t gen = s_gen;
    taskENTER_CRITICAL(&s_mux);
    bc_live_limit_open(&s_limit, m->a != 0, cfg.doorbell_s);
    taskEXIT_CRITICAL(&s_mux);
    bc_rate_init(&s_rate, cfg.quality, cfg.fps_max);
    unsigned q = 0, fps = 0;
    bc_rate_at(&s_rate, 0, &q, &fps);

    char body[256];
    size_t len = bc_live_request_body(m->camera, LIVE_FRAME_W, LIVE_FRAME_H, LIVE_ROTATION, cfg.fit, fps, q, AUDIO_RATE,
                                      body, sizeof(body));
    char wait[BC_LABEL_MAX + 32];
    snprintf(wait, sizeof(wait), "Starting live view: %s", m->name);
    ui_toast(wait, POST_TIMEOUT_MS);
    s_t_open_ms = now_ms();
    hub_req_t req = {
        .method = "POST",
        .path = "/live",
        .content_type = "application/json",
        .body = body,
        .body_len = len,
        .timeout_ms = POST_TIMEOUT_MS,
    };
    hub_resp_t resp;
    hub_resp_init(&resp, s_body, BODY_CAP);
    hub_request(&req, &resp);
    if (resp.status != 201 || resp.body_truncated ||
        bc_live_parse_start(resp.body, resp.body_len, &s_start) != BC_OK) {
        memset(&s_start, 0, sizeof(s_start));
        if (resp.status == 201) {
            ui_toast("Live view: the hub's answer was not understood", 6000);
            evlog_warn(EV_HUB, "live: 201 not understood");
            finish("the hub's answer was not understood", true);
            return;
        }
        open_failed(&resp);
        return;
    }
    evlog(EV_HUB, "live: %.24s %.20s (q %u, %u fps%s)", m->camera, s_start.sid, q, fps,
          m->a != 0 ? ", doorbell" : "");

    /* the live screen, then both sockets at once */
    ui_toast("", 0);
    ui_live_enter(m->name);
    wifi_mgr_set_power_save(false);        /* no DTIM sleep between frames (S4 ran this way) */
    taskENTER_CRITICAL(&s_mux);
    s_pub.state = LIVE_CONNECTING;
    s_pub.q = q;
    s_pub.fps = fps;
    s_pub.reduced = false;
    s_pub.audio_up = false;
    s_pub.audio_heard = false;
    s_pub.remaining_s = -1;
    taskEXIT_CRITICAL(&s_mux);
    s_deadline_ms = now_ms() + CONNECT_MS;

    settings_t set;
    settings_get(&set);
    char host[64];
    int port = 80;
    settings_parse_hub_url(set.hub_url, host, sizeof(host), &port);
    snprintf(s_headers, sizeof(s_headers), "X-Device-Id: %s\r\nX-Api-Key: %s\r\n", set.dev_id, set.dev_key);
    memset(&set, 0, sizeof(set));
    char uri[URI_CAP];
    esp_err_t err = ESP_FAIL;
    if (hub_client_ws_uri(s_start.video_ws, uri, sizeof(uri))) {
        err = live_video_open(uri, s_headers, (uint16_t)port, gen);
    }
    if (err == ESP_OK) {
        if (s_start.audio_ws[0] != '\0' && hub_client_ws_uri(s_start.audio_ws, uri, sizeof(uri))) {
            live_audio_open(uri, s_headers, gen);
        } else {
            live_audio_open(NULL, NULL, gen);
        }
    }
    memset(s_headers, 0, sizeof(s_headers));   /* the clients keep their own copies */
    if (err != ESP_OK) {
        end_session("Live view: could not open the stream", true, true);
    }
}

static void handle_text(const char *text, size_t len)
{
    bc_live_msg_t lm;
    if (bc_live_parse_msg(text, len, &lm) != BC_OK) {
        ESP_LOGW(TAG, "hub message not understood (%u bytes)", (unsigned)len);
        return;
    }
    if (lm.sid[0] != '\0' && strcmp(lm.sid, s_start.sid) != 0) {
        return;                            /* another session's */
    }
    if (lm.remaining_s >= 0) {
        taskENTER_CRITICAL(&s_mux);
        s_pub.remaining_s = lm.remaining_s;
        s_remaining_at_ms = now_ms();
        taskEXIT_CRITICAL(&s_mux);
    }
    if (lm.state != BC_LIVE_ENDED && lm.state != BC_LIVE_ERROR) {
        return;                            /* starting / streaming: the first frame decides */
    }
    char msg[BC_LIVE_TEXT_MAX + 32];
    const char *known = bc_live_reason_text(lm.reason);
    if (known != NULL) {
        snprintf(msg, sizeof(msg), "%s", known);
    } else if (lm.detail[0] != '\0') {
        snprintf(msg, sizeof(msg), "%s", lm.detail);
    } else if (lm.reason[0] != '\0') {
        snprintf(msg, sizeof(msg), "Live view ended (%s)", lm.reason);
    } else {
        snprintf(msg, sizeof(msg), "Live view ended");
    }
    bool user_like = strcmp(lm.reason, "cap") == 0 || strcmp(lm.reason, "stopped") == 0;
    end_session(msg, false, !user_like && lm.state == BC_LIVE_ERROR);   /* the hub closes the sockets */
}

static void video_down(int kind, int code)
{
    char msg[80];
    if (kind == LIVE_DOWN_REJECTED) {
        snprintf(msg, sizeof(msg), "The hub refused the live stream (HTTP %d)", code);
    } else if (kind == LIVE_DOWN_CLOSED) {
        snprintf(msg, sizeof(msg), "The hub closed the live stream");
    } else {
        snprintf(msg, sizeof(msg), "Lost the connection to the hub");
    }
    end_session(msg, true, true);
}

static void handle(const ls_msg_t *m)
{
    live_state_t st = get_state();
    if (m->kind == M_OPEN) {
        if (st == LIVE_REQUESTING) {
            do_open(m);
        }
        return;
    }
    if (m->kind == M_STOP) {
        if (running(st)) {
            end_session(NULL, true, false);
        }
        return;
    }
    if (m->kind == M_TOUCH) {
        bool converted = false;
        if (running(st)) {
            taskENTER_CRITICAL(&s_mux);
            converted = bc_live_limit_touch(&s_limit);
            taskEXIT_CRITICAL(&s_mux);
        }
        if (converted) {
            evlog(EV_HUB, "live: touched, the doorbell session runs to the cap");
        }
        return;
    }
    if (m->gen != s_gen || !running(st)) {
        return;                            /* left over from a session that is over */
    }
    switch ((live_ev_t)m->kind) {
    case LIVE_EV_VIDEO_UP:
        if (st == LIVE_CONNECTING) {
            set_state(LIVE_STARTING);
            s_deadline_ms = now_ms() + FIRST_FRAME_MS;
        }
        break;
    case LIVE_EV_VIDEO_TEXT:
        if (m->text != NULL) {
            handle_text(m->text, (size_t)m->a);
        }
        break;
    case LIVE_EV_FIRST_FRAME:
        if (st != LIVE_STREAMING) {
            set_state(LIVE_STREAMING);
            taskENTER_CRITICAL(&s_mux);
            bc_live_limit_picture(&s_limit, (bc_ms_t)now_ms());   /* a doorbell session's clock starts here */
            taskEXIT_CRITICAL(&s_mux);
            live_video_window_t w;
            live_video_take_window(&w);    /* the ladder's windows start with the picture */
            s_next_window_ms = now_ms() + WINDOW_MS;
            evlog(EV_HUB, "live: first frame after %lld ms", (long long)(now_ms() - s_t_open_ms));
            ESP_LOGI(TAG, "streaming: internal RAM free %u (minimum since boot %u, largest %u), DMA largest %u",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
        }
        break;
    case LIVE_EV_VIDEO_DOWN:
        video_down(m->a, m->b);
        break;
    case LIVE_EV_AUDIO_UP:
    case LIVE_EV_AUDIO_DOWN:
        taskENTER_CRITICAL(&s_mux);
        s_pub.audio_up = m->kind == LIVE_EV_AUDIO_UP;
        taskEXIT_CRITICAL(&s_mux);
        break;
    default:
        break;
    }
}

/* Every 5 s of picture: the ladder, and the figures for the strip. */
static void window(void)
{
    live_video_window_t w;
    live_video_take_window(&w);
    uint32_t el = w.elapsed_ms > 0 ? w.elapsed_ms : 1;
    uint32_t busy_pm = (uint32_t)((uint64_t)w.busy_ms * 1000u / el);
    unsigned q = 0, fps = 0;
    bool changed = bc_rate_window(&s_rate, w.received, w.replaced, busy_pm);
    bc_rate_at(&s_rate, s_rate.step, &q, &fps);
    if (changed) {
        char js[48];
        size_t n = bc_live_set(q, fps, js, sizeof(js));
        if (n > 0) {
            live_video_send_text(js, n);
        }
        ESP_LOGI(TAG, "picture %s: q %u, %u fps (%lu received, %lu replaced, busy %lu permille)",
                 bc_rate_reduced(&s_rate) ? "reduced" : "back to the configuration", q, fps, (unsigned long)w.received,
                 (unsigned long)w.replaced, (unsigned long)busy_pm);
    }
    taskENTER_CRITICAL(&s_mux);
    s_pub.q = q;
    s_pub.fps = fps;
    s_pub.reduced = bc_rate_reduced(&s_rate);
    s_pub.shown_fps10 = (uint32_t)((uint64_t)w.shown * 10000u / el);
    s_pub.kbit_s = (uint32_t)(w.bytes * 8u / el);
    taskEXIT_CRITICAL(&s_mux);
}

static void periodic(void)
{
    live_state_t st = get_state();
    if (!running(st)) {
        return;
    }
    int64_t now = now_ms();
    bool doorbell_due;
    uint16_t doorbell_s;
    taskENTER_CRITICAL(&s_mux);
    s_pub.audio_heard = live_audio_heard();
    doorbell_due = bc_live_limit_due(&s_limit, (bc_ms_t)now);
    doorbell_s = s_limit.limit_s;
    taskEXIT_CRITICAL(&s_mux);
    if (doorbell_due) {
        char msg[64];
        snprintf(msg, sizeof(msg), "Doorbell live view closed after %u s", (unsigned)doorbell_s);
        end_session(msg, true, false);     /* like Stop: DELETE, back to the summary */
    } else if (st == LIVE_CONNECTING && now > s_deadline_ms) {
        end_session("Live view: could not connect to the stream", true, true);
    } else if (st == LIVE_STARTING && now > s_deadline_ms) {
        end_session("No picture from the camera", true, true);
    } else if (st != LIVE_CONNECTING && live_video_ms_since_rx() > SILENCE_MS) {
        end_session("The hub stopped answering", true, true);
    } else if (st == LIVE_STREAMING && now >= s_next_window_ms) {
        s_next_window_ms = now + WINDOW_MS;
        window();
    }
}

static void live_task(void *arg)
{
    (void)arg;
    for (;;) {
        ls_msg_t m;
        if (xQueueReceive(s_q, &m, pdMS_TO_TICKS(POLL_MS)) == pdTRUE) {
            handle(&m);
            free(m.text);
        }
        periodic();
    }
}

esp_err_t live_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }
    if (!board_display_ready()) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    taskENTER_CRITICAL(&s_mux);
    if (!s_cfg_set) {
        bc_livecfg_default(&s_cfg);
    }
    s_pub.remaining_s = -1;
    taskEXIT_CRITICAL(&s_mux);
    size_t int_before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    esp_err_t err = live_video_init();
    if (err != ESP_OK) {
        evlog_err(EV_UI, "live view unavailable: %s", esp_err_to_name(err));
        return err;
    }
    live_audio_init();                     /* without a codec live view runs silent */
    s_body = heap_caps_malloc(BODY_CAP, MALLOC_CAP_SPIRAM);
    s_q = xQueueCreateWithCaps(QUEUE_LEN, sizeof(ls_msg_t), MALLOC_CAP_SPIRAM);
    if (s_body == NULL || s_q == NULL ||
        xTaskCreatePinnedToCoreWithCaps(live_task, "live_ctl", TASK_STACK, NULL, TASK_PRIO, NULL, CORE,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        evlog_err(EV_UI, "live view unavailable: no memory");
        return ESP_ERR_NO_MEM;
    }
    s_ready = true;
    ESP_LOGI(TAG, "ready (sound %s); internal RAM taken %d bytes, %u free", live_audio_ready() ? "on" : "OFF",
             (int)(int_before - heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    return ESP_OK;
}

void live_print_status(void)
{
    live_status_t st;
    live_get_status(&st);
    live_video_stats_t vs;
    live_video_get_stats(&vs);
    live_audio_stats_t as;
    live_audio_get_stats(&as);
    board_display_stats_t ds;
    board_display_get_stats(&ds);
    media_jpeg_stats_t js;
    media_jpeg_get_stats(&js);
    printf("live: %s%s, %s \"%s\"%s; sessions %lu (%lu failed); last end: %s\n", s_ready ? "" : "UNAVAILABLE, ",
           live_state_str(st.state), st.camera[0] ? st.camera : "-", st.name,
           st.doorbell ? " (opened by the doorbell: ends at its limit unless touched)" : "", (unsigned long)st.sessions,
           (unsigned long)st.failed, st.last_end[0] ? st.last_end : "-");
    bc_livecfg_t cfg;
    taskENTER_CRITICAL(&s_mux);
    cfg = s_cfg;
    taskEXIT_CRITICAL(&s_mux);
    printf("  doorbell: auto-open %s, limit %u s\n", cfg.auto_open_doorbell ? "on" : "off", (unsigned)cfg.doorbell_s);
    printf("  asked q %u, %u fps%s; shown %u.%u fps, %lu kbit/s; remaining %ld s\n", st.q, st.fps,
           st.reduced ? " (reduced)" : "", (unsigned)(st.shown_fps10 / 10), (unsigned)(st.shown_fps10 % 10),
           (unsigned long)st.kbit_s, (long)st.remaining_s);
    printf("  video: %s, shown %lu, refused %lu, no buffer %lu, gaps %lu, decode errors %lu, timeouts %lu,"
           " acks failed %lu; decode last %lu avg %lu.%lu max %lu ms\n", vs.in_place ? "in place" : "via copy",
           (unsigned long)vs.shown, (unsigned long)vs.refused, (unsigned long)vs.nobuf, (unsigned long)vs.gaps,
           (unsigned long)vs.decode_errors, (unsigned long)vs.decode_timeouts, (unsigned long)vs.acks_failed,
           (unsigned long)vs.dec_last_ms, (unsigned long)(vs.dec_avg_ms10 / 10), (unsigned long)(vs.dec_avg_ms10 % 10),
           (unsigned long)vs.dec_max_ms);
    printf("  audio: codec %s, volume %d%s, socket %s; frames %lu, bad %lu, underruns %lu, dropped %lu full / %lu trim"
           " / %lu late, gaps %lu, buffered %u ms\n", as.codec_ok ? "ready" : "NOT ready", live_audio_volume(),
           live_audio_muted() ? " (muted)" : "", st.audio_up ? "up" : "down", (unsigned long)as.frames,
           (unsigned long)as.bad, (unsigned long)as.underruns, (unsigned long)as.dropped_full,
           (unsigned long)as.dropped_trim, (unsigned long)as.dropped_late, (unsigned long)as.gaps, as.level_ms);
    printf("  amplifier: %s%s; opened %lu times this boot, %lu failed opens\n", as.amp_on ? "ON" : "off",
           as.amp_hold ? " (held on from the console)" : " (on only during live view)", (unsigned long)as.amp_opens,
           (unsigned long)as.amp_fails);
    printf("  2D-DMA: arbiter %s, LVGL waits failed %lu, flush waits timed out %lu, decoder waits failed %lu;"
           " JPEG timeouts %lu, re-created %lu\n", board_display_arbiter_on() ? "on" : "off",
           (unsigned long)ds.arb_lvgl_waits_failed, (unsigned long)ds.arb_flush_waits_timed_out,
           (unsigned long)js.arb_waits_failed, (unsigned long)js.timeouts, (unsigned long)js.recreates);
    printf("  internal RAM free %u, minimum since boot %u, largest %u; DMA largest %u\n",
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
}
