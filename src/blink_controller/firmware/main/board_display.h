/* Panel, LVGL and touch, the way bedside_clock starts them on the JC8012P4A1C, in landscape
 * 1280x800 (LVGL rotation 90 on the 800x1280 portrait panel, PPA rotation in the patched port),
 * plus what live view needs from the panel (technical approach 3.8).
 * SPDX-License-Identifier: MIT
 *
 * Same values as src/bedside_clock/main/app_main.c (buffer 160 rows in PSRAM, no double
 * buffer, software rotation, 12 KB LVGL stack) plus the resource plan's LVGL placement (core 1,
 * priority 4). bsp_display_start_with_config() keeps the panel handle to itself, and the handle
 * is the only public way to the DPI frame buffers, so the BSP's steps are repeated here with its
 * public functions, in the same order and with the same values (spike S4's board_display.c).
 *
 * Live view: at rotation 90 landscape (x, y) is panel (y, 1279 - x), so the 160 px control strip
 * on the right (x 1120..1279) is panel rows 0..159 and the 1120x800 video area on the left is
 * panel rows 160..1279: one contiguous block of the displayed frame buffer ("the band"), which
 * the hardware JPEG decoder writes directly. With tear avoidance off the DPI driver always
 * scans out frame buffer 0; the second buffer stays idle. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UI_W 1280
#define UI_H 800

#define PANEL_W          800
#define PANEL_H          1280
#define LIVE_STRIP_W     160                       /* landscape x 1120..1279 = panel rows 0..159 */
#define LIVE_VIDEO_W     1120                      /* landscape x 0..1119 = panel rows 160..1279 */
#define LIVE_FRAME_W     800                       /* the JPEG on the wire, already rotated */
#define LIVE_FRAME_H     1120
#define LIVE_ROTATION    90                        /* reported to the hub (register, POST /live) */
#define LIVE_BAND_OFFSET ((size_t)PANEL_W * LIVE_STRIP_W * 2u)    /*   256,000 bytes */
#define LIVE_BAND_BYTES  ((size_t)PANEL_W * LIVE_FRAME_H * 2u)    /* 1,792,000 bytes */

esp_err_t board_display_start(void);
bool board_display_ready(void);
lv_display_t *board_display_get(void);

/* The LVGL port lock with a timeout (0 = wait forever). Recursive: callbacks may take it too. */
bool board_display_lock(uint32_t timeout_ms);
void board_display_unlock(void);

/* Wait (bounded) until LVGL's last flush has reached the frame buffer: the PPA rotation and
 * the panel's 2D-DMA copy are then both idle. Call with the lock held or from the LVGL task. */
bool board_display_wait_flush_idle(uint32_t timeout_ms);

void board_display_set_brightness(int percent);

/* ---- live view ---- */

/* Row 160 of the displayed frame buffer, or NULL without one. */
uint8_t *board_display_band(void);
/* Address and size of the band are whole PSRAM cache lines (the decoder's rule). Checked at
 * start, not assumed; false means "decode elsewhere and copy". */
bool board_display_band_aligned(void);

/* LVGL refresh cycles completed (LV_EVENT_REFR_READY). To let LVGL finish a change before the
 * decoder takes the band: change under the lock, read this, unlock, then wait without the lock. */
uint32_t board_display_refresh_count(void);
bool board_display_wait_refresh(uint32_t since_count, uint32_t timeout_ms);

/* The 2D-DMA arbiter (S4 "arb on"): while enabled, every LVGL flush (PPA rotation + panel copy)
 * and every decode taken with board_display_arbiter_take() exclude each other. The JPEG decoder,
 * the PPA and the panel copy share one 2D-DMA engine on this chip; a decoder timeout while
 * another user is queued can stop that user's transfer and freeze LVGL (S4 README section 10). */
void board_display_arbiter_enable(bool on);
bool board_display_arbiter_on(void);
/* False when the arbiter is off or LVGL held it for timeout_ms (decode anyway, counted). */
bool board_display_arbiter_take(uint32_t timeout_ms);
void board_display_arbiter_give(void);

/* Panel scan-out events (only with CONFIG_BLINK_LIVE_VSYNC, which replaces the DPI callbacks).
 * board_display_wait_next_frame() blocks until the next scan-out completes. */
bool board_display_frame_events(void);
bool board_display_wait_next_frame(uint32_t timeout_ms);

typedef struct {
    uint32_t arb_lvgl_waits_failed;    /* LVGL could not get the arbiter within 200 ms */
    uint32_t arb_flush_waits_timed_out;
    uint32_t frames;                   /* scan-outs (0 without frame events) */
    uint32_t frame_waits_timed_out;
} board_display_stats_t;

void board_display_get_stats(board_display_stats_t *out);

#ifdef __cplusplus
}
#endif
