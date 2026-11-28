/* The shared hardware JPEG decoder and its aligned buffers (technical approach 3.7).
 * SPDX-License-Identifier: MIT
 *
 * One decoder engine, shared by the stills and live video (media_jpeg_decode_into, below; the
 * stills are paused while live view runs). Spike S4 (README section 10) found that three users
 * share one 2D-DMA engine on this chip: the PPA rotation in the LVGL port, the panel's copy
 * into the frame buffer, and the JPEG decoder; and that a decoder timeout recovered while a
 * decode is still queued can stop another user's transfer and freeze LVGL. So a decode runs
 * only while the LVGL lock is held and LVGL's last flush has finished: no PPA rotation and
 * no panel copy can be in flight, the decoder has the engine to itself, and the queued case
 * cannot arise. A still takes about 10 ms to decode; LVGL waits that long at most. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t decodes, errors, timeouts, recreates, lock_timeouts, flush_waits_timed_out;
    uint32_t last_ms, max_ms;
    uint32_t arb_waits_failed;          /* live decodes that did not get the 2D-DMA arbiter */
} media_jpeg_stats_t;

esp_err_t media_jpeg_init(void);

/* A buffer the decoder accepts (PSRAM, cache-line aligned in address and size). output: an
 * RGB565 destination; otherwise a compressed source. *got = the usable size. */
void *media_jpeg_alloc(size_t size, bool output, size_t *got);

/* Decode a baseline JPEG to little-endian RGB565 (what LVGL's RGB565 expects). The picture is
 * written rounded up to whole MCUs: 640x360 4:2:0 fills 640x368. *w, *h: the picture's size;
 * *stride_px: the width of one written row (w rounded up to the MCU width).
 * ESP_ERR_INVALID_SIZE when it does not fit out_cap, ESP_ERR_TIMEOUT when the display lock or
 * the decoder timed out. */
esp_err_t media_jpeg_decode(const uint8_t *jpg, size_t len, uint8_t *out, size_t out_cap, uint32_t *w,
                            uint32_t *h, uint32_t *stride_px);

/* Live video (technical approach 3.8): decode a frame the caller has checked (bc_live_jpeg_check:
 * it fills out_size exactly) straight into out, the panel's video band. Does not take the display
 * lock, which would stop the strip for every frame; instead the hardware decode alone runs under
 * the 2D-DMA arbiter (board_display_arbiter_take, when enabled). Same engine, mutex and timeout
 * recovery as the stills: on ESP_ERR_TIMEOUT the engine is deleted only after two more timeout
 * periods and re-created (S4 README section 10). *dec_us: time inside the hardware decode. */
esp_err_t media_jpeg_decode_into(const uint8_t *jpg, size_t len, uint8_t *out, size_t out_size, uint32_t *dec_us);

void media_jpeg_get_stats(media_jpeg_stats_t *out);

#ifdef __cplusplus
}
#endif
