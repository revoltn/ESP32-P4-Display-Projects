/* Live view: sound. See live_audio.h.
 * SPDX-License-Identifier: MIT
 *
 * Codec bring-up from src/bedside_clock/components/bsp_extra/src/bsp_board_extra.c
 * (bsp_extra_codec_init and bsp_extra_codec_set_fs; Apache-2.0, Espressif derivative modified by
 * this repository's author): the BSP fork creates the I2S channels and the ES8311 device, then the
 * device is opened at the chosen format and its output volume set. What is not taken over: the
 * MP3 player, the reconfiguring set_fs (the format here never changes), the record device and the
 * USB sink. One addition: the ES8311 is probed on I2C first, because the BSP's own init asserts
 * when the codec does not answer, and a reset is a drive unplug for the Sync Module. */
#include <stdatomic.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "bsp/esp-bsp.h"
#include "driver/i2c_master.h"
#include "esp_attr.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"

#include "app.h"
#include "bc_chime.h"
#include "bc_live.h"
#include "evlog.h"
#include "live_audio.h"
#include "live_session.h"
#include "settings.h"

static const char *TAG = "live_audio";

#define RATE           16000
#define FRAME_SAMPLES  (BC_LIVE_PCM_BYTES / 2u)      /* 320 mono samples = 20 ms */
#define JIT_SLOTS      12u                           /* > the 10-frame cap */
#define JIT_START      3u                            /* 60 ms */
#define JIT_HIGH       6u                            /* 120 ms */
#define JIT_MAX        10u                           /* 200 ms */
#define JIT_TRIM_MS    2000u
#define TASK_STACK     4096                          /* PSRAM: the task never touches flash */
#define TASK_PRIO      8                             /* resource plan 3.11: audio_play */
#define WS_TASK_STACK  4096                          /* internal (created by the client) */
#define WS_TASK_PRIO   7
#define WS_BUFFER      1024
#define CORE           1
#define FRAME_BYTES    (BC_LIVE_AHDR_LEN + BC_LIVE_PCM_BYTES)

#define AMP_IDLE_OFF_MS 3000u                        /* close the codec this long after playback stops */

static esp_codec_dev_handle_t s_play;               /* speaker task only, after init */
static bool s_ready;
static bool s_init_done;
static TaskHandle_t s_task;

/* Amplifier power (2026-11-22). 0.2.0-m3 kept the codec open from boot: I2S clocks running and the
 * class-D amplifier on GPIO20 powered all day. Wi-Fi drops went from 1 in 11 h (M1, no codec) to
 * one every few minutes from 8 min after that flash, before any live view. The codec is now open
 * only while a session plays (plus AMP_IDLE_OFF_MS), and "live amp hold on" keeps it open for an
 * A/B test. Opened/closed by the speaker task only. */
static bool s_amp_open;                              /* speaker task */
static atomic_bool s_amp_on;                         /* mirror for other tasks */
static atomic_bool s_amp_hold;
static uint32_t s_amp_opens, s_amp_fails;

static bc_jitter_t s_jit;
static SemaphoreHandle_t s_jit_mtx;
static uint8_t *s_jit_mem;
static EXT_RAM_BSS_ATTR uint8_t s_mono[BC_LIVE_PCM_BYTES];
static EXT_RAM_BSS_ATTR int16_t s_stereo[FRAME_SAMPLES * 2u];

static atomic_int s_chime_pattern;                   /* 0 = none pending */
static atomic_int s_chime_volume;

static atomic_bool s_playing;
static atomic_bool s_muted;
static atomic_int s_volume;
static atomic_bool s_save_pending;
static atomic_bool s_heard;
static uint32_t s_write_errors;

/* socket (WebSocket task) */
static esp_websocket_client_handle_t s_client;
static volatile bool s_connected;
static EXT_RAM_BSS_ATTR uint8_t s_frame[FRAME_BYTES];
static size_t s_frame_len;
static bool s_frame_bad;
static uint32_t s_bad;

/* ---------- volume and mute (any task) ---------- */

int live_audio_volume(void)
{
    return atomic_load(&s_volume);
}

bool live_audio_muted(void)
{
    return atomic_load(&s_muted);
}

void live_audio_set_muted(bool muted)
{
    atomic_store(&s_muted, muted);
}

static void save_volume_job(void *arg)
{
    (void)arg;
    atomic_store(&s_save_pending, false);
    settings_set_live_volume((int8_t)atomic_load(&s_volume));   /* NVS: worker only */
}

void live_audio_set_volume(int volume)
{
    if (volume < 0) {
        volume = 0;
    } else if (volume > 100) {
        volume = 100;
    }
    atomic_store(&s_volume, volume);
    if (s_task != NULL) {
        xTaskNotifyGive(s_task);           /* the speaker task applies it to the codec */
    }
    if (!atomic_exchange(&s_save_pending, true) && !app_run_async(save_volume_job, NULL)) {
        atomic_store(&s_save_pending, false);
    }
}

