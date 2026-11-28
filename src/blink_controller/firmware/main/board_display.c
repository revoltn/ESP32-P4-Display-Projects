/* Panel, LVGL and touch. See board_display.h.
 * SPDX-License-Identifier: MIT
 *
 * Ported from spikes/s4_mjpeg/main/board_display.c (MIT, same author) with the M1 values kept
 * (LVGL on core 1 at priority 4, 12 KB stack). Facts read in ESP-IDF v5.5.5, esp_lcd_jd9365 1.0.4
 * and the repo's patched esp_lvgl_port 2.9.0 (S4 README section 10):
 *
 *  - Rotation 90 maps landscape (x, y) to panel (y, 1279 - x) on both the PPA and the CPU path.
 *  - JD9365_800_1280_PANEL_60HZ_DPI_CONFIG sets use_dma2d: every LVGL flush is a PPA rotation and
 *    then an asynchronous 2D-DMA copy into fbs[cur_fb_index]; "flush ready" comes from the copy's
 *    interrupt. With tear avoidance off cur_fb_index stays 0: fb0 is displayed, fb1 is idle.
 *  - esp_lcd_dpi_panel_register_event_callbacks() replaces the whole callback set, so the
 *    optional scan-out counter (CONFIG_BLINK_LIVE_VSYNC) registers an exact copy of the port's
 *    one-line "flush ready" callback beside it. Without that option the port's callbacks are
 *    left exactly as the BSP start would leave them. */
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "bsp/display.h"
#include "bsp/esp-bsp.h"
#include "bsp/touch.h"
#include "esp_heap_caps.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_memory_utils.h"
#include "esp_private/esp_cache_private.h"   /* esp_cache_get_alignment(), as the JPEG driver uses it */
#include "lvgl.h"
#include "lvgl_private.h"   /* lv_display_t::flushing, for board_display_wait_flush_idle() (as spike S4) */
#include "sdkconfig.h"

#include "board_display.h"

static const char *TAG = "board_display";

_Static_assert(BSP_LCD_H_RES == PANEL_W && BSP_LCD_V_RES == PANEL_H, "build with CONFIG_BSP_LCD_TYPE_1280_800 (JC8012P4A1C)");
_Static_assert(LIVE_STRIP_W + LIVE_FRAME_H == PANEL_H && LIVE_VIDEO_W + LIVE_STRIP_W == UI_W, "band geometry");

#define ARB_LVGL_WAIT_MS   200
#define ARB_FLUSH_WAIT_MS  100

static lv_display_t *s_disp;
static esp_lcd_panel_handle_t s_panel;
static uint8_t *s_fb0;
static size_t s_cache_line;
static bool s_band_aligned;
static board_display_stats_t s_st;

/* ---------- basics ---------- */

bool board_display_ready(void)
{
    return s_disp != NULL;
}

lv_display_t *board_display_get(void)
{
    return s_disp;
}

bool board_display_lock(uint32_t timeout_ms)
{
    if (s_disp == NULL) {
        return false;
    }
    return lvgl_port_lock(timeout_ms);
}

void board_display_unlock(void)
{
    if (s_disp != NULL) {
        lvgl_port_unlock();
    }
}

bool board_display_wait_flush_idle(uint32_t timeout_ms)
{
    if (s_disp == NULL) {
        return true;
    }
    TickType_t t0 = xTaskGetTickCount();
    while (s_disp->flushing) {
        if ((xTaskGetTickCount() - t0) > pdMS_TO_TICKS(timeout_ms)) {
            return false;
        }
        vTaskDelay(1);
    }
    return true;
}

void board_display_set_brightness(int percent)
{
    if (s_disp != NULL) {
        bsp_display_brightness_set(percent);
    }
}

uint8_t *board_display_band(void)
{
    return s_fb0 != NULL ? s_fb0 + LIVE_BAND_OFFSET : NULL;
}

bool board_display_band_aligned(void)
{
    return s_band_aligned;
}

void board_display_get_stats(board_display_stats_t *out)
{
    *out = s_st;
}

/* ---------- refresh counter ---------- */

static volatile uint32_t s_refresh_count;

static void refr_ready_cb(lv_event_t *e)
{
    (void)e;
    s_refresh_count++;
}

uint32_t board_display_refresh_count(void)
{
    return s_refresh_count;
}

