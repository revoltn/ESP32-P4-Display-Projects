/* SPDX-License-Identifier: MIT
 *
 * Spike S4: hardware JPEG decode into the reserved band of the DPI frame buffer
 * (technical_approach_v01.md 3.8). No PPA, no LVGL image widget, no draw_bitmap in the
 * default path.
 *
 * What the ESP-IDF v5.5.5 sources require (components/esp_driver_jpeg/jpeg_decode.c):
 *
 *  - jpeg_decoder_process() refuses an output buffer unless esp_dma_is_buffer_
 *    alignment_satisfied() holds for both the ADDRESS and the SIZE passed in; for PSRAM
 *    that means multiples of the L2 cache line (128 bytes with this sdkconfig). It then
 *    invalidates that whole range in the cache twice (before and after the decode) with
 *    assert()s on the result. The band satisfies this by arithmetic: the frame buffer
 *    comes from heap_caps_calloc(MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA), which is cache-line
 *    aligned; 160 rows are 256,000 bytes = 2000 lines; the band is 1,792,000 bytes =
 *    14,000 lines. It is still checked at run time in video_sink_init().
 *  - The output size is process_h x process_v x 2: the picture rounded up to whole MCUs.
 *    800 x 1120 is a multiple of 16 both ways, so nothing is written past the band.
 *    A 4:2:0 picture whose height is not a multiple of 16 would overrun into the next
 *    rows; stream_client.c rejects any frame that is not exactly 800 x 1120 4:2:0.
 *  - RGB565 output always goes through the 2D-DMA "YUV420 to RGB565" conversion on RX
 *    channel 0, the only RX channel with reorder and colour conversion on this silicon.
 *  - The timeout is one xQueueReceive(timeout_tick) on the decoder's event queue. On
 *    expiry the driver calls dma2d_force_end() and returns ESP_ERR_TIMEOUT.
 *
 * Hazard found in the drivers, relevant to "re-create the decoder on timeout"
 * (esp_hw_support/dma/dma2d.c, dma2d_enqueue() and dma2d_force_end()):
 *  - Started decode that hangs: dma2d_force_end() stops its channels and frees them.
 *    Re-creating the engine afterwards is safe. This is the case 3.8 has in mind.
 *  - Decode still QUEUED for the whole timeout (RX channel 0 held by another client):
 *    dma2d_force_end() judges "in flight" from the rx_chan pointer the reused
 *    transaction element kept from the PREVIOUS decode, i.e. RX channel 0. That
 *    channel is busy, so it stops and frees the other client's transaction (a PPA
 *    rotation or the panel copy, whose completion interrupt then never comes) and
 *    the queued decode starts late. If force_end does not run, the queue keeps an
 *    element whose descriptor pointer is a stack variable of the returned
 *    jpeg_decoder_process(), and the next decode inserts the same element again.
 *    Neither can be fixed from outside the driver. In normal operation RX channel 0
 *    is free (the PPA and the panel copy take channel 1 first, and LVGL never runs
 *    them at the same time), so this needs something else to be stuck already.
 * This file waits two timeout periods before deleting the engine so that a late
 * decode can finish into memory that still exists; every timeout is counted and
 * logged, and the arbiter ("arb on") removes the overlap altogether.
 *
 * Tearing: the panel scans its rows top to bottom (panel row 0 first) in 16.1 ms of
 * a 16.6 ms period (V2 timing: 70 MHz, 880 x 1324 total), and the decoder writes the
 * band top to bottom in 16-row stripes. Started right after a scan-out has ended
 * ("vsync on"), the decoder begins about 160 rows (2 ms) ahead of the scan at
 * rotation 90 and, as long as one decode takes less than about 16 ms, stays ahead:
 * the whole new picture is shown in the next scan-out and nothing tears. (At rotation
 * 270 the band starts at row 0 and the lead is only the vertical blanking, 0.6 ms.)
 * Started at a random moment ("vsync off", the design as written) the scan and the
 * decoder can cross inside the band, and that scan-out shows an edge.
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/jpeg_decode.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_memory_utils.h"
#include "esp_timer.h"
#include "lvgl.h"
#include "sdkconfig.h"

#include "app.h"
#include "board_display.h"
#include "video_sink.h"

static const char *TAG = "video_sink";

/* A flip takes effect when the panel's current refresh ends (the DPI driver switches
 * its DMA link list in the frame-done interrupt). The old front buffer must not be
 * written before that: with scan-out events this waits for the first one after the
 * flip; without them it waits a fixed time, one V2 refresh (60.1 Hz = 16.6 ms) plus
 * margin. */
