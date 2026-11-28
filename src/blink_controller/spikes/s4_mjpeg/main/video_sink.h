/* SPDX-License-Identifier: MIT
 *
 * Spike S4: hardware JPEG decode into the reserved band of the DPI frame buffer.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SINK_INPLACE = 0,  /* the design: decode into the rows of the displayed frame buffer */
    SINK_BLIT,         /* fallback: decode into a PSRAM buffer, memcpy into the frame buffer */
    SINK_FLIP,         /* fallback: decode into the idle frame buffer, then swap buffers */
    SINK_MODE_COUNT
} sink_mode_t;

typedef struct {
    uint32_t wait_us;    /* waiting for a scan-out event before the decode (vsync on, flip) */
    uint32_t dec_us;     /* time inside jpeg_decoder_process() */
    uint32_t total_us;   /* wait, arbiter, decode, copy or flip: until the picture is on its way out */
    bool timeout;        /* the decoder did not finish within CONFIG_S4_DECODE_TIMEOUT_MS */
    bool not_shown;      /* decoded, but the flip could not be made (LVGL lock busy) */
} sink_result_t;

typedef struct {
    uint32_t decoder_timeouts;
    uint32_t decoder_recreates;
    uint32_t decoder_errors;
    uint32_t arbiter_lvgl_waits_failed;   /* LVGL could not get the arbiter within 200 ms */
    uint32_t arbiter_video_waits_failed;
    uint32_t arbiter_flush_wait_timeouts; /* LVGL's flush did not finish within 100 ms */
    uint32_t flips;
    uint32_t flip_lock_failures;
    uint32_t frame_waits_timed_out;       /* no scan-out event within 40 ms: the DSI refresh stopped? */
} sink_counters_t;

esp_err_t video_sink_init(void);

/* Only while no frame is being decoded (the control task stops the stream first). */
esp_err_t video_sink_set_mode(sink_mode_t mode);
sink_mode_t video_sink_mode(void);
const char *video_sink_mode_name(sink_mode_t mode);

void video_sink_set_arbiter(bool on);
bool video_sink_arbiter(void);

/* In-place sink: start each decode right after a panel scan-out has ended, so that
 * the decoder runs ahead of the scan (tear-free if a decode takes < ~16 ms).
 * ESP_ERR_NOT_SUPPORTED when the panel's scan-out events are not available. */
esp_err_t video_sink_set_vsync(bool on);
bool video_sink_vsync(void);

/* Decode one validated 800x1120 4:2:0 baseline JPEG and put it on the panel.
 * Called by the video task only. */
esp_err_t video_sink_show(const uint8_t *jpeg, size_t len, sink_result_t *res);

/* CPU-drawn colour bars in the band: checks the frame-buffer address, the band
 * geometry and the RGB565 byte order without the decoder. */
void video_sink_fill_bars(void);

void video_sink_counters(sink_counters_t *out);

#ifdef __cplusplus
}
#endif
