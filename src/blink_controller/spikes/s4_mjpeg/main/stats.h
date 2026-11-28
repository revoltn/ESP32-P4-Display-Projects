/* SPDX-License-Identifier: MIT
 *
 * Spike S4: the measurements of technical_approach_v01.md 7.1, row S4.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ST_DROP_NOBUF = 0,   /* frame arrived with both receive buffers busy (sender broke the credit rule) */
    ST_DROP_BAD,         /* header or JPEG failed the contract checks; not decoded */
    ST_DEC_ERR,          /* the decoder reported an error */
    ST_DEC_TIMEOUT,      /* the decoder did not finish in time */
    ST_NOT_SHOWN,        /* decoded but not put on the panel (flip mode, LVGL lock busy) */
    ST_SEQ_GAP,          /* frames the sender replaced before sending (holes in seq) */
    ST_ACK_FAIL,         /* an acknowledgement could not be sent */
    ST_SESSION,          /* sessions started */
    ST_WS_DOWN,          /* sessions that ended without a user stop */
    ST_COUNTERS
} stat_counter_t;

typedef struct {
    uint32_t frames;        /* frames shown */
    float seconds;          /* length of the period */
    float fps;
    float kb_per_frame;
    float mbit;
    uint32_t ivl_p95_ms;    /* 95th percentile of the interval between shown frames */
    uint32_t ivl_max_ms;
    float dec_avg_ms;       /* jpeg_decoder_process() */
    float dec_p95_ms;
    float dec_max_ms;
    float show_avg_ms;      /* scan-out wait + arbiter wait + decode + copy or flip */
    float wait_avg_ms;      /* the scan-out wait alone (vsync on, flip sink) */
    uint32_t lag_avg_ms;    /* delay above the best frame of the last minute (network + queue) */
    uint32_t lag_max_ms;
    uint32_t cnt[ST_COUNTERS];
} stats_view_t;

typedef struct {
    stats_view_t win;       /* the last report period */
    stats_view_t tot;       /* since boot or the last reset */
    uint32_t int_free, int_min, dma_largest;   /* internal RAM, bytes */
    uint32_t psram_free, psram_min;
    uint32_t ui_gap_win_ms, ui_gap_max_ms;     /* longest pause of the strip animation */
    float panel_hz;                            /* panel scan-outs per second (about 60) */
    int rssi;
    uint32_t uptime_s;
} stats_snapshot_t;

/* Not "stats_init": lwIP's stats.h defines a function-like macro of that name, which
 * breaks any file that includes both headers. */
void stats_setup(void);
void stats_task_start(void);
void stats_reset(void);

/* video task */
void stats_session_begin(void);
void stats_frame_shown(uint32_t bytes, uint32_t wait_us, uint32_t dec_us, uint32_t total_us,
                       uint32_t pts_ms);
void stats_count(stat_counter_t which, uint32_t n);

/* LVGL task: called from the strip animation on every animation step */
void stats_ui_beat(void);

/* latest numbers (refreshed once per report period) */
void stats_latest(stats_snapshot_t *out);

/* full report with the per-task CPU table, on the serial port */
void stats_print_full(void);

/* Log watch: the patched LVGL port and the DPI driver report their failures only as
 * log lines. app_main.c hooks vprintf and passes every format string here.
 * which: 0 = PPA rotation failures, 1 = "previous draw operation is not finished". */
void stats_log_scan(const char *fmt);
uint32_t stats_log_hits(int which);

#ifdef __cplusplus
}
#endif
