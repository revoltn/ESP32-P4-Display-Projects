/* SPDX-License-Identifier: MIT
 *
 * Spike S4: counters, histograms and the periodic report.
 *
 * Measured here (technical_approach_v01.md 7.1, row S4): decode time, frame rate, the
 * 95th-percentile frame interval, frames dropped, decoder timeouts, minimum free
 * internal RAM and PSRAM, CPU time per task. Latency and tearing are judged by eye
 * and camera (README); "lag" below is only the part of the delay that varies.
 */
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"

#include "app.h"
#include "board_display.h"
#include "stats.h"
#include "stream_client.h"
#include "ui_strip.h"
#include "video_sink.h"

static const char *TAG = "stats";

#define IVL_BINS 512   /* 1 ms per bin; the last bin collects 511 ms and above */
#define DEC_BINS 400   /* 0.25 ms per bin; the last bin collects 99.75 ms and above */
#define MAX_TASKS 48

typedef struct {
    uint32_t frames;
    uint32_t ivl_n;
    uint64_t bytes;
    uint64_t dec_us_sum;
    uint64_t wait_us_sum;
    uint64_t total_us_sum;
    uint64_t lag_ms_sum;
    uint32_t dec_us_max;
    uint32_t ivl_ms_max;
    uint32_t lag_ms_max;
    uint32_t cnt[ST_COUNTERS];
    uint32_t ivl_hist[IVL_BINS];
    uint32_t dec_hist[DEC_BINS];
    int64_t t_start_us;
} acc_t;

typedef struct {
    char name[configMAX_TASK_NAME_LEN];
    uint16_t pct10;        /* tenths of a percent of ONE core */
    int8_t core;           /* -1 = not pinned */
    uint8_t prio;
    uint32_t stack_free;   /* bytes never used */
} cpu_row_t;

/* s_mtx guards the accumulators and is taken by the video task once per frame, so it
 * is only ever held for a copy. s_cpu_mtx guards the CPU table and may be held while
 * printing (a full table is about 150 ms of UART time at 115200 baud). */
static SemaphoreHandle_t s_mtx;
static SemaphoreHandle_t s_cpu_mtx;
static EXT_RAM_BSS_ATTR acc_t s_win;
static EXT_RAM_BSS_ATTR acc_t s_tot;
static EXT_RAM_BSS_ATTR acc_t s_copy;        /* stats task scratch */
static EXT_RAM_BSS_ATTR acc_t s_copy_full;   /* stats_print_full() scratch */
static stats_snapshot_t s_latest;

/* frame-to-frame state (video task only) */
static int64_t s_last_shown_us;
static int32_t s_lag_min_cur = INT32_MAX, s_lag_min_prev = INT32_MAX;
static int64_t s_lag_bucket_us;

/* UI heartbeat (LVGL task writes, stats task reads) */
static volatile int64_t s_ui_last_us;
static volatile uint32_t s_ui_gap_win_ms, s_ui_gap_max_ms;

/* per-task CPU */
static EXT_RAM_BSS_ATTR TaskStatus_t s_ts[MAX_TASKS];
static EXT_RAM_BSS_ATTR struct {
    UBaseType_t num;
    configRUN_TIME_COUNTER_TYPE run;
} s_prev[MAX_TASKS];
static int s_prev_n;
static configRUN_TIME_COUNTER_TYPE s_prev_total;
static EXT_RAM_BSS_ATTR cpu_row_t s_cpu[MAX_TASKS];
static int s_cpu_n;
static float s_cpu_window_s;

static void lock(void)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s_mtx);
}

void stats_setup(void)
{
    s_mtx = xSemaphoreCreateMutex();
    s_cpu_mtx = xSemaphoreCreateMutex();
    configASSERT(s_mtx && s_cpu_mtx);
    int64_t now = esp_timer_get_time();
    s_win.t_start_us = now;
    s_tot.t_start_us = now;
    s_ui_last_us = now;
}

void stats_reset(void)
{
    lock();
    int64_t now = esp_timer_get_time();
    memset(&s_win, 0, sizeof(s_win));
    memset(&s_tot, 0, sizeof(s_tot));
    s_win.t_start_us = now;
    s_tot.t_start_us = now;
    unlock();
    s_ui_gap_win_ms = 0;
    s_ui_gap_max_ms = 0;
    ESP_LOGI(TAG, "counters reset (heap minimums are since boot and cannot be reset)");
}

