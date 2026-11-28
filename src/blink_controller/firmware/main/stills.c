/* The summary screen's tiles and their stills. See stills.h.
 * SPDX-License-Identifier: MIT */
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "esp_attr.h"
#include "esp_log.h"

#include "bc_upload.h"

#include "app.h"
#include "board_display.h"
#include "evlog.h"
#include "hub_client.h"
#include "media_jpeg.h"
#include "stills.h"
#include "ui.h"

static const char *TAG = "stills";

#define NBUF          (BC_TILES_MAX + 1)          /* four shown, one spare */
#define BUF_BYTES     ((size_t)STILL_W * 368u * 2u) /* 640x360 4:2:0 decodes to 640x368 */
#define IN_CAP        (256 * 1024)                /* the hub's stills are tens of KB */
#define RETRY_MS      30000
#define MAX_CAMERAS   16
#define LOCK_WAIT_MS  500

typedef struct {
    stills_tile_t pub;
    char    want_etag[BC_ETAG_MAX];   /* the still the hub has (still_etag / still event) */
    char    shown_etag[BC_ETAG_MAX];  /* the still on screen */
    char    http_etag[BC_ETAG_MAX];   /* the delivered variant's ETag, for If-None-Match */
    int     buf;                      /* index into s_buf, -1 = none */
    bc_ms_t next_try;
} tile_t;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static EXT_RAM_BSS_ATTR tile_t s_tiles[BC_TILES_MAX];
static unsigned s_n;
static uint32_t s_layout;
static bool s_relayout_pending;

static uint8_t *s_buf[NBUF];
static size_t s_buf_cap;
static uint8_t *s_in;
static size_t s_in_cap;
static bool s_ready;

/* hub task only */
static EXT_RAM_BSS_ATTR bc_camera_t s_cams[MAX_CAMERAS];
static unsigned s_ncams;
static EXT_RAM_BSS_ATTR char s_summary[BC_SUMMARY_MAX][BC_ID_MAX];
static unsigned s_nsummary;
static uint32_t s_decode_warnings;

esp_err_t stills_init(void)
{
    if (media_jpeg_init() != ESP_OK) {
        evlog_err(EV_UI, "no JPEG decoder: stills off");
        return ESP_FAIL;
    }
    for (int i = 0; i < NBUF; i++) {
        size_t got = 0;
        s_buf[i] = media_jpeg_alloc(BUF_BYTES, true, &got);
        if (s_buf[i] == NULL || got < BUF_BYTES) {
            evlog_err(EV_UI, "no PSRAM for still buffers");
            return ESP_ERR_NO_MEM;
        }
        s_buf_cap = got;
    }
    s_in = media_jpeg_alloc(IN_CAP, false, &s_in_cap);
    if (s_in == NULL) {
        return ESP_ERR_NO_MEM;
    }
    for (int i = 0; i < BC_TILES_MAX; i++) {
        s_tiles[i].buf = -1;
    }
    s_ready = true;
    return ESP_OK;
}

unsigned stills_get_tiles(stills_tile_t out[BC_TILES_MAX], uint32_t *layout)
{
    unsigned n;
    taskENTER_CRITICAL(&s_mux);
    n = s_n;
    for (unsigned i = 0; i < BC_TILES_MAX; i++) {
        out[i] = s_tiles[i].pub;
        out[i].used = i < n && s_tiles[i].pub.used;
    }
    if (layout != NULL) {
        *layout = s_layout;
    }
    taskEXIT_CRITICAL(&s_mux);
    return n;
}

static bool lock_ui(void)
{
    return !board_display_ready() || board_display_lock(LOCK_WAIT_MS);
}

static void unlock_ui(void)
{
    if (board_display_ready()) {
        board_display_unlock();
    }
}

static void fill_meta(tile_t *t, const bc_camera_t *c)
{
    strlcpy(t->pub.id, c->id, sizeof(t->pub.id));
    strlcpy(t->pub.name, c->name, sizeof(t->pub.name));
    t->pub.doorbell = c->doorbell;
    t->pub.online = c->online;
    t->pub.battery_low = c->battery_low;
    if (c->last_motion > t->pub.last_motion) {
        t->pub.last_motion = c->last_motion;
    }
    t->pub.have_still = c->still_etag[0] != '\0';
    if (c->still_etag[0] != '\0') {
        strlcpy(t->want_etag, c->still_etag, sizeof(t->want_etag));
    }
}

