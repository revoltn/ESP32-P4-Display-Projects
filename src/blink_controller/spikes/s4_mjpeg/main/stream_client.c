/* SPDX-License-Identifier: MIT
 *
 * Spike S4: the per-session video WebSocket and the video task.
 *
 * Contract (technical_approach_v01.md 4.1, 4.3, 4.4):
 *   binary message = 16-byte little-endian header
 *       'B','J', ver u8, flags u8, seq u32, pts_ms u32, w u16, h u16
 *     followed by one JPEG. The device answers each with {"ack":seq,"dec_ms":n}.
 *   The sender transmits only while fewer than two frames are unacknowledged, so two
 *   receive buffers are enough: one being decoded, one arriving or waiting.
 *   No reconnect loop: when the socket goes down the session is over.
 *
 * Tasks: the WebSocket client task ("video_ws") copies each frame into a PSRAM buffer
 * and queues it; the video task ("live_video") checks, decodes, frees the buffer and
 * then acknowledges, in that order, so the buffer is free before the sender can react.
 *
 * Read from esp_websocket_client 1.8.0:
 *   - one WebSocket frame arrives as several WEBSOCKET_EVENT_DATA events of at most
 *     buffer_size bytes, with payload_len (whole frame) and payload_offset;
 *   - the client holds its lock for the whole time it receives a frame, and a send
 *     from another task takes the same lock unless CONFIG_ESP_WS_CLIENT_SEPARATE_TX_LOCK
 *     is set (sdkconfig.defaults sets it), otherwise every acknowledgement would wait
 *     for the next frame to finish arriving;
 *   - it neither sets TCP_NODELAY nor exposes its socket (see nodelay_on_ws_socket()).
 */
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "lwip/sockets.h"
#include "sdkconfig.h"

#include "app.h"
#include "board_display.h"
#include "stats.h"
#include "stream_client.h"
#include "video_sink.h"

static const char *TAG = "stream";

#define RX_BUFS  CREDIT_FRAMES
#define RX_CAP   (FRAME_HDR_LEN + JPEG_MAX_BYTES)

typedef struct __attribute__((packed)) {
    char magic[2];
    uint8_t ver;
    uint8_t flags;
    uint32_t seq;
    uint32_t pts_ms;
    uint16_t w;
    uint16_t h;
} frame_hdr_t;
_Static_assert(sizeof(frame_hdr_t) == FRAME_HDR_LEN, "contract: 16-byte header");

typedef enum { MSG_FRAME, MSG_DROP_ACK, MSG_CARD } msg_kind_t;

typedef struct {
    uint8_t kind;
    int8_t buf;
    uint32_t gen;      /* session the frame belongs to */
    uint32_t seq;
    uint32_t pts_ms;
    uint32_t len;      /* JPEG bytes */
    int32_t count;     /* MSG_CARD */
    int32_t fps;
} frame_msg_t;

static struct {
    uint8_t *data;
    atomic_bool busy;
} s_rx[RX_BUFS];

static QueueHandle_t s_q;
static esp_websocket_client_handle_t s_client;
static SemaphoreHandle_t s_client_mtx;   /* nobody sends while the client is being destroyed */
static volatile bool s_connected;
static volatile bool s_accept;       /* frames are queued only between open and close */
static volatile bool s_video_busy;
static volatile uint32_t s_gen;
static volatile int64_t s_last_frame_us;
static volatile bool s_first_frame_seen;
static volatile uint32_t s_card_epoch;   /* bumped to cancel test-card runs */
static char s_device_id[24];
static uint16_t s_port;

/* state of the frame being received (WebSocket task only) */
static bool s_in_frame;
static int s_cur;                /* receive buffer being filled, -1 = none */
static bool s_discard;
static bool s_discard_nobuf;
static uint8_t s_hdr_tmp[FRAME_HDR_LEN];
static uint32_t s_last_seq;
static bool s_have_seq;

extern const uint8_t s_card_start[] asm("_binary_test_card_800x1120_jpg_start");
extern const uint8_t s_card_end[] asm("_binary_test_card_800x1120_jpg_end");

/* ---------- contract checks (prior-art rules C2 and C3) ---------- */

/* NULL when the JPEG is what 3.8 asks for: baseline sequential, 8-bit, exactly
 * 800 x 1120, YCbCr 4:2:0, Huffman tables present, no restart interval. */
