/* Event journal, see evt.h. A fixed ring in PSRAM; one spinlock around the slot copy. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#include "common.h"
#include "evt.h"

#define EVT_RING_LEN 2048u /* power of two */

static const char *TAG = "evt";

static evt_rec_t *s_ring;
static uint32_t s_seq;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

void evt_init(void)
{
    if (s_ring != NULL) {
        return;
    }
    s_ring = heap_caps_calloc(EVT_RING_LEN, sizeof(evt_rec_t), MALLOC_CAP_SPIRAM);
    if (s_ring == NULL) {
        ESP_LOGE(TAG, "no PSRAM for the event ring: the journal is off");
    }
}

void evt_log(const char *kind, const char *fmt, ...)
{
    if (s_ring == NULL) {
        return;
    }
    evt_rec_t rec = { .t_us = s1_now_us() };
    strlcpy(rec.kind, kind, sizeof(rec.kind));
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(rec.text, sizeof(rec.text), fmt, ap);
    va_end(ap);
    /* the analyser splits on commas and newlines */
    for (char *p = rec.text; *p != '\0'; p++) {
        if (*p == ',' || *p == '\n' || *p == '\r') {
            *p = ' ';
        }
    }

    taskENTER_CRITICAL(&s_mux);
    rec.seq = s_seq;
    s_ring[s_seq & (EVT_RING_LEN - 1)] = rec;
    s_seq++;
    taskEXIT_CRITICAL(&s_mux);
}

uint32_t evt_next_seq(void)
{
    return s_seq;
}

bool evt_get(uint32_t seq, evt_rec_t *out)
{
    if (s_ring == NULL) {
        return false;
    }
    bool ok = false;
    taskENTER_CRITICAL(&s_mux);
    if (seq < s_seq && s_seq - seq <= EVT_RING_LEN) {
        *out = s_ring[seq & (EVT_RING_LEN - 1)];
        ok = (out->seq == seq);
    }
    taskEXIT_CRITICAL(&s_mux);
    return ok;
}

void evt_print(const evt_rec_t *rec)
{
    printf("E,%lu,%lld.%03d,%s,%s\n", (unsigned long)rec->seq, S1_MS(rec->t_us),
           S1_FRAC(rec->t_us), rec->kind, rec->text);
}

void evt_dump(int last_n)
{
    uint32_t end = s_seq;
    uint32_t have = end < EVT_RING_LEN ? end : EVT_RING_LEN;
    uint32_t n = (last_n > 0 && (uint32_t)last_n < have) ? (uint32_t)last_n : have;
    printf("# events %lu..%lu of %lu (E,seq,ms,kind,text)\n", (unsigned long)(end - n),
           (unsigned long)end, (unsigned long)end);
    for (uint32_t s = end - n; s != end; s++) {
        evt_rec_t rec;
        if (evt_get(s, &rec)) {
            evt_print(&rec);
        }
    }
}