void stats_session_begin(void)
{
    s_last_shown_us = 0;   /* the pause between two sessions is not a frame interval */
    s_lag_min_cur = INT32_MAX;
    s_lag_min_prev = INT32_MAX;
    s_lag_bucket_us = esp_timer_get_time();
}

void stats_count(stat_counter_t which, uint32_t n)
{
    if (which >= ST_COUNTERS || n == 0) {
        return;
    }
    lock();
    s_win.cnt[which] += n;
    s_tot.cnt[which] += n;
    unlock();
}

static void acc_frame(acc_t *a, uint32_t bytes, uint32_t wait_us, uint32_t dec_us, uint32_t total_us,
                      int32_t ivl_ms, uint32_t lag_ms)
{
    a->frames++;
    a->bytes += bytes;
    a->dec_us_sum += dec_us;
    a->wait_us_sum += wait_us;
    a->total_us_sum += total_us;
    if (dec_us > a->dec_us_max) {
        a->dec_us_max = dec_us;
    }
    uint32_t db = dec_us / 250;
    a->dec_hist[db < DEC_BINS ? db : DEC_BINS - 1]++;
    if (ivl_ms >= 0) {
        a->ivl_n++;
        if ((uint32_t)ivl_ms > a->ivl_ms_max) {
            a->ivl_ms_max = ivl_ms;
        }
        a->ivl_hist[ivl_ms < IVL_BINS ? ivl_ms : IVL_BINS - 1]++;
    }
    a->lag_ms_sum += lag_ms;
    if (lag_ms > a->lag_ms_max) {
        a->lag_ms_max = lag_ms;
    }
}

void stats_frame_shown(uint32_t bytes, uint32_t wait_us, uint32_t dec_us, uint32_t total_us,
                       uint32_t pts_ms)
{
    int64_t now = esp_timer_get_time();
    int32_t ivl_ms = -1;
    if (s_last_shown_us != 0) {
        ivl_ms = (int32_t)((now - s_last_shown_us + 500) / 1000);
    }
    s_last_shown_us = now;

    /* pts_ms runs on the sender's clock. now - pts is the delay plus an unknown, slowly
     * drifting offset; its minimum over the last 30-60 s is the baseline, and what a
     * frame has above that baseline is the part of the delay that queues add. */
    if (now - s_lag_bucket_us > 30 * 1000000LL) {
        s_lag_min_prev = s_lag_min_cur;
        s_lag_min_cur = INT32_MAX;
        s_lag_bucket_us = now;
    }
    int32_t off = (int32_t)((uint32_t)(now / 1000) - pts_ms);
    if (off < s_lag_min_cur) {
        s_lag_min_cur = off;
    }
    int32_t base = s_lag_min_cur < s_lag_min_prev ? s_lag_min_cur : s_lag_min_prev;
    uint32_t lag_ms = (uint32_t)(off - base);
    if (lag_ms > 60000) {
        lag_ms = 0;   /* the sender restarted its clock */
    }

    lock();
    acc_frame(&s_win, bytes, wait_us, dec_us, total_us, ivl_ms, lag_ms);
    acc_frame(&s_tot, bytes, wait_us, dec_us, total_us, ivl_ms, lag_ms);
    unlock();
}

void stats_ui_beat(void)
{
    int64_t now = esp_timer_get_time();
    uint32_t gap = (uint32_t)((now - s_ui_last_us) / 1000);
    s_ui_last_us = now;
    if (gap > s_ui_gap_win_ms) {
        s_ui_gap_win_ms = gap;
    }
    if (gap > s_ui_gap_max_ms) {
        s_ui_gap_max_ms = gap;
    }
}

/* value below which `pct` percent of the n samples fall, as a bin index */
static uint32_t hist_percentile(const uint32_t *hist, int bins, uint32_t n, uint32_t pct)
{
    if (n == 0) {
        return 0;
    }
    uint64_t target = ((uint64_t)n * pct + 99) / 100;
    uint64_t seen = 0;
    for (int i = 0; i < bins; i++) {
        seen += hist[i];
        if (seen >= target) {
            return i;
        }
    }
    return bins - 1;
}

