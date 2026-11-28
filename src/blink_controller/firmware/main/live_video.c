/* Live view: the video socket and the video task. See live_video.h.
 * SPDX-License-Identifier: MIT
 *
 * Read from esp_websocket_client 1.8.0 (S4 README section 10):
 *   - one WebSocket frame arrives as several WEBSOCKET_EVENT_DATA events of at most buffer_size
 *     bytes, with payload_len (whole frame) and payload_offset, all with the frame's opcode;
 *   - the client holds its lock while a frame arrives; CONFIG_ESP_WS_CLIENT_SEPARATE_TX_LOCK
 *     (sdkconfig.defaults) lets an acknowledgement go out meanwhile;
 *   - it neither sets TCP_NODELAY nor exposes its socket (nodelay_new_sockets()). */
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/jpeg_decode.h"
#include "esp_attr.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "lwip/sockets.h"
#include "sdkconfig.h"

#include "bc_hubmsg.h"
#include "bc_live.h"
#include "board_display.h"
#include "evlog.h"
#include "live_session.h"
#include "live_video.h"
#include "media_jpeg.h"
#include "ui_live.h"

static const char *TAG = "live_video";

#define RX_BUFS        2                   /* the hub's credit: at most two frames unacknowledged */
#define RX_CAP         (BC_LIVE_VHDR_LEN + BC_LIVE_JPEG_MAX)
#define WS_BUFFER      16384               /* above 4096 B: the client's two buffers go to PSRAM */
#define WS_TASK_STACK  6144                /* resource plan 3.11: video socket, internal */
#define WS_TASK_PRIO   6
#define VIDEO_STACK    6144                /* live_video: PSRAM (never touches flash) */
#define VIDEO_PRIO     6
#define CORE           1
#define TEXT_CAP       2048
#define FRAME_WAIT_MS  40                  /* bound for a vsync wait (2.4 refresh periods) */
#define STOP_WAIT_MS   800                 /* a decode plus a timeout recovery (100 + 200 ms) fit */
#define SEND_WAIT_MS   1000
#define WARN_MAX       8

#if CONFIG_BLINK_LIVE_ARBITER
#define ARBITER_ON true
#else
#define ARBITER_ON false
#endif

typedef enum { MSG_FRAME, MSG_DROP_ACK } msg_kind_t;

typedef struct {
    uint8_t  kind;
    int8_t   buf;
    uint32_t gen;                          /* s_frame_gen when queued */
    uint32_t seq;
    uint32_t len;                          /* JPEG bytes */
} frame_msg_t;

static struct {
    uint8_t    *data;
    atomic_bool busy;
} s_rx[RX_BUFS];

static QueueHandle_t s_q;
static esp_websocket_client_handle_t s_client;
static SemaphoreHandle_t s_client_mtx;    /* nobody sends while the client is being destroyed */
static volatile bool s_connected;
static atomic_bool s_accept;              /* frames are queued only between open and stop_frames */
static atomic_bool s_video_busy;
static atomic_uint s_frame_gen;           /* bumped at open and at stop: queued frames are released */
static volatile uint32_t s_session_gen;   /* the session's tag for its events */
static volatile int64_t s_last_rx_us;
static uint16_t s_port;
static int s_pre_fds[CONFIG_LWIP_MAX_SOCKETS];
static int s_pre_n;
static uint8_t *s_scratch;                /* decode target when the band is not aligned */
static bool s_ready;
static uint32_t s_band_gen = UINT32_MAX;  /* video task: the frame generation that has the band */
static uint32_t s_warned;

/* the frame being received (WebSocket task only) */
static bool s_in_frame;
static int s_cur = -1;                    /* receive buffer being filled, -1 = none */
static bool s_discard;
static bool s_discard_nobuf;
static uint8_t s_hdr_tmp[BC_LIVE_VHDR_LEN];
static uint32_t s_last_seq;
static bool s_have_seq;
static int64_t s_frame_t0_us;
static int s_frame_first_len;
static EXT_RAM_BSS_ATTR char s_text[TEXT_CAP];
static size_t s_text_len;

/* figures */
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static live_video_window_t s_win;
static int64_t s_win_t0_us;
static live_video_stats_t s_st;
static uint64_t s_dec_sum_us;
static uint32_t s_dec_n;

/* ---------- sending ---------- */

