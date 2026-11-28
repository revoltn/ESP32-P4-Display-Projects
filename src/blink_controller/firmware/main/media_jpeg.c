/* The shared hardware JPEG decoder. See media_jpeg.h.
 * SPDX-License-Identifier: MIT
 *
 * Driver facts used here are from spike S4's reading of ESP-IDF v5.5.5 (video_sink.c): the
 * output buffer's address and size must be multiples of the PSRAM cache line; RGB565 output
 * goes through the 2D-DMA colour conversion on RX channel 0; "BGR" element order is
 * little-endian RGB565; on a timeout the engine is re-created only after two timeout periods so
 * a late decode finishes into memory that still exists. */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/jpeg_decode.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"

#include "board_display.h"
#include "evlog.h"
#include "media_jpeg.h"

static const char *TAG = "media_jpeg";

#define LOCK_WAIT_MS  300
#define FLUSH_WAIT_MS 100

static const jpeg_decode_cfg_t s_cfg = {
    .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
    .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,   /* little-endian RGB565, as the vendor demo */
    .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,       /* JFIF */
};

static jpeg_decoder_handle_t s_dec;
static SemaphoreHandle_t s_mtx;
static media_jpeg_stats_t s_st;

static esp_err_t engine_create(void)
{
    const jpeg_decode_engine_cfg_t cfg = {
        .intr_priority = 0,
        .timeout_ms = CONFIG_BLINK_JPEG_TIMEOUT_MS,
    };
    esp_err_t err = jpeg_new_decoder_engine(&cfg, &s_dec);
    if (err != ESP_OK) {
        s_dec = NULL;
        ESP_LOGE(TAG, "jpeg_new_decoder_engine: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t media_jpeg_init(void)
{
    if (s_mtx == NULL) {
        s_mtx = xSemaphoreCreateMutex();
        if (s_mtx == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    return s_dec != NULL ? ESP_OK : engine_create();
}

void *media_jpeg_alloc(size_t size, bool output, size_t *got)
{
    const jpeg_decode_memory_alloc_cfg_t mem = {
        .buffer_direction = output ? JPEG_DEC_ALLOC_OUTPUT_BUFFER : JPEG_DEC_ALLOC_INPUT_BUFFER,
    };
    size_t n = 0;
    void *p = jpeg_alloc_decoder_mem(size, &mem, &n);
    if (got != NULL) {
        *got = p != NULL ? n : 0;
    }
    return p;
}

static uint32_t round_up(uint32_t v, uint32_t m)
{
    return (v + m - 1) / m * m;
}

/* After ESP_ERR_TIMEOUT, with s_mtx held (the hazard note in media_jpeg.h / spike S4 section 10):
 * a late decode must finish into memory that still exists before the engine goes. */
static void engine_recover(void)
{
    s_st.timeouts++;
    evlog_warn(EV_UI, "JPEG decoder timeout #%lu", (unsigned long)s_st.timeouts);
    vTaskDelay(pdMS_TO_TICKS(2 * CONFIG_BLINK_JPEG_TIMEOUT_MS));
    if (s_dec != NULL) {
        jpeg_del_decoder_engine(s_dec);
        s_dec = NULL;
    }
    if (engine_create() == ESP_OK) {
        s_st.recreates++;
    }
}

static void note_time(uint32_t ms)
{
    s_st.last_ms = ms;
    if (ms > s_st.max_ms) {
        s_st.max_ms = ms;
    }
}

#define ARB_WAIT_MS 100

esp_err_t media_jpeg_decode_into(const uint8_t *jpg, size_t len, uint8_t *out, size_t out_size, uint32_t *dec_us)
{
    if (dec_us != NULL) {
        *dec_us = 0;
    }
    if (jpg == NULL || out == NULL || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (media_jpeg_init() != ESP_OK) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (s_dec == NULL && engine_create() != ESP_OK) {
        xSemaphoreGive(s_mtx);
        return ESP_ERR_INVALID_STATE;
    }
    bool arb = board_display_arbiter_take(ARB_WAIT_MS);
    if (!arb && board_display_arbiter_on()) {
        s_st.arb_waits_failed++;
    }
    const int64_t t0 = esp_timer_get_time();
    uint32_t out_len = 0;
    esp_err_t err = jpeg_decoder_process(s_dec, &s_cfg, jpg, (uint32_t)len, out, (uint32_t)out_size, &out_len);
    const int64_t us = esp_timer_get_time() - t0;
    if (arb) {
        board_display_arbiter_give();    /* before any recovery wait: LVGL must not wait for it */
    }
    if (dec_us != NULL) {
        *dec_us = (uint32_t)us;
    }
    note_time((uint32_t)(us / 1000));
    if (err == ESP_ERR_TIMEOUT) {
        engine_recover();
    } else if (err != ESP_OK) {
        s_st.errors++;
    } else if (out_len != out_size) {
        s_st.errors++;                   /* cannot happen for a frame that passed the size check */
        err = ESP_ERR_INVALID_SIZE;
    } else {
        s_st.decodes++;
    }
    xSemaphoreGive(s_mtx);
    return err;
}

esp_err_t media_jpeg_decode(const uint8_t *jpg, size_t len, uint8_t *out, size_t out_cap, uint32_t *w,
                            uint32_t *h, uint32_t *stride_px)
{
    jpeg_decode_picture_info_t info;
    if (jpg == NULL || len < 4 || jpeg_decoder_get_info(jpg, (uint32_t)len, &info) != ESP_OK || info.width == 0 ||
        info.height == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    uint32_t mcu_w = 8, mcu_h = 8;
    if (info.sample_method == JPEG_DOWN_SAMPLING_YUV420) {
        mcu_w = 16;
        mcu_h = 16;
    } else if (info.sample_method == JPEG_DOWN_SAMPLING_YUV422) {
        mcu_w = 16;
    }
    size_t need = (size_t)round_up(info.width, mcu_w) * round_up(info.height, mcu_h) * 2u;
    if (need > out_cap) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (media_jpeg_init() != ESP_OK) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    /* See media_jpeg.h: the decoder runs alone on the 2D-DMA engine. */
    if (!board_display_lock(LOCK_WAIT_MS)) {
        s_st.lock_timeouts++;
        xSemaphoreGive(s_mtx);
        return ESP_ERR_TIMEOUT;
    }
    if (!board_display_wait_flush_idle(FLUSH_WAIT_MS)) {
        s_st.flush_waits_timed_out++;
    }
    const int64_t t0 = esp_timer_get_time();
    uint32_t out_size = 0;
    esp_err_t err = jpeg_decoder_process(s_dec, &s_cfg, jpg, (uint32_t)len, out, (uint32_t)out_cap, &out_size);
    const uint32_t ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    board_display_unlock();

    note_time(ms);
    if (err == ESP_ERR_TIMEOUT) {
        engine_recover();
    } else if (err != ESP_OK) {
        s_st.errors++;
    } else {
        s_st.decodes++;
    }
    xSemaphoreGive(s_mtx);
    if (err == ESP_OK) {
        *w = info.width;
        *h = info.height;
        *stride_px = round_up(info.width, mcu_w);
    }
    return err;
}

void media_jpeg_get_stats(media_jpeg_stats_t *out)
{
    *out = s_st;
}