static void make_view(const acc_t *a, int64_t now_us, stats_view_t *v)
{
    memset(v, 0, sizeof(*v));
    v->frames = a->frames;
    v->seconds = (now_us - a->t_start_us) / 1e6f;
    if (v->seconds > 0.001f) {
        v->fps = a->frames / v->seconds;
        v->mbit = a->bytes * 8.0f / v->seconds / 1e6f;
    }
    if (a->frames > 0) {
        v->kb_per_frame = a->bytes / 1024.0f / a->frames;
        v->dec_avg_ms = a->dec_us_sum / 1000.0f / a->frames;
        v->show_avg_ms = a->total_us_sum / 1000.0f / a->frames;
        v->wait_avg_ms = a->wait_us_sum / 1000.0f / a->frames;
        v->lag_avg_ms = (uint32_t)(a->lag_ms_sum / a->frames);
        v->dec_p95_ms = (hist_percentile(a->dec_hist, DEC_BINS, a->frames, 95) + 1) * 0.25f;
    }
    v->dec_max_ms = a->dec_us_max / 1000.0f;
    v->ivl_p95_ms = hist_percentile(a->ivl_hist, IVL_BINS, a->ivl_n, 95);
    v->ivl_max_ms = a->ivl_ms_max;
    v->lag_max_ms = a->lag_ms_max;
    memcpy(v->cnt, a->cnt, sizeof(v->cnt));
}

/* ---------- per-task CPU time ---------- */

static void cpu_sample(void)
{
    static int64_t last_us;
    configRUN_TIME_COUNTER_TYPE total = 0;
    UBaseType_t n = uxTaskGetSystemState(s_ts, MAX_TASKS, &total);
    int64_t now = esp_timer_get_time();
    if (n == 0) {
        ESP_LOGW(TAG, "more than %d tasks: no CPU table", MAX_TASKS);
        return;
    }
    xSemaphoreTake(s_cpu_mtx, portMAX_DELAY);
    configRUN_TIME_COUNTER_TYPE d_total = total - s_prev_total;
    int rows = 0;
    for (UBaseType_t i = 0; i < n; i++) {
        configRUN_TIME_COUNTER_TYPE prev = 0;
        bool known = false;
        for (int j = 0; j < s_prev_n; j++) {
            if (s_prev[j].num == s_ts[i].xTaskNumber) {
                prev = s_prev[j].run;
                known = true;
                break;
            }
        }
        configRUN_TIME_COUNTER_TYPE d = known ? s_ts[i].ulRunTimeCounter - prev : 0;
        cpu_row_t *r = &s_cpu[rows++];
        strlcpy(r->name, s_ts[i].pcTaskName, sizeof(r->name));
        r->pct10 = d_total ? (uint16_t)(((uint64_t)d * 1000) / d_total) : 0;
        r->prio = (uint8_t)s_ts[i].uxCurrentPriority;
        r->stack_free = (uint32_t)s_ts[i].usStackHighWaterMark * sizeof(StackType_t);
#if configTASKLIST_INCLUDE_COREID
        r->core = s_ts[i].xCoreID == tskNO_AFFINITY ? -1 : (int8_t)s_ts[i].xCoreID;
#else
        r->core = -1;
#endif
    }
    for (UBaseType_t i = 0; i < n; i++) {
        s_prev[i].num = s_ts[i].xTaskNumber;
        s_prev[i].run = s_ts[i].ulRunTimeCounter;
    }
    s_prev_n = (int)n;
    s_prev_total = total;
    /* busiest first */
    for (int i = 1; i < rows; i++) {
        cpu_row_t key = s_cpu[i];
        int j = i - 1;
        while (j >= 0 && s_cpu[j].pct10 < key.pct10) {
            s_cpu[j + 1] = s_cpu[j];
            j--;
        }
        s_cpu[j + 1] = key;
    }
    s_cpu_n = rows;
    s_cpu_window_s = last_us ? (now - last_us) / 1e6f : 0;
    xSemaphoreGive(s_cpu_mtx);
    last_us = now;
}