#define FLIP_SETTLE_US 18000
#define FRAME_WAIT_MS  40   /* bound for any wait on a scan-out event (2.4 periods) */

#if CONFIG_S4_JPEG_ORDER_RGB
#define ORDER_VALUE JPEG_DEC_RGB_ELEMENT_ORDER_RGB
#define ORDER_NAME  "RGB order"
#else
#define ORDER_VALUE JPEG_DEC_RGB_ELEMENT_ORDER_BGR   /* as the vendor demo for this board */
#define ORDER_NAME  "BGR order"
#endif

static const jpeg_decode_cfg_t s_decode_cfg = {
    .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
    .rgb_order = ORDER_VALUE,
    .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,       /* JFIF */
};

static jpeg_decoder_handle_t s_dec;
static sink_mode_t s_mode;
static int s_front;            /* the frame buffer the panel is scanning out */
static bool s_direct_ok;       /* the band obeys the decoder's alignment rule */
static uint8_t *s_scratch;     /* SINK_BLIT target */
static int64_t s_flip_us;
static uint32_t s_flip_frame;  /* scan-out count right after the last flip */
static volatile bool s_vsync_on;
static SemaphoreHandle_t s_arb;
static volatile bool s_arb_on;
static bool s_arb_lvgl_holds;
static sink_counters_t s_cnt;

static const char *const s_mode_names[SINK_MODE_COUNT] = { "inplace", "blit", "flip" };

const char *video_sink_mode_name(sink_mode_t mode)
{
    return mode < SINK_MODE_COUNT ? s_mode_names[mode] : "?";
}

sink_mode_t video_sink_mode(void)
{
    return s_mode;
}

void video_sink_counters(sink_counters_t *out)
{
    *out = s_cnt;
}

/* ---------- decoder engine ---------- */

static esp_err_t decoder_create(void)
{
    const jpeg_decode_engine_cfg_t cfg = {
        .intr_priority = 0,
        .timeout_ms = CONFIG_S4_DECODE_TIMEOUT_MS,
    };
    esp_err_t err = jpeg_new_decoder_engine(&cfg, &s_dec);
    if (err != ESP_OK) {
        s_dec = NULL;
        ESP_LOGE(TAG, "jpeg_new_decoder_engine: %s", esp_err_to_name(err));
    }
    return err;
}

static void decoder_recreate(void)
{
    /* see the hazard note at the top of this file */
    vTaskDelay(pdMS_TO_TICKS(2 * CONFIG_S4_DECODE_TIMEOUT_MS));
    if (s_dec != NULL) {
        jpeg_del_decoder_engine(s_dec);
        s_dec = NULL;
    }
    if (decoder_create() == ESP_OK) {
        s_cnt.decoder_recreates++;
    }
}

/* ---------- optional 2D-DMA arbiter ----------
 * LVGL announces every flush with LV_EVENT_FLUSH_START and LV_EVENT_FLUSH_FINISH around
 * the port's flush callback (lv_refr.c, call_flush_cb). The PPA rotation happens inside
 * that callback; the copy into the frame buffer is still running when it returns and is
 * over when lv_display_t::flushing drops to 0. Holding one mutex across that span, and
 * across jpeg_decoder_process() in the video task, keeps the three 2D-DMA users apart
 * without touching the LVGL port. */

static void lvgl_flush_start_cb(lv_event_t *e)
{
    (void)e;
    if (!s_arb_on) {
        return;
    }
    s_arb_lvgl_holds = xSemaphoreTake(s_arb, pdMS_TO_TICKS(200)) == pdTRUE;
    if (!s_arb_lvgl_holds) {
        s_cnt.arbiter_lvgl_waits_failed++;
    }
}

