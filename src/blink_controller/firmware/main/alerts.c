/* Alerts on the display. See alerts.h.
 * SPDX-License-Identifier: MIT */
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "esp_attr.h"
#include "esp_log.h"

#include "bc_upload.h"

#include "alerts.h"
#include "app.h"
#include "board_display.h"
#include "clock_sync.h"
#include "evlog.h"
#include "hub_client.h"
#include "live_audio.h"
#include "live_session.h"
#include "media_jpeg.h"
#include "stills.h"
#include "ui_alerts.h"

static const char *TAG = "alerts";

#define IMG_BYTES       ((size_t)ALERT_IMG_W * 192u * 2u)   /* 320x180 4:2:0 decodes to 320x192 */
#define HL_SLOTS        8
#define WAKE_MS         60000
#define PENDING_MAX_MS  60000      /* a banner held back by live view still shows if the alert is this young */
#define FETCH_TRIES     3
#define FETCH_RETRY_MS  4000
#define LOCK_WAIT_MS    500

enum { BN_NONE = 0, BN_PENDING, BN_SHOWN, BN_DONE };

typedef struct {
    bool     valid;
    uint32_t seq;
    bool     doorbell;
    char     camera[BC_ID_MAX];
    char     camera_name[BC_LABEL_MAX];
    char     event[48];
    char     text[BC_TITLE_MAX + 8];
    uint64_t ts;
    int64_t  rx_ms;
    uint8_t  banner;                   /* BN_* */
    int64_t  banner_until;
    uint16_t banner_s;
    bool     strip;                    /* arrived during live view: a line in the strip */
    int64_t  strip_until;
    uint8_t  tries;                    /* picture fetches that failed */
    int64_t  next_try;
} alert_t;

typedef struct {
    bool         used;
    char         camera[BC_ID_MAX];
    bc_hl_kind_t kind;
    uint32_t     gen;
    int64_t      until_ms;
    char         label[24];
    char         title[BC_TITLE_MAX];
    uint64_t     ts;
    int64_t      rx_ms;
} hl_slot_t;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static EXT_RAM_BSS_ATTR bc_alertcfg_t s_cfg;
static bool s_wake_enabled;
static bool s_cfg_set;                 /* the configuration (cached at boot, or fetched) has arrived */
static EXT_RAM_BSS_ATTR alert_t s_alert;
static EXT_RAM_BSS_ATTR hl_slot_t s_hl[HL_SLOTS];
static uint32_t s_seq, s_hl_gen;
static int64_t s_wake_until = -1;
static int64_t s_last_chime_ms = -1;

static uint8_t *s_img[2];
static size_t s_img_cap;
static int s_img_cur = -1;
static uint32_t s_img_seq, s_img_ver;
static uint32_t s_img_w, s_img_h, s_img_stride;

static uint32_t s_n_msgs, s_n_chimes, s_n_pic_ok, s_n_pic_fail;

esp_err_t alerts_init(void)
{
    taskENTER_CRITICAL(&s_mux);
    if (!s_cfg_set) {
        bc_alertcfg_default(&s_cfg);              /* until a configuration arrives: the hub's defaults */
        s_wake_enabled = true;
    }
    taskEXIT_CRITICAL(&s_mux);
    for (int i = 0; i < 2; i++) {
        size_t got = 0;
        s_img[i] = media_jpeg_alloc(IMG_BYTES, true, &got);
        if (s_img[i] == NULL || got < IMG_BYTES) {
            s_img[0] = s_img[1] = NULL;
            evlog_warn(EV_UI, "no PSRAM for the banner picture: banner without picture");
            return ESP_ERR_NO_MEM;
        }
        s_img_cap = got;
    }
    return ESP_OK;
}

void alerts_set_config(const bc_alertcfg_t *cfg, bool wake_on_alert)
{
    taskENTER_CRITICAL(&s_mux);
    s_cfg = *cfg;
    s_cfg_set = true;
    s_wake_enabled = wake_on_alert;
    taskEXIT_CRITICAL(&s_mux);
}

/* ---------- a new alert ---------- */

/* "person" -> "Person"; other words as they are, first letter up. */
static void capitalised(const char *in, char *out, size_t cap)
{
    strlcpy(out, in, cap);
    if (out[0] >= 'a' && out[0] <= 'z') {
        out[0] = (char)(out[0] - 'a' + 'A');
    }
}

