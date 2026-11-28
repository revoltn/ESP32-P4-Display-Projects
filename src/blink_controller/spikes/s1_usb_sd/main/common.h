/* s1_usb_sd: shared definitions. */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_timer.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The spike's own NVS namespace. bedside_clock's settings live in the same NVS partition
 * under other namespaces and are never touched. */
#define S1_NVS_NAMESPACE "s1spike"

static inline int64_t s1_now_us(void)
{
    return esp_timer_get_time();
}

/* Split a microsecond time into whole milliseconds and the remaining microseconds, for
 * printing as "%lld.%03d". */
#define S1_MS(us)   ((long long)((us) / 1000))
#define S1_FRAC(us) ((int)((us) % 1000))

#ifdef __cplusplus
}
#endif