/* ---------- the speaker task: the only user of the codec after init ---------- */

static esp_codec_dev_sample_info_t s_fs = {
    .sample_rate = RATE,
    .channel = 2,
    .bits_per_sample = 16,
};

bool live_audio_amp_on(void)
{
    return atomic_load(&s_amp_on);
}

void live_audio_set_amp_hold(bool hold)
{
    atomic_store(&s_amp_hold, hold);
    if (s_task != NULL) {
        xTaskNotifyGive(s_task);
    }
}

bool live_audio_amp_hold(void)
{
    return atomic_load(&s_amp_hold);
}

/* speaker task: same format every time, so the I2S DMA size never changes */
static bool amp_open(void)
{
    if (s_amp_open) {
        return true;
    }
    int rc = esp_codec_dev_open(s_play, &s_fs);
    if (rc != ESP_CODEC_DEV_OK) {
        if (s_amp_fails++ == 0) {
            evlog_err(EV_UI, "live: codec open failed (%d): no sound", rc);
        }
        return false;
    }
    s_amp_open = true;
    s_amp_opens++;
    atomic_store(&s_amp_on, true);
    return true;
}

static void amp_close(void)
{
    if (!s_amp_open) {
        return;
    }
    esp_codec_dev_close(s_play);           /* DAC muted, amplifier off, I2S clocks stopped */
    s_amp_open = false;
    atomic_store(&s_amp_on, false);
}

void live_audio_chime(int pattern, int volume)
{
    if (!s_ready || s_task == NULL || pattern < 1 || pattern > 2) {
        return;
    }
    atomic_store(&s_chime_volume, volume < 0 ? 0 : (volume > 100 ? 100 : volume));
    atomic_store(&s_chime_pattern, pattern);
    xTaskNotifyGive(s_task);
}

static bool write_frame(const int16_t *mono)      /* mono NULL = silence */
{
    for (unsigned i = 0; i < FRAME_SAMPLES; i++) {
        int16_t v = mono != NULL ? mono[i] : 0;
        s_stereo[2 * i] = v;
        s_stereo[2 * i + 1] = v;
    }
    return esp_codec_dev_write(s_play, s_stereo, (int)sizeof(s_stereo)) == ESP_CODEC_DEV_OK;
}

/* Speaker task, nothing else playing. The amplifier is on from the open to the close: about 1.3 s. */
static void play_chime(int pattern, int volume)
{
    bc_chime_t c;
    if (!bc_chime_start(&c, pattern) || !amp_open()) {
        return;
    }
    bool ok = esp_codec_dev_set_out_vol(s_play, volume) == ESP_CODEC_DEV_OK;
    int16_t mono[BC_CHIME_FRAME];
    for (int i = 0; ok && i < 2; i++) {
        ok = write_frame(NULL);                    /* let the amplifier settle before the tone */
    }
    while (ok && bc_chime_next(&c, mono)) {
        ok = write_frame(mono);
    }
    for (int i = 0; ok && i < 2; i++) {
        ok = write_frame(NULL);
    }
    if (!ok) {
        evlog_warn(EV_UI, "chime: speaker write failed");
    }
    vTaskDelay(pdMS_TO_TICKS(250));                /* the I2S ring drains before the clocks stop */
    esp_codec_dev_set_out_vol(s_play, atomic_load(&s_volume));
    if (!atomic_load(&s_amp_hold) && !atomic_load(&s_playing)) {
        amp_close();
    }
}