/* What the banner says: the hub's title, else "<Label> at <camera>" ("Motion" without a label). */
static void build_text(alert_t *a, const bc_hubmsg_t *m)
{
    if (m->title[0] != '\0') {
        strlcpy(a->text, m->title, sizeof(a->text));
        return;
    }
    char what[24];
    if (a->doorbell) {
        strlcpy(what, "Doorbell", sizeof(what));
    } else if (m->label[0] != '\0') {
        capitalised(m->label, what, sizeof(what));
    } else {
        strlcpy(what, "Motion", sizeof(what));
    }
    snprintf(a->text, sizeof(a->text), "%s at %s", what, a->camera_name);
    bc_utf8_trunc(a->text, sizeof(a->text) - 1);
}

static hl_slot_t *hl_slot_for(const char *camera, int64_t now)
{
    hl_slot_t *free_slot = NULL, *oldest = &s_hl[0];
    for (int i = 0; i < HL_SLOTS; i++) {
        hl_slot_t *s = &s_hl[i];
        if (s->used && strcmp(s->camera, camera) == 0) {
            return s;
        }
        if (free_slot == NULL && (!s->used || now >= s->until_ms)) {
            free_slot = s;
        }
        if (s->until_ms < oldest->until_ms) {
            oldest = s;
        }
    }
    return free_slot != NULL ? free_slot : oldest;
}

/* Offer a highlight to the camera's tile (inside s_mux): it replaces the current one when it is the same
 * or stronger or the current has ended; a weaker one never takes over from one that is on. */
static void hl_offer(const bc_hubmsg_t *m, bc_hl_kind_t kind, uint32_t seconds, int64_t now)
{
    if (kind == BC_HL_NONE || seconds == 0) {
        return;
    }
    hl_slot_t *h = hl_slot_for(m->camera, now);
    if (h->used && strcmp(h->camera, m->camera) == 0 && !bc_hl_wins(h->kind, h->until_ms, kind, now)) {
        return;
    }
    memset(h, 0, sizeof(*h));
    h->used = true;
    strlcpy(h->camera, m->camera, sizeof(h->camera));
    h->kind = kind;
    h->gen = ++s_hl_gen;
    h->until_ms = now + (int64_t)seconds * 1000;
    strlcpy(h->label, m->label, sizeof(h->label));
    strlcpy(h->title, m->title, sizeof(h->title));
    h->ts = m->ts;
    h->rx_ms = now;
}

static void ui_refresh(void)
{
    if (board_display_ready() && board_display_lock(LOCK_WAIT_MS)) {
        ui_alerts_changed();                      /* the highlight at once */
        board_display_unlock();
    }                                             /* else the 1 s timer draws it */
}

/* Quiet highlights: no banner, no chime, no wake. */
void alerts_on_motion(const bc_hubmsg_t *m)
{
    const int64_t now = app_now_ms();
    bc_camera_hl_t cam;
    stills_get_camera_hl(m->camera, &cam);
    taskENTER_CRITICAL(&s_mux);
    hl_offer(m, BC_HL_MOTION, bc_hl_plan(&s_cfg, &cam, BC_HL_MOTION, -1), now);
    taskEXIT_CRITICAL(&s_mux);
    ui_refresh();
}

void alerts_on_event(const bc_hubmsg_t *m)
{
    if (m->camera[0] == '\0' || !bc_hl_event_is_fresh_clip(m->kind, m->src, m->fresh)) {
        return;
    }
    const int64_t now = app_now_ms();
    bc_camera_hl_t cam;
    stills_get_camera_hl(m->camera, &cam);
    taskENTER_CRITICAL(&s_mux);
    hl_offer(m, BC_HL_CLIP, bc_hl_plan(&s_cfg, &cam, BC_HL_CLIP, -1), now);
    taskEXIT_CRITICAL(&s_mux);
    ui_refresh();
}