int live_video_send_text(const char *text, size_t len)
{
    int ret = -1;
    if (!s_connected || s_client_mtx == NULL) {
        return ret;
    }
    if (xSemaphoreTake(s_client_mtx, pdMS_TO_TICKS(300)) != pdTRUE) {
        return ret;
    }
    if (s_client != NULL && s_connected) {
        ret = esp_websocket_client_send_text(s_client, text, (int)len, pdMS_TO_TICKS(SEND_WAIT_MS));
    }
    xSemaphoreGive(s_client_mtx);
    return ret;
}

static void send_ack(uint32_t seq, uint32_t dec_ms, const char *err, bool drop)
{
    char js[96];
    size_t n = bc_live_ack(seq, dec_ms, drop, err, js, sizeof(js));
    if (n > 0 && live_video_send_text(js, n) < 0 && s_connected) {
        taskENTER_CRITICAL(&s_mux);
        s_st.acks_failed++;
        taskEXIT_CRITICAL(&s_mux);
    }
}

/* ---------- TCP_NODELAY ----------
 * esp_websocket_client keeps its socket private and lwIP leaves Nagle on; an acknowledgement is
 * one small segment that Nagle can hold back until the hub acknowledges the previous one. The
 * session's socket is the one connected to the hub's port that did not exist just before the
 * client started. Another new socket to the hub at that moment (the audio socket) gets the option
 * too, which is harmless. */

static int hub_sockets(int *fds, int max)
{
    int n = 0;
    for (int fd = LWIP_SOCKET_OFFSET; fd < LWIP_SOCKET_OFFSET + CONFIG_LWIP_MAX_SOCKETS && n < max; fd++) {
        struct sockaddr_in peer;
        socklen_t len = sizeof(peer);
        if (getpeername(fd, (struct sockaddr *)&peer, &len) == 0 && peer.sin_family == AF_INET &&
            ntohs(peer.sin_port) == s_port) {
            fds[n++] = fd;
        }
    }
    return n;
}

static void nodelay_new_sockets(void)
{
    int now_fds[CONFIG_LWIP_MAX_SOCKETS];
    int n = hub_sockets(now_fds, CONFIG_LWIP_MAX_SOCKETS);
    int set = 0;
    for (int i = 0; i < n; i++) {
        bool old = false;
        for (int k = 0; k < s_pre_n; k++) {
            old = old || s_pre_fds[k] == now_fds[i];
        }
        if (!old) {
            int one = 1;
            if (setsockopt(now_fds[i], IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) == 0) {
                set++;
            }
        }
    }
    if (set == 0) {
        ESP_LOGW(TAG, "video socket not found: acknowledgements may wait for Nagle");
    }
}

/* ---------- WebSocket task side ---------- */

static void release_cur(void)
{
    if (s_cur >= 0) {
        atomic_store(&s_rx[s_cur].busy, false);
        s_cur = -1;
    }
}

static void frame_begin(int payload_len, bool fin)
{
    s_in_frame = true;
    s_cur = -1;
    s_discard = false;
    s_discard_nobuf = false;
    s_frame_t0_us = esp_timer_get_time();
    memset(s_hdr_tmp, 0, sizeof(s_hdr_tmp));
    if (!fin || payload_len < (int)BC_LIVE_VHDR_LEN + 128 || payload_len > (int)RX_CAP) {
        s_discard = true;                  /* fragmented messages and frames above 256 KB */
        return;
    }
    for (int i = 0; i < RX_BUFS; i++) {
        if (!atomic_exchange(&s_rx[i].busy, true)) {
            s_cur = i;
            return;
        }
    }
    s_discard = true;                      /* more than two frames unacknowledged */
    s_discard_nobuf = true;
}

static void window_frame(int payload_len, uint32_t holes)
{
    int64_t now = esp_timer_get_time();
    int64_t dt = now - s_frame_t0_us;
    /* The first event comes once the first piece has arrived: scale the measured time up by the
     * part it covers (at most four times). */
    int64_t rest = payload_len - s_frame_first_len;
    if (rest < payload_len / 4) {
        rest = payload_len / 4;
    }
    int64_t busy_us = rest > 0 ? dt * payload_len / rest : dt;
    taskENTER_CRITICAL(&s_mux);
    s_win.received++;
    s_win.replaced += holes;
    s_win.busy_ms += (uint32_t)(busy_us / 1000);
    s_win.bytes += (uint64_t)payload_len;
    s_st.gaps += holes;
    taskEXIT_CRITICAL(&s_mux);
}