bool board_display_wait_refresh(uint32_t since_count, uint32_t timeout_ms)
{
    TickType_t t0 = xTaskGetTickCount();
    while (s_refresh_count == since_count) {
        if ((xTaskGetTickCount() - t0) > pdMS_TO_TICKS(timeout_ms)) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    return true;
}

/* ---------- 2D-DMA arbiter (S4 video_sink.c) ----------
 * LVGL announces every flush with LV_EVENT_FLUSH_START and LV_EVENT_FLUSH_FINISH around the
 * port's flush callback. The PPA rotation happens inside that callback; the copy into the frame
 * buffer is still running when it returns and is over when lv_display_t::flushing drops to 0.
 * Holding one mutex across that span, and across the decode in the video task, keeps the three
 * 2D-DMA users apart without touching the LVGL port. */

static SemaphoreHandle_t s_arb;
static volatile bool s_arb_on;
static bool s_arb_lvgl_holds;            /* LVGL task only */

static void flush_start_cb(lv_event_t *e)
{
    (void)e;
    if (!s_arb_on || s_arb == NULL) {
        return;
    }
    s_arb_lvgl_holds = xSemaphoreTake(s_arb, pdMS_TO_TICKS(ARB_LVGL_WAIT_MS)) == pdTRUE;
    if (!s_arb_lvgl_holds) {
        s_st.arb_lvgl_waits_failed++;
    }
}

static void flush_finish_cb(lv_event_t *e)
{
    (void)e;
    if (!s_arb_lvgl_holds) {
        return;
    }
    if (!board_display_wait_flush_idle(ARB_FLUSH_WAIT_MS)) {
        s_st.arb_flush_waits_timed_out++;
    }
    s_arb_lvgl_holds = false;
    xSemaphoreGive(s_arb);
}

void board_display_arbiter_enable(bool on)
{
    s_arb_on = on && s_arb != NULL;
}

bool board_display_arbiter_on(void)
{
    return s_arb_on;
}

bool board_display_arbiter_take(uint32_t timeout_ms)
{
    if (!s_arb_on) {
        return false;
    }
    return xSemaphoreTake(s_arb, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

void board_display_arbiter_give(void)
{
    xSemaphoreGive(s_arb);
}

/* ---------- panel scan-out events (CONFIG_BLINK_LIVE_VSYNC) ---------- */

static bool s_frame_events;
static SemaphoreHandle_t s_frame_sem;

bool board_display_frame_events(void)
{
    return s_frame_events;
}

bool board_display_wait_next_frame(uint32_t timeout_ms)
{
    if (!s_frame_events) {
        return false;
    }
    xSemaphoreTake(s_frame_sem, 0);      /* forget a scan-out that ended before the call */
    if (xSemaphoreTake(s_frame_sem, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        s_st.frame_waits_timed_out++;
        return false;
    }
    return true;
}

#if CONFIG_BLINK_LIVE_VSYNC
/* 2D-DMA ISR: LVGL's copy into the frame buffer is complete. Exactly what the LVGL port's
 * lvgl_port_flush_dpi_panel_ready_callback() does. */
static bool on_copy_done(esp_lcd_panel_handle_t panel, esp_lcd_dpi_panel_event_data_t *edata, void *user_ctx)
{
    (void)panel;
    (void)edata;
    lv_display_flush_ready((lv_display_t *)user_ctx);
    return false;
}

/* DW-GDMA ISR: one scan-out of the frame buffer is complete. */
static bool on_frame_done(esp_lcd_panel_handle_t panel, esp_lcd_dpi_panel_event_data_t *edata, void *user_ctx)
{
    (void)panel;
    (void)edata;
    (void)user_ctx;
    s_st.frames++;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_frame_sem, &woken);
    return woken == pdTRUE;
}

static void frame_events_install(void)
{
    s_frame_sem = xSemaphoreCreateBinary();
    if (s_frame_sem == NULL) {
        return;
    }
    const esp_lcd_dpi_panel_event_callbacks_t cbs = {
        .on_color_trans_done = on_copy_done,
        .on_frame_buf_complete = on_frame_done,
    };
    /* Swap the callbacks while no LVGL copy is in flight, so "flush ready" is never lost. */
    lvgl_port_lock(0);
    board_display_wait_flush_idle(100);
    esp_err_t err = esp_lcd_dpi_panel_register_event_callbacks(s_panel, &cbs, s_disp);
    lvgl_port_unlock();
    if (err != ESP_OK) {
        /* the driver checks its arguments first, so the port's callback is still in place */
        ESP_LOGW(TAG, "DPI callbacks not replaced (%s): live view decodes without vsync", esp_err_to_name(err));
        return;
    }
    s_frame_events = true;
}
#endif

/* ---------- start ---------- */

esp_err_t board_display_start(void)
{
    lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    /* bedside_clock: the port's 7168 B default overflows in LVGL 9. Resource plan 3.11: LVGL on
     * core 1 at priority 4, so the SD/USB work on core 0 never waits for a redraw. */
    port_cfg.task_stack = 12288;
    port_cfg.task_affinity = 1;
    port_cfg.task_priority = 4;
    esp_err_t err = lvgl_port_init(&port_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "lvgl_port_init: %s: running headless (the USB drive and uploads do not need it)",
                 esp_err_to_name(err));
        return err;
    }

    bsp_lcd_handles_t h = { 0 };
    err = bsp_display_new_with_handles(NULL, &h);   /* backlight PWM, DSI PHY LDO, DSI bus, JD9365 V2 table */
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "panel init: %s: running headless", esp_err_to_name(err));
        return err;
    }

    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = h.io,
        .panel_handle = h.panel,
        .control_handle = h.control,
        .buffer_size = BSP_LCD_H_RES * 160,
        .double_buffer = false,
        .hres = BSP_LCD_H_RES,
        .vres = BSP_LCD_V_RES,
        .monochrome = false,
        .rotation = {
            .swap_xy = true,
            .mirror_x = false,
            .mirror_y = false,
        },
        .color_format = LV_COLOR_FORMAT_RGB565,
        .flags = {
            .buff_dma = false,
            .buff_spiram = true,
            .swap_bytes = (BSP_LCD_BIGENDIAN ? true : false),
            .sw_rotate = true,   /* landscape on the portrait panel; PPA with CPU fallback */
        },
    };
    const lvgl_port_display_dsi_cfg_t dsi_cfg = {
        .flags = {
            .avoid_tearing = false,
        },
    };
    lv_display_t *disp = lvgl_port_add_disp_dsi(&disp_cfg, &dsi_cfg);
    if (disp == NULL) {
        ESP_LOGE(TAG, "lvgl_port_add_disp_dsi failed: running headless");
        return ESP_FAIL;
    }
    s_panel = h.panel;

    /* Touch (GSL3680, firmware upload at init). Not fatal: the console does the rest. */
    esp_lcd_touch_handle_t tp = NULL;
    bool touch = false;
    if (bsp_touch_new(NULL, &tp) == ESP_OK && tp != NULL) {
        const lvgl_port_touch_cfg_t touch_cfg = {
            .disp = disp,
            .handle = tp,
        };
        touch = lvgl_port_add_touch(&touch_cfg) != NULL;
    }
    if (!touch) {
        ESP_LOGW(TAG, "touch not available: the screens show, the console works");
    }

    /* The displayed frame buffer, for live view. */
    void *fb0 = NULL, *fb1 = NULL;
    if (CONFIG_BSP_LCD_DPI_BUFFER_NUMS >= 2) {
        err = esp_lcd_dpi_panel_get_frame_buffer(h.panel, 2, &fb0, &fb1);
    } else {
        err = esp_lcd_dpi_panel_get_frame_buffer(h.panel, 1, &fb0);
    }
    if (err == ESP_OK && fb0 != NULL) {
        s_fb0 = fb0;
        esp_cache_get_alignment(MALLOC_CAP_SPIRAM, &s_cache_line);
        uintptr_t band = (uintptr_t)s_fb0 + LIVE_BAND_OFFSET;
        s_band_aligned = esp_ptr_external_ram(s_fb0) && s_cache_line != 0 && band % s_cache_line == 0 &&
                         LIVE_BAND_BYTES % s_cache_line == 0;
    } else {
        ESP_LOGE(TAG, "no frame buffer (%s): live view unavailable", esp_err_to_name(err));
    }

    s_arb = xSemaphoreCreateMutex();
    lvgl_port_lock(0);
    s_disp = disp;
    lv_display_set_rotation(disp, LV_DISPLAY_ROTATION_90);
    lv_display_add_event_cb(disp, refr_ready_cb, LV_EVENT_REFR_READY, NULL);
    lv_display_add_event_cb(disp, flush_start_cb, LV_EVENT_FLUSH_START, NULL);
    lv_display_add_event_cb(disp, flush_finish_cb, LV_EVENT_FLUSH_FINISH, NULL);
    lvgl_port_unlock();
#if CONFIG_BLINK_LIVE_VSYNC
    frame_events_install();
#endif
    bsp_display_brightness_set(80);

    ESP_LOGI(TAG, "panel %dx%d RGB565, fb0 %p fb1 %p, cache line %u B; band = rows %u..%u at +%u (%u bytes): %s;"
             " scan-out events %s", PANEL_W, PANEL_H, fb0, fb1, (unsigned)s_cache_line, (unsigned)LIVE_STRIP_W,
             (unsigned)(PANEL_H - 1), (unsigned)LIVE_BAND_OFFSET, (unsigned)LIVE_BAND_BYTES,
             s_band_aligned ? "aligned" : "NOT ALIGNED (live view decodes via a copy)", s_frame_events ? "on" : "off");
    return ESP_OK;
}