/* Choose the tiles from s_cams. A camera that keeps its tile keeps its picture. */
static void reselect(void)
{
    unsigned idx[BC_TILES_MAX];
    unsigned n = bc_tiles_select(s_cams, s_ncams, s_nsummary > 0 ? (const char (*)[BC_ID_MAX])s_summary : NULL,
                                 s_nsummary, idx, BC_TILES_MAX);
    tile_t nt[BC_TILES_MAX];
    memset(nt, 0, sizeof(nt));
    bool changed = (n != s_n) || s_relayout_pending;
    for (unsigned i = 0; i < BC_TILES_MAX; i++) {
        nt[i].buf = -1;
    }
    for (unsigned i = 0; i < n; i++) {
        const bc_camera_t *c = &s_cams[idx[i]];
        bool kept = false;
        for (unsigned j = 0; j < s_n; j++) {
            if (s_tiles[j].pub.used && strcmp(s_tiles[j].pub.id, c->id) == 0) {
                nt[i] = s_tiles[j];          /* picture, ETags, retry time */
                kept = true;
                if (j != i) {
                    changed = true;
                }
                break;
            }
        }
        if (!kept) {
            changed = true;
        }
        nt[i].pub.used = true;
        fill_meta(&nt[i], c);
    }

    if (!changed) {
        taskENTER_CRITICAL(&s_mux);
        memcpy(s_tiles, nt, sizeof(nt));
        taskEXIT_CRITICAL(&s_mux);
        return;
    }
    /* The set of cameras changed: swap under the display lock so LVGL never draws from a
     * buffer that is about to be reused, then let the screen rebuild its tiles. */
    if (!lock_ui()) {
        s_relayout_pending = true;           /* try again with the next camera list */
        return;
    }
    taskENTER_CRITICAL(&s_mux);
    memcpy(s_tiles, nt, sizeof(nt));
    s_n = n;
    s_layout++;
    taskEXIT_CRITICAL(&s_mux);
    s_relayout_pending = false;
    if (board_display_ready()) {
        ui_summary_relayout();
    }
    unlock_ui();
    ESP_LOGI(TAG, "%u tile(s) from %u camera(s)", n, s_ncams);
}

void stills_set_cameras(const bc_camera_t *cams, unsigned n, const bc_devcfg_t *cfg)
{
    if (n > MAX_CAMERAS) {
        n = MAX_CAMERAS;
    }
    memcpy(s_cams, cams, n * sizeof(bc_camera_t));
    s_ncams = n;
    if (cfg != NULL) {
        s_nsummary = cfg->n_summary;
        memcpy(s_summary, cfg->summary, sizeof(s_summary));
    }
    reselect();
}

void stills_set_config(const bc_devcfg_t *cfg)
{
    if (cfg == NULL) {
        return;
    }
    s_nsummary = cfg->n_summary;
    memcpy(s_summary, cfg->summary, sizeof(s_summary));
    if (s_ncams > 0) {
        reselect();
    }
}

void stills_on_still_event(const char *camera, const char *etag)
{
    for (unsigned i = 0; i < s_ncams; i++) {
        if (strcmp(s_cams[i].id, camera) == 0) {
            strlcpy(s_cams[i].still_etag, etag, sizeof(s_cams[i].still_etag));
        }
    }
    taskENTER_CRITICAL(&s_mux);
    for (unsigned i = 0; i < s_n; i++) {
        if (strcmp(s_tiles[i].pub.id, camera) == 0) {
            strlcpy(s_tiles[i].want_etag, etag, sizeof(s_tiles[i].want_etag));
            s_tiles[i].pub.have_still = true;
            s_tiles[i].next_try = 0;
        }
    }
    taskEXIT_CRITICAL(&s_mux);
}

void stills_on_motion(const char *camera, uint64_t ts)
{
    for (unsigned i = 0; i < s_ncams; i++) {
        if (strcmp(s_cams[i].id, camera) == 0 && ts > s_cams[i].last_motion) {
            s_cams[i].last_motion = ts;
        }
    }
    taskENTER_CRITICAL(&s_mux);
    for (unsigned i = 0; i < s_n; i++) {
        if (strcmp(s_tiles[i].pub.id, camera) == 0 && ts > s_tiles[i].pub.last_motion) {
            s_tiles[i].pub.last_motion = ts;
        }
    }
    taskEXIT_CRITICAL(&s_mux);
}

void stills_get_camera_hl(const char *camera, bc_camera_hl_t *out)
{
    memset(out, 0, sizeof(*out));
    for (unsigned i = 0; i < s_ncams; i++) {
        if (strcmp(s_cams[i].id, camera) == 0) {
            *out = s_cams[i].hl;
            return;
        }
    }
}

static int free_buffer(void)
{
    for (int b = 0; b < NBUF; b++) {
        bool used = false;
        for (unsigned i = 0; i < s_n; i++) {
            used = used || s_tiles[i].buf == b;
        }
        if (!used) {
            return b;
        }
    }
    return -1;
}