static void frame_end(int payload_len)
{
    s_in_frame = false;
    s_last_rx_us = esp_timer_get_time();
    if (!atomic_load(&s_accept)) {         /* the session is ending: neither shown nor counted */
        release_cur();
        return;
    }
    bc_vhdr_t hdr = { 0 };
    const uint8_t *raw = s_cur >= 0 ? s_rx[s_cur].data : s_hdr_tmp;
    bool hdr_ok = payload_len >= (int)BC_LIVE_VHDR_LEN && bc_live_parse_vhdr(raw, BC_LIVE_VHDR_LEN, &hdr);
    uint32_t holes = 0;
    if (hdr_ok) {
        if (s_have_seq && hdr.seq > s_last_seq + 1) {
            holes = hdr.seq - s_last_seq - 1;
        }
        s_last_seq = hdr.seq;
        s_have_seq = true;
        window_frame(payload_len, holes);
    }
    frame_msg_t m = {
        .kind = MSG_DROP_ACK,
        .buf = -1,
        .gen = atomic_load(&s_frame_gen),
        .seq = hdr_ok ? hdr.seq : 0,
    };
    if (!s_discard && hdr_ok && hdr.ver == 1 && hdr.w == LIVE_FRAME_W && hdr.h == LIVE_FRAME_H) {
        m.kind = MSG_FRAME;
        m.buf = (int8_t)s_cur;
        m.len = (uint32_t)payload_len - BC_LIVE_VHDR_LEN;
        if (xQueueSend(s_q, &m, 0) == pdTRUE) {
            s_cur = -1;
            return;
        }
        s_discard_nobuf = true;            /* queue full: cannot happen with two buffers */
    }
    release_cur();
    taskENTER_CRITICAL(&s_mux);
    if (s_discard_nobuf) {
        s_st.nobuf++;
    } else {
        s_st.refused++;
    }
    taskEXIT_CRITICAL(&s_mux);
    if (s_warned < WARN_MAX) {
        s_warned++;
        ESP_LOGW(TAG, "frame refused: %d bytes, header %s, ver %u, %ux%u, %s", payload_len, hdr_ok ? "ok" : "bad",
                 hdr_ok ? hdr.ver : 0u, hdr_ok ? hdr.w : 0u, hdr_ok ? hdr.h : 0u,
                 s_discard_nobuf ? "no free buffer (credit rule broken)" : "not the contract's frame");
    }
    if (hdr_ok) {
        m.kind = MSG_DROP_ACK;
        m.buf = -1;
        xQueueSend(s_q, &m, 0);            /* acknowledged as dropped by the video task */
    }
}

static void on_binary(const esp_websocket_event_data_t *d)
{
    if (d->payload_len <= 0) {
        return;
    }
    if (d->payload_offset == 0 && !s_in_frame) {
        frame_begin(d->payload_len, d->fin);
        s_frame_first_len = d->data_len;
    }
    if (!s_in_frame || d->data_len <= 0) {
        return;
    }
    if (d->payload_offset < (int)BC_LIVE_VHDR_LEN) {
        int n = (int)BC_LIVE_VHDR_LEN - d->payload_offset;
        if (n > d->data_len) {
            n = d->data_len;
        }
        memcpy(s_hdr_tmp + d->payload_offset, d->data_ptr, (size_t)n);
    }
    if (s_cur >= 0 && !s_discard) {
        if (d->payload_offset + d->data_len <= (int)RX_CAP) {
            memcpy(s_rx[s_cur].data + d->payload_offset, d->data_ptr, (size_t)d->data_len);
        } else {
            s_discard = true;
        }
    }
    if (d->payload_offset + d->data_len >= d->payload_len) {
        frame_end(d->payload_len);
    }
}