static void lvgl_flush_finish_cb(lv_event_t *e)
{
    (void)e;
    if (!s_arb_lvgl_holds) {
        return;
    }
    if (!board_display_wait_flush_idle(100)) {
        s_cnt.arbiter_flush_wait_timeouts++;
    }
    s_arb_lvgl_holds = false;
    xSemaphoreGive(s_arb);
}

void video_sink_set_arbiter(bool on)
{
    s_arb_on = on;
    ESP_LOGI(TAG, "2D-DMA arbiter %s", on ? "ON: decode and LVGL flush never overlap"
                                           : "off (the design: no lock)");
}

bool video_sink_arbiter(void)
{
    return s_arb_on;
}

/* ---------- vsync-aligned start (see "Tearing" at the top) ---------- */

esp_err_t video_sink_set_vsync(bool on)
{
    if (on && !board_display()->frame_events) {
        ESP_LOGE(TAG, "vsync alignment needs the panel's scan-out events, which are off");
        return ESP_ERR_NOT_SUPPORTED;
    }
    s_vsync_on = on;
    ESP_LOGI(TAG, "decode start %s", on ? "aligned to the end of a scan-out (vsync on)"
                                        : "as soon as a frame is ready (vsync off, the design)");
    return ESP_OK;
}

bool video_sink_vsync(void)
{
    return s_vsync_on;
}

/* ---------- init / mode ---------- */

static bool aligned(const void *p, size_t size, size_t line)
{
    return line != 0 && ((uintptr_t)p % line) == 0 && (size % line) == 0;
}

esp_err_t video_sink_init(void)
{
    const board_display_t *bd = board_display();

    s_arb = xSemaphoreCreateMutex();
    if (s_arb == NULL) {
        return ESP_ERR_NO_MEM;
    }
    lvgl_port_lock(0);
    lv_display_add_event_cb(bd->disp, lvgl_flush_start_cb, LV_EVENT_FLUSH_START, NULL);
    lv_display_add_event_cb(bd->disp, lvgl_flush_finish_cb, LV_EVENT_FLUSH_FINISH, NULL);
    lvgl_port_unlock();
#if CONFIG_S4_DMA2D_ARBITER_DEFAULT
    s_arb_on = true;
#endif
#if CONFIG_S4_VSYNC_ALIGN_DEFAULT
    s_vsync_on = bd->frame_events;
#endif

    /* The alignment rule of 3.8, checked instead of assumed. */
    s_direct_ok = esp_ptr_external_ram(bd->fb[0]);
    for (int i = 0; i < bd->num_fbs; i++) {
        bool band_ok = aligned(bd->fb[i] + bd->band_off, BAND_BYTES, bd->cache_line);
        bool strip_ok = aligned(bd->fb[i] + bd->strip_off, STRIP_BYTES, bd->cache_line);
        ESP_LOGI(TAG, "fb%d band @%p + %u bytes: %s; strip @%p + %u bytes: %s", i,
                 bd->fb[i] + bd->band_off, (unsigned)BAND_BYTES, band_ok ? "aligned" : "NOT ALIGNED",
                 bd->fb[i] + bd->strip_off, (unsigned)STRIP_BYTES, strip_ok ? "aligned" : "NOT ALIGNED");
        s_direct_ok = s_direct_ok && band_ok && strip_ok;
    }
    if (!s_direct_ok) {
        ESP_LOGE(TAG, "the band is not cache-line aligned: in-place and flip are unavailable,"
                 " falling back to blit. Report this: the design's alignment claim is wrong here.");
    }

    esp_err_t err = decoder_create();
    if (err != ESP_OK) {
        return err;
    }

    sink_mode_t want = SINK_INPLACE;
#if CONFIG_S4_SINK_DEFAULT_BLIT
    want = SINK_BLIT;
#elif CONFIG_S4_SINK_DEFAULT_FLIP
    want = SINK_FLIP;
#endif
    if (video_sink_set_mode(want) != ESP_OK) {
        err = video_sink_set_mode(SINK_BLIT);
    }
    ESP_LOGI(TAG, "decoder ready: RGB565 %s, timeout %d ms, sink %s, arbiter %s, vsync %s",
             ORDER_NAME, CONFIG_S4_DECODE_TIMEOUT_MS, video_sink_mode_name(s_mode),
             s_arb_on ? "on" : "off", s_vsync_on ? "on" : "off");
    return err;
}

