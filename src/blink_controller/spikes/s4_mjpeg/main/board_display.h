/* SPDX-License-Identifier: MIT
 *
 * Spike S4: panel + LVGL start-up and access to the DPI frame buffers.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_lcd_types.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    lv_display_t *disp;
    esp_lcd_panel_handle_t panel;  /* the DPI panel (esp_lcd_jd9365 returns it with its own vtable) */
    uint8_t *fb[2];                /* DPI frame buffers; fb[1] is NULL with one buffer */
    int num_fbs;
    size_t fb_bytes;               /* 800 * 1280 * 2 */
    size_t cache_line;             /* PSRAM cache line: the alignment unit for DMA-written buffers */
    int rotation;                  /* LVGL rotation: 90 or 270 */
    size_t band_off;               /* byte offset of the video band in a frame buffer */
    size_t strip_off;              /* byte offset of the control strip */
    bool has_touch;
    bool frame_events;             /* the panel's end-of-scan-out interrupt is counted */
} board_display_t;

/* Same sequence as bsp_display_start_with_config() in the BSP fork, with the values
 * bedside_clock passes, but through the public pieces so the panel handle is kept. */
esp_err_t board_display_start(void);
const board_display_t *board_display(void);

/* Wait (bounded) until LVGL's last flush has reached the frame buffer. Call with the
 * LVGL lock held or from the LVGL task. Returns false on timeout. */
bool board_display_wait_flush_idle(uint32_t timeout_ms);

/* Number of refresh cycles LVGL has completed (LV_EVENT_REFR_READY). To wait until
 * LVGL has drawn something: take the lock, invalidate, read this count, release the
 * lock, then call board_display_wait_refresh(count, timeout) WITHOUT the lock. */
uint32_t board_display_refresh_count(void);
bool board_display_wait_refresh(uint32_t since_count, uint32_t timeout_ms);

/* Panel scan-outs completed since boot (about 60 per second; 0 when frame_events is
 * false). At each one the DPI driver picks the buffer for the next scan-out, which
 * then starts after the vertical blanking, at panel row 0. */
uint32_t board_display_frame_count(void);
/* Block until the next scan-out completes. false on timeout or without frame events. */
bool board_display_wait_next_frame(uint32_t timeout_ms);
/* Block until the frame count differs from `count`. false on timeout or without
 * frame events. */
bool board_display_wait_frame_after(uint32_t count, uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