static void print_cpu_table(void)
{
    xSemaphoreTake(s_cpu_mtx, portMAX_DELAY);
    printf("S4 cpu: per task over the last %.1f s, percent of one core (two cores = 200)\n",
           s_cpu_window_s);
    printf("S4 cpu: %-16s core prio   cpu%%  stack-free\n", "task");
    for (int i = 0; i < s_cpu_n; i++) {
        const cpu_row_t *r = &s_cpu[i];
        char core[4];
        if (r->core < 0) {
            strcpy(core, "any");
        } else {
            snprintf(core, sizeof(core), "%d", r->core);
        }
        printf("S4 cpu: %-16s %4s %4u %4u.%u  %u\n", r->name, core, r->prio,
               r->pct10 / 10, r->pct10 % 10, (unsigned)r->stack_free);
    }
    xSemaphoreGive(s_cpu_mtx);
}

/* ---------- reports ---------- */

static void print_line(const stats_snapshot_t *s)
{
    const stats_view_t *w = &s->win;
    printf("S4,t=%" PRIu32 ",state=%s,sink=%s,arb=%d,vs=%d,fps=%.1f,p95=%" PRIu32 ",imax=%" PRIu32
           ",dec=%.1f/%.1f/%.1f,wait=%.1f,show=%.1f,kb=%.1f,mbit=%.2f,lag=%" PRIu32 "/%" PRIu32
           ",nobuf=%" PRIu32 ",bad=%" PRIu32 ",err=%" PRIu32 ",tmo=%" PRIu32 ",notshown=%" PRIu32
           ",gap=%" PRIu32 ",int=%" PRIu32 ",int_min=%" PRIu32 ",dma=%" PRIu32 ",psram=%" PRIu32
           ",psram_min=%" PRIu32 ",ui=%" PRIu32 ",hz=%.1f,rssi=%d\n",
           s->uptime_s, app_state_name(), video_sink_mode_name(video_sink_mode()),
           video_sink_arbiter() ? 1 : 0, video_sink_vsync() ? 1 : 0, w->fps,
           w->ivl_p95_ms, w->ivl_max_ms, w->dec_avg_ms, w->dec_p95_ms, w->dec_max_ms, w->wait_avg_ms,
           w->show_avg_ms, w->kb_per_frame, w->mbit, w->lag_avg_ms, w->lag_max_ms,
           w->cnt[ST_DROP_NOBUF], w->cnt[ST_DROP_BAD], w->cnt[ST_DEC_ERR], w->cnt[ST_DEC_TIMEOUT],
           w->cnt[ST_NOT_SHOWN], w->cnt[ST_SEQ_GAP], s->int_free, s->int_min, s->dma_largest,
           s->psram_free, s->psram_min, s->ui_gap_win_ms, s->panel_hz, s->rssi);
}

static void push_to_sender(const stats_snapshot_t *s)
{
    if (!stream_is_connected()) {
        return;
    }
    const stats_view_t *w = &s->win;
    char js[640];
    int n = snprintf(js, sizeof(js),
                     "{\"t\":\"stat\",\"up\":%" PRIu32 ",\"sink\":\"%s\",\"arb\":%d,\"vs\":%d,\"fps\":%.1f,"
                     "\"p95\":%" PRIu32 ",\"imax\":%" PRIu32 ",\"dec_avg\":%.1f,\"dec_p95\":%.1f,"
                     "\"dec_max\":%.1f,\"wait\":%.1f,\"show\":%.1f,\"lag_avg\":%" PRIu32 ",\"lag_max\":%" PRIu32 ","
                     "\"nobuf\":%" PRIu32 ",\"bad\":%" PRIu32 ",\"err\":%" PRIu32 ",\"tmo\":%" PRIu32 ","
                     "\"gap\":%" PRIu32 ",\"heap\":{\"int_free\":%" PRIu32 ",\"int_min\":%" PRIu32 ","
                     "\"dma_largest\":%" PRIu32 ",\"psram_free\":%" PRIu32 ",\"psram_min\":%" PRIu32 "},"
                     "\"ui_gap\":%" PRIu32 ",\"hz\":%.1f,\"rssi\":%d}",
                     s->uptime_s, video_sink_mode_name(video_sink_mode()), video_sink_arbiter() ? 1 : 0,
                     video_sink_vsync() ? 1 : 0,
                     w->fps, w->ivl_p95_ms, w->ivl_max_ms, w->dec_avg_ms, w->dec_p95_ms, w->dec_max_ms,
                     w->wait_avg_ms, w->show_avg_ms, w->lag_avg_ms, w->lag_max_ms, w->cnt[ST_DROP_NOBUF],
                     w->cnt[ST_DROP_BAD], w->cnt[ST_DEC_ERR], w->cnt[ST_DEC_TIMEOUT], w->cnt[ST_SEQ_GAP],
                     s->int_free, s->int_min, s->dma_largest, s->psram_free, s->psram_min,
                     s->ui_gap_win_ms, s->panel_hz, s->rssi);
    if (n > 0 && n < (int)sizeof(js)) {
        stream_send_text(js, n);
    }
}