static const char *jpeg_check(const uint8_t *p, size_t n)
{
    if (n < 128 || n > JPEG_MAX_BYTES) {
        return "size";
    }
    if (p[0] != 0xFF || p[1] != 0xD8) {
        return "no_soi";
    }
    if (p[n - 2] != 0xFF || p[n - 1] != 0xD9) {
        return "no_eoi";
    }
    bool sof = false, dht = false, sos = false;
    size_t pos = 2;
    while (pos + 4 <= n) {
        if (p[pos] != 0xFF) {
            return "marker";
        }
        uint8_t m = p[pos + 1];
        if (m == 0xFF) {
            pos++;
            continue;
        }
        size_t seg = ((size_t)p[pos + 2] << 8) | p[pos + 3];
        if (seg < 2 || pos + 2 + seg > n) {
            return "segment";
        }
        const uint8_t *b = p + pos + 4;
        if (m == 0xC0) {
            if (seg < 17) {
                return "sof0";
            }
            if (b[0] != 8) {
                return "precision";
            }
            unsigned h = ((unsigned)b[1] << 8) | b[2];
            unsigned w = ((unsigned)b[3] << 8) | b[4];
            if (w != VIDEO_W || h != VIDEO_H) {
                return "not_800x1120";
            }
            if (b[5] != 3 || b[7] != 0x22 || b[10] != 0x11 || b[13] != 0x11) {
                return "not_420";
            }
            sof = true;
        } else if (m >= 0xC1 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
            return "not_baseline";
        } else if (m == 0xC4) {
            dht = true;
        } else if (m == 0xDD) {
            if (seg >= 4 && (b[0] | b[1]) != 0) {
                return "restart_interval";
            }
        } else if (m == 0xDA) {
            sos = true;
            break;
        }
        pos += 2 + seg;
    }
    if (!sof || !sos) {
        return "no_sof0";
    }
    if (!dht) {
        return "no_huffman_tables";
    }
    return NULL;
}

/* ---------- sending ---------- */

int stream_send_text(const char *text, int len)
{
    int ret = -1;
    if (!s_connected) {
        return ret;
    }
    if (xSemaphoreTake(s_client_mtx, pdMS_TO_TICKS(300)) != pdTRUE) {
        return ret;
    }
    if (s_client != NULL && s_connected) {
        ret = esp_websocket_client_send_text(s_client, text, len, pdMS_TO_TICKS(1000));
    }
    xSemaphoreGive(s_client_mtx);
    return ret;
}

static void send_ack(uint32_t seq, uint32_t dec_ms, const char *err, bool drop)
{
    char js[96];
    int n;
    if (drop) {
        n = snprintf(js, sizeof(js), "{\"ack\":%" PRIu32 ",\"dec_ms\":0,\"drop\":1}", seq);
    } else if (err != NULL) {
        n = snprintf(js, sizeof(js), "{\"ack\":%" PRIu32 ",\"dec_ms\":%" PRIu32 ",\"err\":\"%s\"}",
                     seq, dec_ms, err);
    } else {
        n = snprintf(js, sizeof(js), "{\"ack\":%" PRIu32 ",\"dec_ms\":%" PRIu32 "}", seq, dec_ms);
    }
    if (stream_send_text(js, n) < 0 && s_connected) {
        stats_count(ST_ACK_FAIL, 1);
    }
}

esp_err_t stream_send_hello(int quality, int fps)
{
    const board_display_t *bd = board_display();
    char js[220];
    int n = snprintf(js, sizeof(js),
                     "{\"t\":\"hello\",\"w\":%d,\"h\":%d,\"rot\":%d,\"fit\":\"contain\",\"q\":%d,"
                     "\"fps\":%d,\"fw\":\"s4_mjpeg\",\"sink\":\"%s\",\"arb\":%d,\"vs\":%d,\"credit\":%d}",
                     VIDEO_W, VIDEO_H, bd->rotation, quality, fps,
                     video_sink_mode_name(video_sink_mode()), video_sink_arbiter() ? 1 : 0,
                     video_sink_vsync() ? 1 : 0, CREDIT_FRAMES);
    return stream_send_text(js, n) >= 0 ? ESP_OK : ESP_FAIL;
}

esp_err_t stream_send_set(int quality, int fps)
{
    char js[64];
    int n = snprintf(js, sizeof(js), "{\"t\":\"set\",\"q\":%d,\"fps\":%d}", quality, fps);
    return stream_send_text(js, n) >= 0 ? ESP_OK : ESP_FAIL;
}

/* ---------- WebSocket task side ---------- */