esp_err_t video_sink_set_mode(sink_mode_t mode)
{
    const board_display_t *bd = board_display();
    switch (mode) {
    case SINK_INPLACE:
        if (!s_direct_ok) {
            return ESP_ERR_NOT_SUPPORTED;
        }
        break;
    case SINK_FLIP:
        if (!s_direct_ok || bd->num_fbs < 2) {
            ESP_LOGE(TAG, "flip needs two aligned frame buffers (CONFIG_BSP_LCD_DPI_BUFFER_NUMS=2)");
            return ESP_ERR_NOT_SUPPORTED;
        }
        break;
    case SINK_BLIT:
        if (s_scratch == NULL) {
            const jpeg_decode_memory_alloc_cfg_t mem = {
                .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER,
            };
            size_t got = 0;
            s_scratch = jpeg_alloc_decoder_mem(BAND_BYTES, &mem, &got);
            if (s_scratch == NULL || got < BAND_BYTES) {
                ESP_LOGE(TAG, "no PSRAM for the %u byte blit buffer", (unsigned)BAND_BYTES);
                return ESP_ERR_NO_MEM;
            }
        }
        break;
    default:
        return ESP_ERR_INVALID_ARG;
    }
    s_mode = mode;
    ESP_LOGI(TAG, "sink: %s", video_sink_mode_name(mode));
    return ESP_OK;
}

/* ---------- the two fallbacks ---------- */