void alerts_on_message(const bc_hubmsg_t *m, const char *camera_name)
{
    const bool doorbell = m->type == BC_HM_DOORBELL || strcmp(m->kind, "doorbell") == 0;
    const int64_t now = app_now_ms();

    bc_alert_in_t in = {
        .doorbell = doorbell,
        .age_s = -1,
        .minute_of_day = -1,
        .live_active = live_active(),
    };
    stills_get_camera_hl(m->camera, &in.cam_hl);
    if (clock_sync_time_valid()) {
        time_t t = time(NULL);
        struct tm tm;
        clock_sync_localtime(&t, &tm);
        in.minute_of_day = tm.tm_hour * 60 + tm.tm_min;
        if (m->ts > 0) {
            in.age_s = (int64_t)t > (int64_t)m->ts ? (int64_t)t - (int64_t)m->ts : 0;
        }
    }

    alert_t a;
    memset(&a, 0, sizeof(a));
    a.valid = true;
    a.doorbell = doorbell;
    strlcpy(a.camera, m->camera, sizeof(a.camera));
    strlcpy(a.camera_name, camera_name != NULL ? camera_name : m->camera, sizeof(a.camera_name));
    strlcpy(a.event, m->event, sizeof(a.event));
    a.ts = m->ts;
    a.rx_ms = now;
    build_text(&a, m);

    /* One short critical section: the decision reads the configuration where it lives (it holds a
     * camera list, too big to copy onto this task's stack), and everything it decides is stored
     * before anyone else can look. */
    bc_alert_out_t out = { 0 };
    uint8_t chime_volume = 0;
    bool dup;
    taskENTER_CRITICAL(&s_mux);
    dup = m->event[0] != '\0' && s_alert.valid && strcmp(s_alert.event, m->event) == 0 &&
          strcmp(s_alert.camera, m->camera) == 0;
    if (!dup) {
        in.camera_ok = bc_alertcfg_camera_ok(&s_cfg, m->camera);
        in.since_chime_s = s_last_chime_ms < 0 ? -1 : (now - s_last_chime_ms) / 1000;
        in.wake_enabled = s_wake_enabled;
        bc_alert_decide(&s_cfg, &in, &out);
        chime_volume = s_cfg.chime_volume;

        a.banner_s = s_cfg.banner_s;
        a.banner = (out.banner || out.strip_note) ? BN_PENDING : BN_NONE;
        a.strip = out.strip_note;
        a.strip_until = now + (int64_t)s_cfg.banner_s * 1000;
        a.seq = ++s_seq;
        s_alert = a;

        hl_offer(m, out.highlight, out.highlight_s, now);
        if (out.wake) {
            s_wake_until = now + WAKE_MS;
        }
        if (out.chime != BC_CHIME_NONE) {
            s_last_chime_ms = now;
            s_n_chimes++;
        }
        s_n_msgs++;
    }
    taskEXIT_CRITICAL(&s_mux);
    if (dup) {
        return;                                   /* the same event again (a second rule, a re-send) */
    }

    evlog(EV_UI, "alert %.20s %s age %llds:%s%s%s%s%s", m->camera,
          doorbell ? "doorbell" : (m->label[0] ? m->label : "motion"), (long long)in.age_s,
          out.banner ? " banner" : "", out.strip_note ? " strip" : "", out.chime ? " chime" : "",
          out.wake ? " wake" : "", in.camera_ok ? "" : " (camera not listed)");

    if (out.chime != BC_CHIME_NONE) {
        live_audio_chime(out.chime, chime_volume);
    }
    if (board_display_ready() && board_display_lock(LOCK_WAIT_MS)) {
        ui_alerts_changed();                      /* the highlight and the banner text at once */
        board_display_unlock();
    }                                             /* else the 1 s timer draws them */
}

/* ---------- the banner's picture (hub task) ---------- */