/* esp_websocket_client keeps its socket private and lwIP leaves Nagle on. An
 * acknowledgement is one small segment; with Nagle it can be held back until the PC
 * acknowledges the previous one, which distorts the sender's timing log. Find the
 * session's socket by its peer port and turn Nagle off. */
static void nodelay_on_ws_socket(void)
{
    for (int fd = LWIP_SOCKET_OFFSET; fd < LWIP_SOCKET_OFFSET + CONFIG_LWIP_MAX_SOCKETS; fd++) {
        struct sockaddr_in peer;
        socklen_t len = sizeof(peer);
        if (getpeername(fd, (struct sockaddr *)&peer, &len) == 0 && peer.sin_family == AF_INET &&
            ntohs(peer.sin_port) == s_port) {
            int one = 1;
            int rc = setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            ESP_LOGI(TAG, "TCP_NODELAY on socket %d: %s", fd, rc == 0 ? "set" : "FAILED");
            return;
        }
    }
    ESP_LOGW(TAG, "session socket not found: acknowledgements may be delayed by Nagle");
}

static void frame_begin(int payload_len, bool fin)
{
    s_in_frame = true;
    s_cur = -1;
    s_discard = false;
    s_discard_nobuf = false;
    memset(s_hdr_tmp, 0, sizeof(s_hdr_tmp));
    if (!fin || payload_len < FRAME_HDR_LEN + 128 || payload_len > RX_CAP) {
        s_discard = true;   /* fragmented messages and frames above 256 KB are refused */
        return;
    }
    for (int i = 0; i < RX_BUFS; i++) {
        if (!atomic_exchange(&s_rx[i].busy, true)) {
            s_cur = i;
            return;
        }
    }
    s_discard = true;       /* the sender has more than two frames unacknowledged */
    s_discard_nobuf = true;
}

static void frame_end(int payload_len)
{
    s_in_frame = false;
    if (!s_accept) {   /* the session is being closed: neither shown nor counted */
        if (s_cur >= 0) {
            atomic_store(&s_rx[s_cur].busy, false);
            s_cur = -1;
        }
        return;
    }
    frame_hdr_t hdr;
    memcpy(&hdr, s_cur >= 0 ? s_rx[s_cur].data : s_hdr_tmp, sizeof(hdr));
    bool hdr_ok = hdr.magic[0] == 'B' && hdr.magic[1] == 'J' && payload_len >= FRAME_HDR_LEN;
    frame_msg_t m = {
        .kind = MSG_DROP_ACK,
        .buf = -1,
        .gen = s_gen,
        .seq = hdr.seq,
        .pts_ms = hdr.pts_ms,
    };

    if (hdr_ok) {
        if (s_have_seq && hdr.seq > s_last_seq + 1) {
            stats_count(ST_SEQ_GAP, hdr.seq - s_last_seq - 1);
        }
        s_last_seq = hdr.seq;
        s_have_seq = true;
        s_last_frame_us = esp_timer_get_time();
    }

    if (!s_discard && hdr_ok && hdr.ver == 1 && hdr.w == VIDEO_W && hdr.h == VIDEO_H) {
        m.kind = MSG_FRAME;
        m.buf = (int8_t)s_cur;
        m.len = (uint32_t)payload_len - FRAME_HDR_LEN;
        if (xQueueSend(s_q, &m, 0) == pdTRUE) {
            s_cur = -1;
            return;
        }
        s_discard_nobuf = true;   /* queue full: cannot happen with two buffers */
    }

    /* not decoded */
    if (s_cur >= 0) {
        atomic_store(&s_rx[s_cur].busy, false);
        s_cur = -1;
    }
    stats_count(s_discard_nobuf ? ST_DROP_NOBUF : ST_DROP_BAD, 1);
    static uint32_t warned;
    if (warned++ < 10) {
        ESP_LOGW(TAG, "frame refused: %d bytes, header %s, ver %u, %ux%u, %s", payload_len,
                 hdr_ok ? "ok" : "bad", hdr.ver, hdr.w, hdr.h,
                 s_discard_nobuf ? "no free buffer (credit rule broken)" : "contract");
    }
    if (hdr_ok) {
        m.kind = MSG_DROP_ACK;
        m.buf = -1;
        xQueueSend(s_q, &m, 0);   /* the video task acknowledges it as dropped */
    }
}