static void on_text(const esp_websocket_event_data_t *d, uint32_t gen)
{
    s_last_rx_us = esp_timer_get_time();
    if (d->payload_len <= 0 || d->payload_len >= TEXT_CAP || d->payload_offset < 0 ||
        d->payload_offset + d->data_len > d->payload_len) {
        return;                            /* no hub message is that large */
    }
    if (d->payload_offset == 0) {
        s_text_len = 0;
    }
    memcpy(s_text + d->payload_offset, d->data_ptr, (size_t)d->data_len);
    s_text_len = (size_t)(d->payload_offset + d->data_len);
    if (s_text_len < (size_t)d->payload_len) {
        return;
    }
    char *copy = heap_caps_malloc(s_text_len + 1, MALLOC_CAP_SPIRAM);
    if (copy != NULL) {
        memcpy(copy, s_text, s_text_len);
        copy[s_text_len] = '\0';
        live_session_post(LIVE_EV_VIDEO_TEXT, gen, (int)s_text_len, 0, copy);
    }
    s_text_len = 0;
}

static void ws_event(void *arg, esp_event_base_t base, int32_t id, void *event_data)
{
    (void)base;
    const uint32_t gen = (uint32_t)(uintptr_t)arg;
    const esp_websocket_event_data_t *d = event_data;
    switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
        nodelay_new_sockets();
        s_last_rx_us = esp_timer_get_time();
        s_connected = true;
        live_session_post(LIVE_EV_VIDEO_UP, gen, 0, 0, NULL);
        break;
    case WEBSOCKET_EVENT_DATA:
        if (d == NULL) {
            break;
        }
        if (d->op_code == WS_TRANSPORT_OPCODES_TEXT) {
            on_text(d, gen);
        } else if (d->op_code == WS_TRANSPORT_OPCODES_BINARY) {
            on_binary(d);
        } else if (d->op_code == WS_TRANSPORT_OPCODES_CONT && d->payload_offset == 0) {
            taskENTER_CRITICAL(&s_mux);
            s_st.refused++;                /* fragmented messages are not part of the protocol */
            taskEXIT_CRITICAL(&s_mux);
        }
        break;
    case WEBSOCKET_EVENT_ERROR:
        if (d != NULL) {
            ESP_LOGW(TAG, "socket error: type %d, HTTP %d, errno %d", d->error_handle.error_type,
                     d->error_handle.esp_ws_handshake_status_code, d->error_handle.esp_transport_sock_errno);
        }
        break;
    case WEBSOCKET_EVENT_DISCONNECTED: {
        s_connected = false;
        int http = d != NULL ? d->error_handle.esp_ws_handshake_status_code : 0;
        live_session_post(LIVE_EV_VIDEO_DOWN, gen,
                          (http != 0 && http != 101) ? LIVE_DOWN_REJECTED : LIVE_DOWN_ERROR, http, NULL);
        break;
    }
    case WEBSOCKET_EVENT_CLOSED:
        s_connected = false;
        live_session_post(LIVE_EV_VIDEO_DOWN, gen, LIVE_DOWN_CLOSED, d != NULL ? d->close_status_code : 0, NULL);
        break;
    default:
        break;
    }
}

/* ---------- session task side ---------- */

bool live_video_connected(void)
{
    return s_connected;
}

uint32_t live_video_ms_since_rx(void)
{
    return (uint32_t)((esp_timer_get_time() - s_last_rx_us) / 1000);
}

esp_err_t live_video_open(const char *uri, const char *headers, uint16_t hub_port, uint32_t gen)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    live_video_close();
    const esp_websocket_client_config_t cfg = {
        .uri = uri,
        .headers = headers,
        .disable_auto_reconnect = true,    /* 4.4: no reconnect loops on live channels */
        .task_name = "video_ws",
        .task_prio = WS_TASK_PRIO,
        .task_stack = WS_TASK_STACK,
        .task_core_id_set = true,
        .task_core_id = CORE,
        .buffer_size = WS_BUFFER,
        .network_timeout_ms = 5000,
        .ping_interval_sec = 10,
        .pingpong_timeout_sec = 30,
    };
    esp_websocket_client_handle_t c = esp_websocket_client_init(&cfg);
    if (c == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_websocket_register_events(c, WEBSOCKET_EVENT_ANY, ws_event, (void *)(uintptr_t)gen);

    s_port = hub_port;
    s_pre_n = hub_sockets(s_pre_fds, CONFIG_LWIP_MAX_SOCKETS);
    s_in_frame = false;
    s_cur = -1;
    s_have_seq = false;
    s_text_len = 0;
    s_warned = 0;
    s_last_rx_us = esp_timer_get_time();
    taskENTER_CRITICAL(&s_mux);
    memset(&s_win, 0, sizeof(s_win));
    memset(&s_st, 0, sizeof(s_st));
    s_st.in_place = board_display_band_aligned();
    s_dec_sum_us = 0;
    s_dec_n = 0;
    s_win_t0_us = esp_timer_get_time();
    taskEXIT_CRITICAL(&s_mux);
    s_session_gen = gen;
    atomic_fetch_add(&s_frame_gen, 1);
    board_display_arbiter_enable(ARBITER_ON);
    atomic_store(&s_accept, true);

    xSemaphoreTake(s_client_mtx, portMAX_DELAY);
    s_client = c;
    xSemaphoreGive(s_client_mtx);
    esp_err_t err = esp_websocket_client_start(c);
    if (err != ESP_OK) {
        live_video_stop_frames();
        live_video_close();
        return err;
    }
    return ESP_OK;
}