void alerts_fetch_pending(void)
{
    if (s_img[0] == NULL) {
        return;
    }
    const int64_t now = app_now_ms();
    char event[sizeof(s_alert.event)];
    uint32_t seq;
    bool want;
    taskENTER_CRITICAL(&s_mux);
    seq = s_alert.seq;
    strlcpy(event, s_alert.event, sizeof(event));
    want = s_alert.valid && event[0] != '\0' && s_img_seq != seq && s_alert.tries < FETCH_TRIES &&
           (s_alert.banner == BN_PENDING || s_alert.banner == BN_SHOWN) && now >= s_alert.next_try &&
           now - s_alert.rx_ms < PENDING_MAX_MS;
    taskEXIT_CRITICAL(&s_mux);
    if (!want) {
        return;
    }

    size_t in_cap = 0;
    uint8_t *in_buf = stills_scratch(&in_cap);
    char enc[sizeof(event) * 3];
    char path[sizeof(enc) + 64];
    if (in_buf == NULL || bc_url_encode_path(event, enc, sizeof(enc)) == 0) {
        return;
    }
    snprintf(path, sizeof(path), "/events/%s/still?w=%d&h=%d&fit=cover&rot=0&q=75", enc, ALERT_IMG_W, ALERT_IMG_H);
    hub_req_t req = { .method = "GET", .path = path };
    hub_resp_t resp;
    hub_resp_init(&resp, (char *)in_buf, in_cap);
    hub_request(&req, &resp);

    int b = s_img_cur == 0 ? 1 : 0;
    uint32_t w = 0, h = 0, stride = 0;
    esp_err_t err = ESP_FAIL;
    if (resp.status == 200 && !resp.body_truncated && resp.body_len > 0) {
        err = media_jpeg_decode(in_buf, resp.body_len, s_img[b], s_img_cap, &w, &h, &stride);
    }
    if (err != ESP_OK || w == 0 || w > ALERT_IMG_W) {
        taskENTER_CRITICAL(&s_mux);
        if (s_alert.seq == seq) {
            s_alert.tries++;
            s_alert.next_try = app_now_ms() + FETCH_RETRY_MS;
        }
        s_n_pic_fail++;
        taskEXIT_CRITICAL(&s_mux);
        ESP_LOGW(TAG, "banner picture: HTTP %d, decode 0x%x", resp.status, (unsigned)err);
        return;
    }
    if (h > ALERT_IMG_H) {
        h = ALERT_IMG_H;                          /* the decoder's padding rows are never shown */
    }
    if (!board_display_ready() || !board_display_lock(LOCK_WAIT_MS)) {
        taskENTER_CRITICAL(&s_mux);
        if (s_alert.seq == seq) {
            s_alert.next_try = app_now_ms() + 1000;
        }
        taskEXIT_CRITICAL(&s_mux);
        return;
    }
    taskENTER_CRITICAL(&s_mux);
    if (s_alert.seq == seq) {                     /* a newer alert has not replaced it meanwhile */
        s_img_cur = b;                            /* the old buffer is now free for the next decode */
        s_img_seq = seq;
        s_img_ver++;
        s_img_w = w;
        s_img_h = h;
        s_img_stride = stride * 2u;
        s_n_pic_ok++;
    }
    taskEXIT_CRITICAL(&s_mux);
    ui_alerts_changed();
    board_display_unlock();
}

/* ---------- for the screens ---------- */

void alerts_get_highlight(const char *camera, alerts_hl_t *out)
{
    memset(out, 0, sizeof(*out));
    const int64_t now = app_now_ms();
    taskENTER_CRITICAL(&s_mux);
    for (int i = 0; i < HL_SLOTS; i++) {
        const hl_slot_t *s = &s_hl[i];
        if (s->used && strcmp(s->camera, camera) == 0) {
            if (now < s->until_ms) {
                out->kind = s->kind;
                out->gen = s->gen;
                strlcpy(out->label, s->label, sizeof(out->label));
                strlcpy(out->title, s->title, sizeof(out->title));
                out->ts = s->ts;
                out->rx_ms = s->rx_ms;
            }
            break;
        }
    }
    taskEXIT_CRITICAL(&s_mux);
}

void alerts_clear_highlight(const char *camera)
{
    taskENTER_CRITICAL(&s_mux);
    for (int i = 0; i < HL_SLOTS; i++) {
        if (s_hl[i].used && strcmp(s_hl[i].camera, camera) == 0) {
            s_hl[i].until_ms = 0;
        }
    }
    taskEXIT_CRITICAL(&s_mux);
}