static void speaker_task(void *arg)
{
    (void)arg;
    int applied = -1;
    int64_t idle_since = esp_timer_get_time();
    for (;;) {
        int chime = atomic_exchange(&s_chime_pattern, 0);
        if (chime != 0 && !atomic_load(&s_playing)) {
            play_chime(chime, atomic_load(&s_chime_volume));
            applied = -1;                          /* the live volume goes back on at the next open */
            idle_since = esp_timer_get_time();
        }
        bool playing = atomic_load(&s_playing);
        bool want_amp = playing || atomic_load(&s_amp_hold);
        if (want_amp) {
            idle_since = esp_timer_get_time();
            if (!s_amp_open && amp_open()) {
                applied = -1;              /* re-apply the volume to the freshly opened codec */
            }
        } else if (s_amp_open && esp_timer_get_time() - idle_since >= (int64_t)AMP_IDLE_OFF_MS * 1000) {
            amp_close();
        }
        int want = atomic_load(&s_volume);
        if (s_amp_open && want != applied) {
            if (esp_codec_dev_set_out_vol(s_play, want) == ESP_CODEC_DEV_OK) {
                applied = want;
            } else {
                applied = want;            /* do not hammer the I2C bus; journaled once */
                evlog_warn(EV_UI, "live: codec volume not set");
            }
        }
        if (!playing || !s_amp_open) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(s_amp_open ? 500 : 1000));
            continue;
        }
        bool got;
        xSemaphoreTake(s_jit_mtx, portMAX_DELAY);
        got = bc_jitter_pop(&s_jit, s_mono, app_now_ms());
        xSemaphoreGive(s_jit_mtx);
        if (got && !atomic_load(&s_muted)) {
            const int16_t *in = (const int16_t *)s_mono;
            for (unsigned i = 0; i < FRAME_SAMPLES; i++) {
                s_stereo[2 * i] = in[i];
                s_stereo[2 * i + 1] = in[i];
            }
        } else {
            memset(s_stereo, 0, sizeof(s_stereo));   /* priming, underrun or muted */
        }
        /* Blocks while the I2S DMA ring is full: this is what paces the loop at 20 ms. */
        if (esp_codec_dev_write(s_play, s_stereo, (int)sizeof(s_stereo)) != ESP_CODEC_DEV_OK) {
            if (s_write_errors++ == 0) {
                evlog_warn(EV_UI, "live: speaker write failed");
            }
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
}

/* ---------- the audio socket (WebSocket task) ---------- */

static void frame_done(void)
{
    uint8_t type = 0;
    uint16_t seq = 0;
    if (s_frame_bad || s_frame_len != FRAME_BYTES || !bc_live_parse_ahdr(s_frame, s_frame_len, &type, &seq) ||
        type != 1) {
        s_bad++;
        return;
    }
    atomic_store(&s_heard, true);
    if (!atomic_load(&s_playing)) {
        return;
    }
    xSemaphoreTake(s_jit_mtx, portMAX_DELAY);
    bc_jitter_push(&s_jit, seq, s_frame + BC_LIVE_AHDR_LEN, app_now_ms());
    xSemaphoreGive(s_jit_mtx);
}

static void ws_event(void *arg, esp_event_base_t base, int32_t id, void *event_data)
{
    (void)base;
    const uint32_t gen = (uint32_t)(uintptr_t)arg;
    const esp_websocket_event_data_t *d = event_data;
    switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
        s_connected = true;
        s_frame_len = 0;
        live_session_post(LIVE_EV_AUDIO_UP, gen, 0, 0, NULL);
        break;
    case WEBSOCKET_EVENT_DISCONNECTED:
    case WEBSOCKET_EVENT_CLOSED:
        s_connected = false;
        live_session_post(LIVE_EV_AUDIO_DOWN, gen, 0, 0, NULL);
        break;
    case WEBSOCKET_EVENT_DATA:
        if (d == NULL || d->op_code != WS_TRANSPORT_OPCODES_BINARY || d->payload_len <= 0 ||
            d->payload_offset < 0 || d->data_len < 0) {
            break;                         /* text, ping, pong, close: nothing from the hub here */
        }
        if (d->payload_offset == 0) {
            s_frame_len = 0;
            s_frame_bad = d->payload_len != (int)FRAME_BYTES;
        }
        if (!s_frame_bad && (size_t)d->payload_offset == s_frame_len &&
            s_frame_len + (size_t)d->data_len <= FRAME_BYTES) {
            memcpy(s_frame + s_frame_len, d->data_ptr, (size_t)d->data_len);
            s_frame_len += (size_t)d->data_len;
        } else {
            s_frame_bad = true;
        }
        if (d->payload_offset + d->data_len >= d->payload_len) {
            frame_done();
        }
        break;
    default:
        break;
    }
}

bool live_audio_connected(void)
{
    return s_connected;
}

bool live_audio_heard(void)
{
    return atomic_load(&s_heard);
}

