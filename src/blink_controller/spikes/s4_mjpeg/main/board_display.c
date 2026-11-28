/* SPDX-License-Identifier: MIT
 *
 * Spike S4: bring the JD9365 panel, LVGL and the touch controller up the way
 * bedside_clock does on the JC8012P4A1C, and expose the DPI frame buffers.
 *
 * bedside_clock calls bsp_display_start_with_config(); that function keeps the
 * esp_lcd panel handle to itself, and the handle is the only public way to the frame
 * buffers (esp_lcd_dpi_panel_get_frame_buffer). So the same steps are done here with
 * the BSP's and the LVGL port's public functions, in the same order and with the same
 * values (compare bsp_display_lcd_init() in
 * src/bedside_clock/components/espressif__esp32_p4_function_ev_board/esp32_p4_function_ev_board.c
 * and the bsp_display_cfg_t in src/bedside_clock/main/app_main.c).
 *
 * Facts read from the sources this depends on (ESP-IDF v5.5.5, esp_lcd_jd9365 1.0.4,
 * the repo's esp_lvgl_port 2.9.0 with its LOCAL PATCH):
 *
 *  - Rotation 90 in the port maps landscape (x, y) to panel (px = y, py = 1279 - x),
 *    on both the PPA path (lcd_ppa.c) and the CPU path (lvgl_port_rotate_area). A strip
 *    on the right edge of the landscape screen is therefore panel rows 0..159 and the
 *    video area rows 160..1279, as the design says. Rotation 270 maps to
 *    (px = 799 - y, py = x): band rows 0..1119, strip rows 1120..1279.
 *  - JD9365_800_1280_PANEL_60HZ_DPI_CONFIG sets flags.use_dma2d, so LVGL's
 *    esp_lcd_panel_draw_bitmap() is an asynchronous 2D-DMA copy into
 *    fbs[cur_fb_index]; "flush ready" comes from that copy's interrupt.
 *  - With tear avoidance off nobody ever passes a frame-buffer pointer to
 *    draw_bitmap(), so cur_fb_index stays 0: fb[0] is displayed, fb[1] is idle.
 *  - The DPI driver (esp_lcd_panel_dpi.c) re-arms its DW-GDMA link list in the
 *    "transfer done" interrupt at the end of every scan-out and picks the buffer
 *    for the next scan-out there, from cur_fb_index. That interrupt is exported as
 *    on_frame_buf_complete. The LVGL port registers only on_color_trans_done (with
 *    tear avoidance off), and esp_lcd_dpi_panel_register_event_callbacks() replaces
 *    the whole callback set, so this file registers both: its own copy of the
 *    port's one-line "flush ready" callback, plus a frame counter. The counter
 *    gives the video path a start-of-scan signal (vsync-aligned decode, exact flip
 *    settle) and the statistics a panel refresh rate.
 */
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_memory_utils.h"
#include "esp_private/esp_cache_private.h"   /* esp_cache_get_alignment(), as the JPEG driver uses it */
#include "bsp/esp-bsp.h"
#include "bsp/display.h"
#include "bsp/touch.h"
#include "lvgl.h"
#include "lvgl_private.h"   /* lv_display_t::flushing, for board_display_wait_flush_idle() */
#include "sdkconfig.h"

#include "app.h"
#include "board_display.h"

static const char *TAG = "board_display";

_Static_assert(BSP_LCD_H_RES == PANEL_W && BSP_LCD_V_RES == PANEL_H,
               "build with CONFIG_BSP_LCD_TYPE_1280_800 (JC8012P4A1C)");

static board_display_t s_bd;

const board_display_t *board_display(void)
{
    return &s_bd;
}

bool board_display_wait_flush_idle(uint32_t timeout_ms)
{
    TickType_t t0 = xTaskGetTickCount();
    while (s_bd.disp->flushing) {
        if ((xTaskGetTickCount() - t0) > pdMS_TO_TICKS(timeout_ms)) {
            return false;
        }
        vTaskDelay(1);
    }
    return true;
}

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

/* ---------- panel scan-out events ---------- */