static void on_data(const esp_websocket_event_data_t *d)
{
    if (d->op_code != WS_TRANSPORT_OPCODES_BINARY) {
        if (d->op_code == WS_TRANSPORT_OPCODES_CONT && d->payload_offset == 0) {
            stats_count(ST_DROP_BAD, 1);   /* fragmented WebSocket messages are not supported */
        }
        return;   /* text, ping, pong, close: nothing to do here */
    }
    if (d->payload_len <= 0) {
        return;
    }
    if (d->payload_offset == 0 && !s_in_frame) {
        frame_begin(d->payload_len, d->fin);
    }
    if (!s_in_frame || d->data_len <= 0) {
        return;
    }
    if (d->payload_offset < FRAME_HDR_LEN) {
        int n = FRAME_HDR_LEN - d->payload_offset;
        if (n > d->data_len) {
            n = d->data_len;
        }
        memcpy(s_hdr_tmp + d->payload_offset, d->data_ptr, n);
    }
    if (s_cur >= 0 && !s_discard) {
        if (d->payload_offset + d->data_len <= RX_CAP) {
            memcpy(s_rx[s_cur].data + d->payload_offset, d->data_ptr, d->data_len);
        } else {
            s_discard = true;
        }
    }
    if (d->payload_offset + d->data_len >= d->payload_len) {
        frame_end(d->payload_len);
    }
}

static void ws_event(void *arg, esp_event_base_t base, int32_t id, void *event_data)
{
    (void)arg;
    (void)base;
    const esp_websocket_event_data_t *d = event_data;
    switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
        nodelay_on_ws_socket();
        s_last_frame_us = esp_timer_get_time();
        s_connected = true;
        app_post_tagged(APP_EV_WS_CONNECTED, 0, 0, s_gen);
        break;
    case WEBSOCKET_EVENT_DATA:
        on_data(d);
        break;
    case WEBSOCKET_EVENT_ERROR:
        ESP_LOGW(TAG, "WebSocket error: type %d, HTTP status %d, errno %d", d->error_handle.error_type,
                 d->error_handle.esp_ws_handshake_status_code, d->error_handle.esp_transport_sock_errno);
        break;
    case WEBSOCKET_EVENT_DISCONNECTED: {
        s_connected = false;
        int http = d->error_handle.esp_ws_handshake_status_code;
        app_post_tagged(APP_EV_WS_DOWN, (http != 0 && http != 101) ? STREAM_DOWN_REJECTED : STREAM_DOWN_ERROR,
                        http, s_gen);
        break;
    }
    case WEBSOCKET_EVENT_CLOSED:
        s_connected = false;
        app_post_tagged(APP_EV_WS_DOWN, STREAM_DOWN_CLOSED, d->close_status_code, s_gen);
        break;
    default:
        break;
    }
}

/* ---------- control task side ---------- */

bool stream_is_connected(void)
{
    return s_connected;
}

uint32_t stream_generation(void)
{
    return s_gen;
}

uint32_t stream_ms_since_last_frame(void)
{
    return (uint32_t)((esp_timer_get_time() - s_last_frame_us) / 1000);
}