void live_video_stop_frames(void)
{
    atomic_store(&s_accept, false);
    atomic_fetch_add(&s_frame_gen, 1);    /* frames already queued are released, not shown */
    for (int i = 0; i < STOP_WAIT_MS / 10 && (atomic_load(&s_video_busy) || (s_q != NULL && uxQueueMessagesWaiting(s_q) > 0));
         i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (atomic_load(&s_video_busy)) {
        evlog_warn(EV_UI, "live: a decode still ran when the band was handed back");
    }
    board_display_arbiter_enable(false);
}

void live_video_close(void)
{
    if (s_client_mtx == NULL) {
        return;
    }
    xSemaphoreTake(s_client_mtx, portMAX_DELAY);
    esp_websocket_client_handle_t c = s_client;
    s_client = NULL;
    bool was_connected = s_connected;
    s_connected = false;
    xSemaphoreGive(s_client_mtx);
    if (c == NULL) {
        return;
    }
    if (was_connected) {
        esp_websocket_client_close(c, pdMS_TO_TICKS(1000));   /* close frame; the hub answers it */
    }
    esp_websocket_client_destroy(c);       /* stops the task first if it still runs */
    release_cur();                         /* a frame that was half received */
    s_in_frame = false;
}

/* ---------- video task ---------- */

static esp_err_t show(const uint8_t *jpeg, size_t len, uint32_t *dec_us)
{
    uint8_t *band = board_display_band();
    if (band == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (board_display_band_aligned()) {
#if CONFIG_BLINK_LIVE_VSYNC
        /* start right after a scan-out so the decoder stays ahead of the scan (S4 "vsync on") */
        board_display_wait_next_frame(FRAME_WAIT_MS);
#endif
        return media_jpeg_decode_into(jpeg, len, band, LIVE_BAND_BYTES, dec_us);
    }
    /* S4's blit fallback: decode into a PSRAM buffer, copy into the band */
    if (s_scratch == NULL) {
        const jpeg_decode_memory_alloc_cfg_t mem = { .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER };
        size_t got = 0;
        s_scratch = jpeg_alloc_decoder_mem(LIVE_BAND_BYTES, &mem, &got);
        if (s_scratch == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    esp_err_t err = media_jpeg_decode_into(jpeg, len, s_scratch, LIVE_BAND_BYTES, dec_us);
    if (err == ESP_OK) {
        memcpy(band, s_scratch, LIVE_BAND_BYTES);
        esp_cache_msync(band, LIVE_BAND_BYTES, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
    }
    return err;
}

static void do_frame(const frame_msg_t *m)
{
    if (!atomic_load(&s_accept) || m->gen != atomic_load(&s_frame_gen)) {
        atomic_store(&s_rx[m->buf].busy, false);   /* its session is over */
        return;
    }
    const uint8_t *jpeg = s_rx[m->buf].data + BC_LIVE_VHDR_LEN;
    const char *why = bc_live_jpeg_check(jpeg, m->len, LIVE_FRAME_W, LIVE_FRAME_H);
    uint32_t dec_us = 0;
    bool first = false;
    if (why == NULL) {
        if (s_band_gen != m->gen) {
            /* the first good frame of this session: LVGL finishes hiding the cover first */
            s_band_gen = m->gen;
            first = true;
            ui_live_video_begin();
        }
        esp_err_t err = show(jpeg, m->len, &dec_us);
        uint32_t ms = (dec_us + 500) / 1000;
        taskENTER_CRITICAL(&s_mux);
        if (err == ESP_OK) {
            s_st.shown++;
            s_win.shown++;
            s_dec_sum_us += dec_us;
            s_dec_n++;
            s_st.dec_last_ms = ms;
            if (ms > s_st.dec_max_ms) {
                s_st.dec_max_ms = ms;
            }
        } else if (err == ESP_ERR_TIMEOUT) {
            s_st.decode_timeouts++;
        } else {
            s_st.decode_errors++;
        }
        taskEXIT_CRITICAL(&s_mux);
        if (err == ESP_ERR_TIMEOUT) {
            why = "timeout";
        } else if (err != ESP_OK) {
            why = "decode";
        }
    } else {
        taskENTER_CRITICAL(&s_mux);
        s_st.refused++;
        taskEXIT_CRITICAL(&s_mux);
        if (s_warned < WARN_MAX) {
            s_warned++;
            evlog_warn(EV_UI, "live frame %lu refused: %s", (unsigned long)m->seq, why);
        }
    }
    /* free the buffer BEFORE the acknowledgement: the ack lets the hub send the frame that needs it */
    atomic_store(&s_rx[m->buf].busy, false);
    if (first) {
        live_session_post(LIVE_EV_FIRST_FRAME, s_session_gen, 0, 0, NULL);
    }
    send_ack(m->seq, (dec_us + 500) / 1000, why, false);
}

static void video_task(void *arg)
{
    (void)arg;
    for (;;) {
        frame_msg_t m;
        if (xQueueReceive(s_q, &m, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        atomic_store(&s_video_busy, true);
        if (m.kind == MSG_FRAME && m.buf >= 0 && m.buf < RX_BUFS) {
            do_frame(&m);
        } else if (m.kind == MSG_DROP_ACK && atomic_load(&s_accept) && m.gen == atomic_load(&s_frame_gen)) {
            send_ack(m.seq, 0, NULL, true);
        }
        atomic_store(&s_video_busy, false);
    }
}

/* ---------- figures ---------- */

void live_video_take_window(live_video_window_t *out)
{
    int64_t now = esp_timer_get_time();
    taskENTER_CRITICAL(&s_mux);
    *out = s_win;
    out->elapsed_ms = (uint32_t)((now - s_win_t0_us) / 1000);
    memset(&s_win, 0, sizeof(s_win));
    s_win_t0_us = now;
    taskEXIT_CRITICAL(&s_mux);
}

void live_video_get_stats(live_video_stats_t *out)
{
    taskENTER_CRITICAL(&s_mux);
    *out = s_st;
    out->dec_avg_ms10 = s_dec_n > 0 ? (uint32_t)(s_dec_sum_us / s_dec_n / 100u) : 0;
    taskEXIT_CRITICAL(&s_mux);
}

/* ---------- init ---------- */

esp_err_t live_video_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }
    if (board_display_band() == NULL) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    const size_t line = 128;               /* PSRAM cache line (CONFIG_CACHE_L2_CACHE_LINE_128B) */
    const size_t cap = (RX_CAP + line - 1) / line * line;
    for (int i = 0; i < RX_BUFS; i++) {
        /* whole cache lines of their own: the decoder writes the JPEG part back from the cache
         * with an "unaligned" flush, which must not touch a neighbour */
        s_rx[i].data = heap_caps_aligned_calloc(line, 1, cap, MALLOC_CAP_SPIRAM);
        if (s_rx[i].data == NULL) {
            return ESP_ERR_NO_MEM;
        }
        atomic_init(&s_rx[i].busy, false);
    }
    atomic_init(&s_accept, false);
    atomic_init(&s_video_busy, false);
    atomic_init(&s_frame_gen, 0);
    s_q = xQueueCreateWithCaps(4, sizeof(frame_msg_t), MALLOC_CAP_SPIRAM);
    s_client_mtx = xSemaphoreCreateMutex();
    if (s_q == NULL || s_client_mtx == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreatePinnedToCoreWithCaps(video_task, "live_video", VIDEO_STACK, NULL, VIDEO_PRIO, NULL, CORE,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    s_ready = true;
    ESP_LOGI(TAG, "%d receive buffers of %u bytes in PSRAM; decode %s, arbiter %s, vsync %s", RX_BUFS, (unsigned)cap,
             board_display_band_aligned() ? "in place" : "via a copy (band not aligned)",
             ARBITER_ON ? "on" : "off", board_display_frame_events() ? "on" : "off");
    return ESP_OK;
}