static void blit(void)
{
    const board_display_t *bd = board_display();
    uint8_t *dst = bd->fb[s_front] + bd->band_off;
    /* The decoder wrote s_scratch behind the cache and invalidated it, so this read is
     * fresh; the copy lands in the cache and must be written back for the DSI DMA. */
    memcpy(dst, s_scratch, BAND_BYTES);
    esp_cache_msync(dst, BAND_BYTES, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
}

/* Swap the displayed buffer. EXPERIMENTAL: the design's version of this patches the
 * LVGL port so that strip updates go to both buffers; here the strip is copied across
 * at every flip instead, under the LVGL lock, which costs a 256 KB copy per frame and
 * makes the video wait for LVGL.
 *
 * The only public way to change the DPI panel's buffer is esp_lcd_panel_draw_bitmap()
 * with a pointer inside a frame buffer: the driver then skips the copy, writes back
 * the cache for the given rows, sets cur_fb_index and calls on_color_trans_done, which
 * is the LVGL port's "flush ready". That stray "flush ready" is harmless only because
 * the LVGL lock is held and no flush is in flight at that moment. */
static esp_err_t flip_to(int back)
{
    const board_display_t *bd = board_display();
    if (!lvgl_port_lock(50)) {
        s_cnt.flip_lock_failures++;
        return ESP_ERR_TIMEOUT;
    }
    board_display_wait_flush_idle(30);
    uint8_t *src = bd->fb[s_front] + bd->strip_off;
    uint8_t *dst = bd->fb[back] + bd->strip_off;
    /* the strip in the front buffer was written by 2D-DMA, behind the cache */
    esp_cache_msync(src, STRIP_BYTES, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
    memcpy(dst, src, STRIP_BYTES);
    esp_cache_msync(dst, STRIP_BYTES, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    esp_err_t err = esp_lcd_panel_draw_bitmap(bd->panel, 0, 0, PANEL_W, 1, bd->fb[back]);
    if (err == ESP_OK) {
        s_front = back;
        s_flip_us = esp_timer_get_time();
        /* read AFTER the switch: the next scan-out event is certain to have seen it */
        s_flip_frame = board_display_frame_count();
        s_cnt.flips++;
    }
    lvgl_port_unlock();
    return err;
}

/* Flip sink: block until the buffer that was displayed before the last flip is no
 * longer being scanned out. */
static void wait_flip_settled(void)
{
    if (board_display()->frame_events) {
        if (!board_display_wait_frame_after(s_flip_frame, FRAME_WAIT_MS)) {
            s_cnt.frame_waits_timed_out++;
        }
        return;
    }
    int64_t wait_us = s_flip_us + FLIP_SETTLE_US - esp_timer_get_time();
    if (wait_us > 0) {
        vTaskDelay(pdMS_TO_TICKS(wait_us / 1000) + 1);
    }
}

/* ---------- one frame ---------- */

esp_err_t video_sink_show(const uint8_t *jpeg, size_t len, sink_result_t *res)
{
    const board_display_t *bd = board_display();
    memset(res, 0, sizeof(*res));
    if (s_dec == NULL && decoder_create() != ESP_OK) {
        return ESP_ERR_INVALID_STATE;
    }

    int64_t t0 = esp_timer_get_time();
    uint8_t *target;
    int back = s_front;
    switch (s_mode) {
    case SINK_BLIT:
        target = s_scratch;
        break;
    case SINK_FLIP:
        back = s_front ^ 1;
        wait_flip_settled();
        target = bd->fb[back] + bd->band_off;
        break;
    default:
        target = bd->fb[s_front] + bd->band_off;
        /* start at the top of a scan-out so that the decoder stays ahead of the scan */
        if (s_vsync_on && !board_display_wait_next_frame(FRAME_WAIT_MS)) {
            s_cnt.frame_waits_timed_out++;
        }
        break;
    }
    res->wait_us = (uint32_t)(esp_timer_get_time() - t0);

    bool arb = s_arb_on;
    if (arb && xSemaphoreTake(s_arb, pdMS_TO_TICKS(100)) != pdTRUE) {
        arb = false;
        s_cnt.arbiter_video_waits_failed++;
    }
    int64_t t1 = esp_timer_get_time();
    uint32_t out_len = 0;
    esp_err_t err = jpeg_decoder_process(s_dec, &s_decode_cfg, jpeg, len, target, BAND_BYTES, &out_len);
    int64_t t2 = esp_timer_get_time();
    if (arb) {
        xSemaphoreGive(s_arb);
    }
    res->dec_us = (uint32_t)(t2 - t1);

    if (err == ESP_ERR_TIMEOUT) {
        res->timeout = true;
        s_cnt.decoder_timeouts++;
        ESP_LOGE(TAG, "DECODER TIMEOUT #%u after %u ms (%u byte frame): re-creating the engine",
                 (unsigned)s_cnt.decoder_timeouts, (unsigned)(res->dec_us / 1000), (unsigned)len);
        decoder_recreate();
    } else if (err != ESP_OK) {
        s_cnt.decoder_errors++;
    } else if (out_len != BAND_BYTES) {
        /* cannot happen for a frame that passed the 800x1120 4:2:0 check */
        s_cnt.decoder_errors++;
        err = ESP_ERR_INVALID_SIZE;
    } else if (s_mode == SINK_BLIT) {
        blit();
    } else if (s_mode == SINK_FLIP) {
        if (flip_to(back) != ESP_OK) {
            res->not_shown = true;
        }
    }
    res->total_us = (uint32_t)(esp_timer_get_time() - t0);
    return err;
}

/* ---------- CPU test picture ---------- */

void video_sink_fill_bars(void)
{
    const board_display_t *bd = board_display();
    /* RGB565 as the panel reads it: white yellow cyan green magenta red blue black */
    static const uint16_t bars[8] = { 0xFFFF, 0xFFE0, 0x07FF, 0x07E0, 0xF81F, 0xF800, 0x001F, 0x0000 };
    uint16_t *band = (uint16_t *)(bd->fb[s_front] + bd->band_off);
    for (int r = 0; r < BAND_ROWS; r++) {
        /* landscape x of this panel row, so the bars read left to right */
        int x = bd->rotation == 90 ? BAND_ROWS - 1 - r : r;
        uint16_t c = bars[x * 8 / BAND_ROWS];
        uint16_t *row = band + (size_t)r * PANEL_W;
        bool edge_row = r < 2 || r >= BAND_ROWS - 2;
        for (int px = 0; px < PANEL_W; px++) {
            bool edge = edge_row || px < 2 || px >= PANEL_W - 2;
            row[px] = edge ? 0xF800 : c;
        }
    }
    esp_cache_msync(band, BAND_BYTES, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
    ESP_LOGI(TAG, "CPU bars in fb%d: from the left white, yellow, cyan, green, magenta, red, blue,"
             " black, inside a 2 px red frame that must touch all four edges of the video area", s_front);
}