esp_err_t stream_open(const char *host, uint16_t port, const char *key)
{
    stream_close();

    char uri[128];
    char headers[128];
    snprintf(uri, sizeof(uri), "ws://%s:%u" WS_PATH, host, port);
    snprintf(headers, sizeof(headers), "X-Api-Key: %s\r\nX-Device-Id: %s\r\n", key, s_device_id);
    const esp_websocket_client_config_t cfg = {
        .uri = uri,
        .headers = headers,
        .disable_auto_reconnect = true,   /* 4.4: no reconnect loops on live channels */
        .task_name = "video_ws",
        .task_prio = 6,                   /* resource plan 3.11 */
        .task_stack = 6144,
#if CONFIG_S4_PIN_UI_AND_MEDIA_TO_CORE1
        .task_core_id_set = true,
        .task_core_id = 1,
#endif
        .buffer_size = CONFIG_S4_WS_BUFFER_BYTES,
        .network_timeout_ms = 5000,
        .ping_interval_sec = 10,
        .pingpong_timeout_sec = 30,
    };
    esp_websocket_client_handle_t c = esp_websocket_client_init(&cfg);
    if (c == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_websocket_register_events(c, WEBSOCKET_EVENT_ANY, ws_event, NULL);

    s_gen++;   /* frames still queued from an earlier session are released, not shown */
    s_port = port;
    s_in_frame = false;
    s_cur = -1;
    s_have_seq = false;
    s_first_frame_seen = false;
    s_last_frame_us = esp_timer_get_time();
    s_accept = true;

    xSemaphoreTake(s_client_mtx, portMAX_DELAY);
    s_client = c;
    xSemaphoreGive(s_client_mtx);
    esp_err_t err = esp_websocket_client_start(c);
    if (err != ESP_OK) {
        stream_close();
        return err;
    }
    ESP_LOGI(TAG, "connecting to %s as %s", uri, s_device_id);
    return ESP_OK;
}

void stream_close(void)
{
    s_accept = false;
    s_gen++;   /* frames already queued for the video task are released, not shown */
    xSemaphoreTake(s_client_mtx, portMAX_DELAY);
    esp_websocket_client_handle_t c = s_client;
    s_client = NULL;
    bool was_connected = s_connected;
    s_connected = false;
    xSemaphoreGive(s_client_mtx);
    if (c != NULL) {
        /* A clean close needs the peer to answer; only try it on a link that just
         * carried a frame. Otherwise drop the TCP connection (the sender then logs an
         * abrupt end). */
        if (was_connected && stream_ms_since_last_frame() < 2000) {
            esp_websocket_client_close(c, pdMS_TO_TICKS(1500));
        }
        esp_websocket_client_destroy(c);   /* stops the task first if it is still running */
        /* a frame that was half received when the task stopped */
        if (s_cur >= 0) {
            atomic_store(&s_rx[s_cur].busy, false);
            s_cur = -1;
        }
        s_in_frame = false;
    }
    /* let the video task finish the decode it may be in, so that the caller can hand
     * the video area back to LVGL */
    for (int i = 0; i < 50 && (s_video_busy || uxQueueMessagesWaiting(s_q) > 0); i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

/* ---------- video task ---------- */

static void do_frame(const frame_msg_t *m)
{
    static uint32_t video_gen;
    if (m->gen != s_gen) {
        atomic_store(&s_rx[m->buf].busy, false);   /* its session is over */
        return;
    }
    if (video_gen != m->gen) {
        video_gen = m->gen;
        stats_session_begin();
    }
    const uint8_t *jpeg = s_rx[m->buf].data + FRAME_HDR_LEN;
    sink_result_t r = { 0 };
    const char *why = jpeg_check(jpeg, m->len);
    if (why != NULL) {
        stats_count(ST_DROP_BAD, 1);
        static uint32_t warned;
        if (warned++ < 10) {
            ESP_LOGW(TAG, "frame %" PRIu32 " refused before decoding: %s", m->seq, why);
        }
    } else {
        esp_err_t err = video_sink_show(jpeg, m->len, &r);
        if (r.timeout) {
            stats_count(ST_DEC_TIMEOUT, 1);
            why = "timeout";
        } else if (err != ESP_OK) {
            stats_count(ST_DEC_ERR, 1);
            why = "decode";
        } else if (r.not_shown) {
            stats_count(ST_NOT_SHOWN, 1);
            why = "not_shown";
        } else {
            stats_frame_shown(m->len, r.wait_us, r.dec_us, r.total_us, m->pts_ms);
        }
    }
    /* free the buffer BEFORE the acknowledgement: the ack is what lets the sender
     * transmit the frame that will need it */
    atomic_store(&s_rx[m->buf].busy, false);
    if (!s_first_frame_seen) {
        s_first_frame_seen = true;
        app_post_tagged(APP_EV_FIRST_FRAME, 0, 0, m->gen);
    }
    send_ack(m->seq, (r.dec_us + 500) / 1000, why, false);
}

static void do_card(int count, int fps, uint32_t epoch)
{
    static uint8_t *card;
    const size_t len = s_card_end - s_card_start;
    if (card == NULL) {
        /* the embedded file sits in flash-mapped memory; the decoder's DMA wants RAM */
        card = heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
        if (card == NULL) {
            ESP_LOGE(TAG, "no memory for the test card");
            return;
        }
        memcpy(card, s_card_start, len);
    }
    const char *why = jpeg_check(card, len);
    if (why != NULL) {
        ESP_LOGE(TAG, "embedded test card fails the contract check: %s", why);
        return;
    }
    ESP_LOGI(TAG, "test card: %d decode(s) of the embedded %u byte JPEG, %s (the card is drawn for"
             " rotation 90)", count, (unsigned)len, fps > 0 ? "paced" : "back to back");
    stats_session_begin();
    uint32_t ok = 0, min_us = UINT32_MAX, max_us = 0;
    uint64_t sum_us = 0;
    TickType_t wake = xTaskGetTickCount();
    int64_t t0 = esp_timer_get_time();
    for (int i = 0; i < count && epoch == s_card_epoch; i++) {
        sink_result_t r;
        esp_err_t err = video_sink_show(card, len, &r);
        if (err == ESP_OK && !r.not_shown) {
            ok++;
            sum_us += r.dec_us;
            if (r.dec_us < min_us) {
                min_us = r.dec_us;
            }
            if (r.dec_us > max_us) {
                max_us = r.dec_us;
            }
            stats_frame_shown(len, r.wait_us, r.dec_us, r.total_us, (uint32_t)(esp_timer_get_time() / 1000));
        } else if (r.timeout) {
            stats_count(ST_DEC_TIMEOUT, 1);
        } else if (err != ESP_OK) {
            stats_count(ST_DEC_ERR, 1);
            ESP_LOGE(TAG, "test card decode %d failed: %s", i, esp_err_to_name(err));
        } else {
            stats_count(ST_NOT_SHOWN, 1);
        }
        if (fps > 0) {
            vTaskDelayUntil(&wake, pdMS_TO_TICKS(1000 / fps));
        }
    }
    float secs = (esp_timer_get_time() - t0) / 1e6f;
    if (ok > 0) {
        ESP_LOGI(TAG, "test card: %" PRIu32 " of %d decoded in %.2f s (%.1f per second); decode min %.2f"
                 " avg %.2f max %.2f ms", ok, count, secs, ok / secs, min_us / 1000.0f,
                 sum_us / 1000.0f / ok, max_us / 1000.0f);
    } else {
        ESP_LOGE(TAG, "test card: nothing decoded");
    }
}

static void video_task(void *arg)
{
    (void)arg;
    for (;;) {
        frame_msg_t m;
        if (xQueueReceive(s_q, &m, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        s_video_busy = true;
        switch (m.kind) {
        case MSG_FRAME:
            do_frame(&m);
            break;
        case MSG_DROP_ACK:
            if (m.gen == s_gen) {
                send_ack(m.seq, 0, NULL, true);
            }
            break;
        case MSG_CARD:
            do_card(m.count, m.fps, m.gen);
            break;
        default:
            break;
        }
        s_video_busy = false;
    }
}

esp_err_t stream_local_card(int count, int fps)
{
    frame_msg_t m = {
        .kind = MSG_CARD,
        .buf = -1,
        .gen = s_card_epoch,   /* a later stream_local_abort() cancels this request */
        .count = count,
        .fps = fps,
    };
    return xQueueSend(s_q, &m, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

void stream_local_abort(void)
{
    s_card_epoch++;
}

esp_err_t stream_init(void)
{
    const board_display_t *bd = board_display();
    size_t line = bd->cache_line ? bd->cache_line : 128;
    size_t cap = (RX_CAP + line - 1) / line * line;
    for (int i = 0; i < RX_BUFS; i++) {
        /* whole cache lines of their own: the decoder writes the JPEG part back from
         * the cache with an "unaligned" flush, which must not touch a neighbour */
        s_rx[i].data = heap_caps_aligned_calloc(line, 1, cap, MALLOC_CAP_SPIRAM);
        if (s_rx[i].data == NULL) {
            return ESP_ERR_NO_MEM;
        }
        atomic_init(&s_rx[i].busy, false);
    }
    s_cur = -1;
    s_q = xQueueCreate(4, sizeof(frame_msg_t));
    s_client_mtx = xSemaphoreCreateMutex();
    if (s_q == NULL || s_client_mtx == NULL) {
        return ESP_ERR_NO_MEM;
    }
    uint8_t mac[6] = { 0 };
    esp_efuse_mac_get_default(mac);
    snprintf(s_device_id, sizeof(s_device_id), "s4-%02x%02x%02x%02x%02x%02x", mac[0], mac[1], mac[2],
             mac[3], mac[4], mac[5]);

    /* resource plan 3.11: live_video on core 1, priority 6, 6144-byte stack in PSRAM
     * (the task never writes flash) */
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(video_task, "live_video", 6144, NULL, 6, NULL,
#if CONFIG_S4_PIN_UI_AND_MEDIA_TO_CORE1
                                                    1,
#else
                                                    tskNO_AFFINITY,
#endif
                                                    MALLOC_CAP_SPIRAM);
    if (ok != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "%d receive buffers of %u bytes in PSRAM, device id %s", RX_BUFS, (unsigned)cap,
             s_device_id);
    return ESP_OK;
}