static void fetch_one(unsigned i)
{
    char id[BC_ID_MAX], want[BC_ETAG_MAX], http_etag[BC_ETAG_MAX];
    taskENTER_CRITICAL(&s_mux);
    strlcpy(id, s_tiles[i].pub.id, sizeof(id));
    strlcpy(want, s_tiles[i].want_etag, sizeof(want));
    strlcpy(http_etag, s_tiles[i].http_etag, sizeof(http_etag));
    taskEXIT_CRITICAL(&s_mux);

    char enc[BC_ID_MAX * 3];
    char path[BC_ID_MAX * 3 + 64];
    if (bc_url_encode_path(id, enc, sizeof(enc)) == 0) {
        return;
    }
    snprintf(path, sizeof(path), "/cameras/%s/still?w=%d&h=%d&fit=cover&rot=0&q=80", enc, STILL_W, STILL_H);
    hub_req_t req = {
        .method = "GET",
        .path = path,
        .if_none_match = http_etag[0] != '\0' ? http_etag : NULL,
    };
    hub_resp_t resp;
    hub_resp_init(&resp, (char *)s_in, s_in_cap);
    hub_request(&req, &resp);

    bc_ms_t now = app_now_ms();
    if (resp.status == 304 || resp.status == 404) {
        taskENTER_CRITICAL(&s_mux);
        strlcpy(s_tiles[i].shown_etag, want, sizeof(s_tiles[i].shown_etag));
        if (resp.status == 404 && s_tiles[i].pub.pixels == NULL) {
            s_tiles[i].pub.have_still = false;
        }
        taskEXIT_CRITICAL(&s_mux);
        return;
    }
    if (resp.status != 200 || resp.body_truncated || resp.body_len == 0) {
        taskENTER_CRITICAL(&s_mux);
        s_tiles[i].next_try = now + RETRY_MS;
        taskEXIT_CRITICAL(&s_mux);
        return;
    }
    int b = free_buffer();
    uint32_t w = 0, h = 0, stride = 0;
    esp_err_t err = b < 0 ? ESP_ERR_NO_MEM
                          : media_jpeg_decode(s_in, resp.body_len, s_buf[b], s_buf_cap, &w, &h, &stride);
    if (err != ESP_OK || w > STILL_W || w == 0) {
        if (s_decode_warnings++ < 5) {
            evlog_warn(EV_UI, "still %.20s: decode 0x%x (%lux%lu)", id, err, (unsigned long)w, (unsigned long)h);
        }
        taskENTER_CRITICAL(&s_mux);
        s_tiles[i].next_try = now + RETRY_MS;
        taskEXIT_CRITICAL(&s_mux);
        return;
    }
    if (h > STILL_H) {
        h = STILL_H;     /* the tile is 360 rows; the decoder's padding rows are never shown */
    }
    if (!lock_ui()) {
        taskENTER_CRITICAL(&s_mux);
        s_tiles[i].next_try = now + 1000;
        taskEXIT_CRITICAL(&s_mux);
        return;
    }
    taskENTER_CRITICAL(&s_mux);
    s_tiles[i].buf = b;                       /* the old buffer is now unreferenced: the spare */
    s_tiles[i].pub.pixels = s_buf[b];
    s_tiles[i].pub.w = w;
    s_tiles[i].pub.h = h;
    s_tiles[i].pub.stride_bytes = stride * 2u;
    s_tiles[i].pub.have_still = true;
    strlcpy(s_tiles[i].shown_etag, want, sizeof(s_tiles[i].shown_etag));
    strlcpy(s_tiles[i].http_etag, resp.etag, sizeof(s_tiles[i].http_etag));
    taskEXIT_CRITICAL(&s_mux);
    if (board_display_ready()) {
        ui_summary_tile_image(i);
    }
    unlock_ui();
}

uint8_t *stills_scratch(size_t *cap)
{
    *cap = s_in_cap;
    return s_in;
}

void stills_fetch_pending(void)
{
    if (!s_ready) {
        return;
    }
    if (s_relayout_pending) {
        reselect();
    }
    bc_ms_t now = app_now_ms();
    for (unsigned i = 0; i < s_n; i++) {
        bool due;
        taskENTER_CRITICAL(&s_mux);
        due = s_tiles[i].pub.used && s_tiles[i].want_etag[0] != '\0' &&
              strcmp(s_tiles[i].want_etag, s_tiles[i].shown_etag) != 0 && now >= s_tiles[i].next_try;
        taskEXIT_CRITICAL(&s_mux);
        if (due) {
            fetch_one(i);
        }
    }
}