void stats_latest(stats_snapshot_t *out)
{
    lock();
    *out = s_latest;
    unlock();
}

void stats_print_full(void)
{
    stats_snapshot_t s;
    stats_latest(&s);
    /* totals up to this moment, not up to the last period */
    lock();
    memcpy(&s_copy_full, &s_tot, sizeof(s_copy_full));
    unlock();
    make_view(&s_copy_full, esp_timer_get_time(), &s.tot);
    const stats_view_t *t = &s.tot;
    sink_counters_t sc;
    video_sink_counters(&sc);

    printf("S4 ==== report at %" PRIu32 " s uptime, state %s, sink %s, arbiter %s, vsync %s ====\n",
           s.uptime_s, app_state_name(), video_sink_mode_name(video_sink_mode()),
           video_sink_arbiter() ? "on" : "off", video_sink_vsync() ? "on" : "off");
    printf("S4 totals over %.0f s: %" PRIu32 " frames shown = %.2f fps; interval p95 %" PRIu32
           " ms, max %" PRIu32 " ms\n", t->seconds, t->frames, t->fps, t->ivl_p95_ms, t->ivl_max_ms);
    printf("S4 decode: avg %.2f ms, p95 %.2f ms, max %.2f ms; scan-out wait avg %.2f ms;"
           " frame-to-panel avg %.2f ms\n",
           t->dec_avg_ms, t->dec_p95_ms, t->dec_max_ms, t->wait_avg_ms, t->show_avg_ms);
    printf("S4 stream: %.1f KB per frame, %.2f Mbit/s; delay above baseline avg %" PRIu32
           " ms, max %" PRIu32 " ms\n", t->kb_per_frame, t->mbit, t->lag_avg_ms, t->lag_max_ms);
    printf("S4 dropped by the display: no buffer %" PRIu32 ", bad frame %" PRIu32 ", decoder error %"
           PRIu32 ", decoder timeout %" PRIu32 ", decoded but not shown %" PRIu32 "\n",
           t->cnt[ST_DROP_NOBUF], t->cnt[ST_DROP_BAD], t->cnt[ST_DEC_ERR], t->cnt[ST_DEC_TIMEOUT],
           t->cnt[ST_NOT_SHOWN]);
    printf("S4 replaced by the sender before sending (seq gaps): %" PRIu32 "; acks not sent: %" PRIu32
           "; sessions %" PRIu32 ", ended without a stop: %" PRIu32 "\n",
           t->cnt[ST_SEQ_GAP], t->cnt[ST_ACK_FAIL], t->cnt[ST_SESSION], t->cnt[ST_WS_DOWN]);
    printf("S4 decoder since boot: timeouts %" PRIu32 ", re-created %" PRIu32 ", errors %" PRIu32
           "; flips %" PRIu32 " (lock busy %" PRIu32 "); scan-out waits timed out %" PRIu32 "\n",
           sc.decoder_timeouts, sc.decoder_recreates, sc.decoder_errors, sc.flips, sc.flip_lock_failures,
           sc.frame_waits_timed_out);
    printf("S4 panel: %" PRIu32 " scan-outs since boot, %.1f per second in the last period\n",
           board_display_frame_count(), s.panel_hz);
    printf("S4 arbiter since boot: LVGL waits failed %" PRIu32 ", video waits failed %" PRIu32
           ", flush waits timed out %" PRIu32 "\n", sc.arbiter_lvgl_waits_failed,
           sc.arbiter_video_waits_failed, sc.arbiter_flush_wait_timeouts);
    printf("S4 log watch since boot: PPA failures %" PRIu32 ", panel draw collisions %" PRIu32 "\n",
           stats_log_hits(0), stats_log_hits(1));
    printf("S4 memory: internal free %" PRIu32 ", minimum since boot %" PRIu32
           ", largest DMA-capable block %" PRIu32 "; PSRAM free %" PRIu32 ", minimum %" PRIu32 "\n",
           s.int_free, s.int_min, s.dma_largest, s.psram_free, s.psram_min);
    printf("S4 strip animation: longest pause %" PRIu32 " ms in the last period, %" PRIu32
           " ms since the last reset; RSSI %d dBm\n", s.ui_gap_win_ms, s.ui_gap_max_ms, s.rssi);
    print_cpu_table();
    printf("S4 ==== end of report ====\n");
}