void alerts_banner_poll(bool live, alerts_banner_t *out)
{
    memset(out, 0, sizeof(*out));
    const int64_t now = app_now_ms();
    taskENTER_CRITICAL(&s_mux);
    alert_t *a = &s_alert;
    if (a->valid) {
        if (live && a->banner == BN_SHOWN) {
            a->banner = BN_PENDING;               /* interrupted: shows again after live view if still young */
        }
        if (a->banner == BN_PENDING && now - a->rx_ms >= PENDING_MAX_MS) {
            a->banner = BN_DONE;
        }
        if (a->banner == BN_PENDING && !live) {
            a->banner = BN_SHOWN;
            a->banner_until = now + (int64_t)a->banner_s * 1000;
        }
        if (a->banner == BN_SHOWN && now >= a->banner_until) {
            a->banner = BN_DONE;
        }
        if (a->banner == BN_SHOWN) {
            out->show = true;
            out->seq = a->seq;
            out->doorbell = a->doorbell;
            strlcpy(out->text, a->text, sizeof(out->text));
            strlcpy(out->camera_name, a->camera_name, sizeof(out->camera_name));
            out->ts = a->ts;
            out->rx_ms = a->rx_ms;
            if (s_img_seq == a->seq && s_img_cur >= 0) {
                out->pixels = s_img[s_img_cur];
                out->img_ver = s_img_ver;
                out->w = s_img_w;
                out->h = s_img_h;
                out->stride_bytes = s_img_stride;
            }
        }
    }
    taskEXIT_CRITICAL(&s_mux);
}

void alerts_banner_dismiss(void)
{
    taskENTER_CRITICAL(&s_mux);
    if (s_alert.valid) {
        s_alert.banner = BN_DONE;
        s_alert.strip = false;
        for (int i = 0; i < HL_SLOTS; i++) {
            if (s_hl[i].used && strcmp(s_hl[i].camera, s_alert.camera) == 0) {
                s_hl[i].until_ms = 0;
            }
        }
    }
    taskEXIT_CRITICAL(&s_mux);
}

bool alerts_strip_note(char *out, size_t cap)
{
    const int64_t now = app_now_ms();
    bool have = false;
    taskENTER_CRITICAL(&s_mux);
    if (s_alert.valid && s_alert.strip && s_alert.banner != BN_DONE && now < s_alert.strip_until) {
        snprintf(out, cap, "Alert: %s", s_alert.text);
        have = true;
    }
    taskEXIT_CRITICAL(&s_mux);
    if (have) {
        bc_utf8_trunc(out, cap - 1);
    }
    return have;
}

bool alerts_wake_active(void)
{
    bool on;
    taskENTER_CRITICAL(&s_mux);
    on = s_wake_until >= 0 && (int64_t)app_now_ms() < s_wake_until;
    taskEXIT_CRITICAL(&s_mux);
    return on;
}

void alerts_print_status(void)
{
    char camera[BC_ID_MAX], text[sizeof(s_alert.text)];
    bool valid, banner, chime, quiet;
    unsigned banner_s, volume, n_cams, ring_s, hl_s, state;
    uint32_t seq;
    int64_t rx_ms;
    taskENTER_CRITICAL(&s_mux);
    valid = s_alert.valid;
    seq = s_alert.seq;
    state = s_alert.banner;
    rx_ms = s_alert.rx_ms;
    strlcpy(camera, s_alert.camera, sizeof(camera));
    strlcpy(text, s_alert.text, sizeof(text));
    banner = s_cfg.banner;
    banner_s = s_cfg.banner_s;
    chime = s_cfg.chime;
    volume = s_cfg.chime_volume;
    quiet = s_cfg.have_quiet;
    n_cams = s_cfg.n_cameras;
    ring_s = s_cfg.ring_s;
    hl_s = s_cfg.hl_s;
    taskEXIT_CRITICAL(&s_mux);
    printf("alerts: %lu messages, %lu chimes, banner pictures %lu ok / %lu failed (%s)\n", (unsigned long)s_n_msgs,
           (unsigned long)s_n_chimes, (unsigned long)s_n_pic_ok, (unsigned long)s_n_pic_fail,
           s_img[0] != NULL ? "buffers ready" : "no buffers");
    printf("  config: banner %s %u s, chime %s vol %u, quiet %s, %u camera(s) listed, ring %u s, highlight %u s\n",
           banner ? "on" : "off", banner_s, chime ? "on" : "off", volume, quiet ? "set" : "none", n_cams, ring_s,
           hl_s);
    if (valid) {
        printf("  last: #%lu %s \"%s\" banner state %u, %lld s ago\n", (unsigned long)seq, camera, text, state,
               (long long)((app_now_ms() - rx_ms) / 1000));
    }
}