static volatile uint32_t s_frames_done;
static SemaphoreHandle_t s_frame_sem;

/* 2D-DMA ISR: LVGL's copy into the frame buffer is complete. Exactly what the LVGL
 * port's lvgl_port_flush_dpi_panel_ready_callback() does. */
static bool on_copy_done(esp_lcd_panel_handle_t panel, esp_lcd_dpi_panel_event_data_t *edata,
                         void *user_ctx)
{
    (void)panel;
    (void)edata;
    lv_display_flush_ready((lv_display_t *)user_ctx);
    return false;
}

/* DW-GDMA ISR: one scan-out of the frame buffer is complete and the next one starts
 * after the vertical blanking, from fbs[cur_fb_index]. */
static bool on_frame_done(esp_lcd_panel_handle_t panel, esp_lcd_dpi_panel_event_data_t *edata,
                          void *user_ctx)
{
    (void)panel;
    (void)edata;
    (void)user_ctx;
    s_frames_done++;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_frame_sem, &woken);
    return woken == pdTRUE;
}

uint32_t board_display_frame_count(void)
{
    return s_frames_done;
}

bool board_display_wait_next_frame(uint32_t timeout_ms)
{
    if (!s_bd.frame_events) {
        return false;
    }
    xSemaphoreTake(s_frame_sem, 0);   /* forget a scan-out that ended before the call */
    return xSemaphoreTake(s_frame_sem, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

bool board_display_wait_frame_after(uint32_t count, uint32_t timeout_ms)
{
    if (!s_bd.frame_events) {
        return false;
    }
    TickType_t t0 = xTaskGetTickCount();
    const TickType_t limit = pdMS_TO_TICKS(timeout_ms);
    while (s_frames_done == count) {
        TickType_t spent = xTaskGetTickCount() - t0;
        if (spent >= limit) {
            return false;
        }
        xSemaphoreTake(s_frame_sem, limit - spent);
    }
    return true;
}

static void frame_events_install(esp_lcd_panel_handle_t panel)
{
    s_frame_sem = xSemaphoreCreateBinary();
    if (s_frame_sem == NULL) {
        ESP_LOGW(TAG, "no memory for the frame semaphore: no scan-out events");
        return;
    }
    const esp_lcd_dpi_panel_event_callbacks_t cbs = {
        .on_color_trans_done = on_copy_done,
        .on_frame_buf_complete = on_frame_done,
    };
    /* Swap the callbacks while no LVGL copy is in flight, so that "flush ready" is
     * never lost between the two registrations. */
    lvgl_port_lock(0);
    board_display_wait_flush_idle(100);
    esp_err_t err = esp_lcd_dpi_panel_register_event_callbacks(panel, &cbs, s_bd.disp);
    lvgl_port_unlock();
    if (err != ESP_OK) {
        /* the driver checks its arguments before it touches anything, so the port's
         * callback is still in place */
        ESP_LOGW(TAG, "DPI callbacks not replaced (%s): no scan-out events, vsync alignment"
                 " unavailable, flip waits a fixed time", esp_err_to_name(err));
        return;
    }
    s_bd.frame_events = true;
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

esp_err_t board_display_start(void)
{
    lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    port_cfg.task_stack = 12288;   /* bedside_clock: the 7168 default overflows in LVGL 9 */
#if CONFIG_S4_PIN_UI_AND_MEDIA_TO_CORE1
    port_cfg.task_affinity = 1;    /* resource plan, technical approach 3.11 */
#endif
    esp_err_t err = lvgl_port_init(&port_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "lvgl_port_init: %s", esp_err_to_name(err));
        return err;
    }

    bsp_lcd_handles_t h = { 0 };
    err = bsp_display_new_with_handles(NULL, &h);   /* LDO ch3, DSI bus, JD9365 V2 table, backlight PWM */
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "panel init: %s", esp_err_to_name(err));
        return err;
    }

    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = h.io,
        .panel_handle = h.panel,
        .control_handle = h.control,
        .buffer_size = BSP_LCD_H_RES * 160,   /* as bedside_clock: one chunk = the whole strip */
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
    s_bd.disp = lvgl_port_add_disp_dsi(&disp_cfg, &dsi_cfg);
    if (s_bd.disp == NULL) {
        ESP_LOGE(TAG, "lvgl_port_add_disp_dsi failed");
        return ESP_FAIL;
    }
    s_bd.panel = h.panel;
    frame_events_install(h.panel);

    /* Touch: GSL3680, firmware upload at init (about 800 ms). Not fatal: the serial
     * console can do everything the buttons do. */
    esp_lcd_touch_handle_t tp = NULL;
    if (bsp_touch_new(NULL, &tp) == ESP_OK && tp != NULL) {
        const lvgl_port_touch_cfg_t touch_cfg = {
            .disp = s_bd.disp,
            .handle = tp,
        };
        s_bd.has_touch = lvgl_port_add_touch(&touch_cfg) != NULL;
    }
    if (!s_bd.has_touch) {
        ESP_LOGW(TAG, "touch not available: use the serial console");
    }

    /* Frame buffers. */
    void *fb0 = NULL, *fb1 = NULL;
    s_bd.num_fbs = CONFIG_BSP_LCD_DPI_BUFFER_NUMS >= 2 ? 2 : 1;
    if (s_bd.num_fbs == 2) {
        err = esp_lcd_dpi_panel_get_frame_buffer(h.panel, 2, &fb0, &fb1);
    } else {
        err = esp_lcd_dpi_panel_get_frame_buffer(h.panel, 1, &fb0);
    }
    if (err != ESP_OK || fb0 == NULL) {
        ESP_LOGE(TAG, "esp_lcd_dpi_panel_get_frame_buffer: %s", esp_err_to_name(err));
        return err != ESP_OK ? err : ESP_FAIL;
    }
    s_bd.fb[0] = fb0;
    s_bd.fb[1] = fb1;
    s_bd.fb_bytes = (size_t)PANEL_W * PANEL_H * BYTES_PER_PX;
    esp_cache_get_alignment(MALLOC_CAP_SPIRAM, &s_bd.cache_line);

#if CONFIG_S4_ROTATION_270
    s_bd.rotation = 270;
    s_bd.band_off = 0;
    s_bd.strip_off = BAND_BYTES;
#else
    s_bd.rotation = 90;
    s_bd.strip_off = 0;
    s_bd.band_off = STRIP_BYTES;
#endif

    lvgl_port_lock(0);
    lv_display_set_rotation(s_bd.disp, s_bd.rotation == 270 ? LV_DISPLAY_ROTATION_270
                                                             : LV_DISPLAY_ROTATION_90);
    lv_display_add_event_cb(s_bd.disp, refr_ready_cb, LV_EVENT_REFR_READY, NULL);
    lvgl_port_unlock();
    bsp_display_brightness_set(80);

    ESP_LOGI(TAG, "panel %dx%d RGB565, %d frame buffer(s): fb0 %p fb1 %p (%s), cache line %u B,"
             " scan-out events %s", PANEL_W, PANEL_H, s_bd.num_fbs, s_bd.fb[0], s_bd.fb[1],
             esp_ptr_external_ram(s_bd.fb[0]) ? "PSRAM" : "internal", (unsigned)s_bd.cache_line,
             s_bd.frame_events ? "on" : "OFF");
    ESP_LOGI(TAG, "LVGL rotation %d: video band = panel rows %u..%u (byte offset %u, %u bytes),"
             " strip = rows %u..%u", s_bd.rotation,
             (unsigned)(s_bd.band_off / (PANEL_W * BYTES_PER_PX)),
             (unsigned)(s_bd.band_off / (PANEL_W * BYTES_PER_PX)) + BAND_ROWS - 1,
             (unsigned)s_bd.band_off, (unsigned)BAND_BYTES,
             (unsigned)(s_bd.strip_off / (PANEL_W * BYTES_PER_PX)),
             (unsigned)(s_bd.strip_off / (PANEL_W * BYTES_PER_PX)) + STRIP_ROWS - 1);
    return ESP_OK;
}