/* ---------- log watch ----------
 * The patched LVGL port and the DPI driver report their failures only as log lines.
 * app_main.c installs a vprintf hook that calls this with the format string. */
static volatile uint32_t s_log_hits[2];

void stats_log_scan(const char *fmt)
{
    if (fmt == NULL) {
        return;
    }
    if (strstr(fmt, "PPA rotation failed") != NULL || strstr(fmt, "SRM rotate did not complete") != NULL) {
        s_log_hits[0]++;
    } else if (strstr(fmt, "previous draw operation is not finished") != NULL) {
        s_log_hits[1]++;
    }
}

uint32_t stats_log_hits(int which)
{
    return which >= 0 && which < 2 ? s_log_hits[which] : 0;
}

/* ---------- task ---------- */

static void stats_task(void *arg)
{
    (void)arg;
    uint32_t tick = 0;
    uint32_t last_cpu_table = 0;
    bool stalled = false;
    uint32_t last_frames = board_display_frame_count();
    int64_t last_frames_us = esp_timer_get_time();
    cpu_sample();
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        tick++;
        int64_t now = esp_timer_get_time();

        /* a frozen LVGL task holds its mutex for ever: say so instead of hanging too */
        bool stall_now = (now - s_ui_last_us) > 3000000;
        if (stall_now && !stalled) {
            ESP_LOGE(TAG, "UI STALLED: no animation step for %lld ms (LVGL task stuck in a flush?)",
                     (long long)((now - s_ui_last_us) / 1000));
        } else if (!stall_now && stalled) {
            ESP_LOGW(TAG, "UI running again");
        }
        stalled = stall_now;

        if (tick % CONFIG_S4_REPORT_PERIOD_S == 0) {
            stats_snapshot_t s = { 0 };
            lock();
            memcpy(&s_copy, &s_win, sizeof(s_copy));
            memset(&s_win, 0, sizeof(s_win));
            s_win.t_start_us = now;
            unlock();
            make_view(&s_copy, now, &s.win);
            lock();
            memcpy(&s_copy, &s_tot, sizeof(s_copy));
            unlock();
            make_view(&s_copy, now, &s.tot);

            s.int_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
            s.int_min = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
            s.dma_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
            s.psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
            s.psram_min = heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM);
            s.ui_gap_win_ms = s_ui_gap_win_ms;
            s.ui_gap_max_ms = s_ui_gap_max_ms;
            s_ui_gap_win_ms = 0;
            /* a DSI refresh that stopped shows as 0 here, long before anyone notices a
             * frozen picture */
            uint32_t frames = board_display_frame_count();
            if (now > last_frames_us) {
                s.panel_hz = (frames - last_frames) * 1e6f / (float)(now - last_frames_us);
            }
            last_frames = frames;
            last_frames_us = now;
            s.rssi = net_wifi_rssi(true);
            s.uptime_s = (uint32_t)(now / 1000000);
            lock();
            s_latest = s;
            unlock();

            cpu_sample();
            print_line(&s);
            push_to_sender(&s);
            if (CONFIG_S4_CPU_TABLE_PERIOD_S > 0 &&
                s.uptime_s - last_cpu_table >= CONFIG_S4_CPU_TABLE_PERIOD_S) {
                last_cpu_table = s.uptime_s;
                print_cpu_table();
            }
        }
        ui_strip_refresh(stall_now);
    }
}

void stats_task_start(void)
{
    xTaskCreate(stats_task, "s4_stats", 6144, NULL, 2, NULL);
}