esp_err_t live_audio_open(const char *uri, const char *headers, uint32_t gen)
{
    live_audio_close();
    atomic_store(&s_heard, false);
    atomic_store(&s_muted, false);          /* every session starts with sound */
    if (s_ready) {
        xSemaphoreTake(s_jit_mtx, portMAX_DELAY);
        bc_jitter_reset(&s_jit);
        xSemaphoreGive(s_jit_mtx);
        atomic_store(&s_playing, true);
        xTaskNotifyGive(s_task);
    }
    if (uri == NULL || uri[0] == '\0') {
        return ESP_ERR_NOT_FOUND;           /* the hub offered no audio */
    }
    const esp_websocket_client_config_t cfg = {
        .uri = uri,
        .headers = headers,
        .disable_auto_reconnect = true,    /* 4.4: no reconnect loops on live channels */
        .task_name = "audio_ws",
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
    s_frame_len = 0;
    s_client = c;
    esp_err_t err = esp_websocket_client_start(c);
    if (err != ESP_OK) {
        live_audio_close();
    }
    return err;
}

void live_audio_stop(void)
{
    atomic_store(&s_playing, false);
    if (s_jit_mtx != NULL) {
        xSemaphoreTake(s_jit_mtx, portMAX_DELAY);
        bc_jitter_reset(&s_jit);
        xSemaphoreGive(s_jit_mtx);
    }
}

void live_audio_close(void)
{
    esp_websocket_client_handle_t c = s_client;
    s_client = NULL;
    if (c == NULL) {
        return;
    }
    if (s_connected) {
        esp_websocket_client_close(c, pdMS_TO_TICKS(1000));
    }
    s_connected = false;
    esp_websocket_client_destroy(c);
}

void live_audio_get_stats(live_audio_stats_t *out)
{
    memset(out, 0, sizeof(*out));
    out->codec_ok = s_ready;
    out->bad = s_bad;
    out->amp_on = atomic_load(&s_amp_on);
    out->amp_hold = atomic_load(&s_amp_hold);
    out->amp_opens = s_amp_opens;
    out->amp_fails = s_amp_fails;
    if (s_jit_mtx == NULL) {
        return;
    }
    xSemaphoreTake(s_jit_mtx, portMAX_DELAY);
    out->frames = s_jit.pushed;
    out->underruns = s_jit.underruns;
    out->dropped_full = s_jit.dropped_full;
    out->dropped_trim = s_jit.dropped_trim;
    out->dropped_late = s_jit.dropped_late;
    out->gaps = s_jit.gaps;
    out->level_ms = bc_jitter_level(&s_jit) * 20u;
    xSemaphoreGive(s_jit_mtx);
}

bool live_audio_ready(void)
{
    return s_ready;
}

/* ---------- boot step 8 ---------- */

static bool codec_open(void)
{
    /* The BSP asserts when the ES8311 does not answer; ask the bus first. */
    if (bsp_i2c_init() != ESP_OK || bsp_i2c_get_handle() == NULL ||
        i2c_master_probe(bsp_i2c_get_handle(), ES8311_CODEC_DEFAULT_ADDR >> 1, 100) != ESP_OK) {
        evlog_err(EV_UI, "live: ES8311 codec not answering: no sound");
        return false;
    }
    s_play = bsp_audio_codec_speaker_init();   /* I2S channels, ES8311, PA on GPIO20 */
    if (s_play == NULL) {
        evlog_err(EV_UI, "live: speaker init failed: no sound");
        return false;
    }
    /* Open once at boot as a self-test (the format is fixed from here on), then close: the
     * speaker task opens it again for each session. */
    int rc = esp_codec_dev_open(s_play, &s_fs);
    if (rc != ESP_CODEC_DEV_OK) {
        evlog_err(EV_UI, "live: codec open failed (%d): no sound", rc);
        return false;
    }
    esp_codec_dev_close(s_play);
    return true;
}

esp_err_t live_audio_init(void)
{
    if (s_init_done) {
        return ESP_OK;
    }
    s_init_done = true;
    atomic_init(&s_playing, false);
    atomic_init(&s_muted, false);
    atomic_init(&s_heard, false);
    atomic_init(&s_save_pending, false);
    atomic_init(&s_amp_on, false);
    atomic_init(&s_amp_hold, false);
    atomic_init(&s_chime_pattern, 0);
    atomic_init(&s_chime_volume, 45);
    atomic_init(&s_volume, settings_live_volume());
    s_jit_mem = heap_caps_malloc(JIT_SLOTS * BC_LIVE_PCM_BYTES, MALLOC_CAP_SPIRAM);
    s_jit_mtx = xSemaphoreCreateMutex();
    if (s_jit_mem == NULL || s_jit_mtx == NULL ||
        !bc_jitter_init(&s_jit, s_jit_mem, JIT_SLOTS, JIT_START, JIT_HIGH, JIT_MAX, JIT_TRIM_MS)) {
        evlog_err(EV_UI, "live: no memory for the audio buffer: no sound");
        return ESP_ERR_NO_MEM;
    }
    size_t int_before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    if (!codec_open()) {
        return ESP_OK;                     /* live view without sound */
    }
    if (xTaskCreatePinnedToCoreWithCaps(speaker_task, "audio_play", TASK_STACK, NULL, TASK_PRIO, &s_task, CORE,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        evlog_err(EV_UI, "live: no speaker task: no sound");
        return ESP_OK;
    }
    s_ready = true;
    ESP_LOGI(TAG, "codec ready (16 kHz 16-bit stereo, opened per session), volume %d; internal RAM used %d bytes",
             atomic_load(&s_volume), (int)(int_before - heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
    return ESP_OK;
}
