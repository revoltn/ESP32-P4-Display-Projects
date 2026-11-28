/* Console diagnostics. See diag.h.
 * Provenance: copied from spikes/s1_usb_sd/main/diag.c (MIT, same author), heap and task parts. */
#include <stdio.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "sdkconfig.h"

#include "diag.h"

void diag_print_heap(void)
{
    printf("heap (bytes)        free     minimum-ever   largest block\n");
    printf("  internal      %9u   %9u      %9u\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    printf("  internal DMA  %9u   %9u      %9u\n",
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
    printf("  PSRAM         %9u   %9u      %9u\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
}

void diag_print_tasks(void)
{
#if CONFIG_FREERTOS_USE_TRACE_FACILITY
    UBaseType_t n = uxTaskGetNumberOfTasks() + 4;
    TaskStatus_t *st = malloc(n * sizeof(TaskStatus_t));
    if (st == NULL) {
        printf("out of memory\n");
        return;
    }
    configRUN_TIME_COUNTER_TYPE total = 0;
    n = uxTaskGetSystemState(st, n, &total);
    printf("%-17s state prio core  stack-free  cpu%%-since-boot\n", "task");
    for (UBaseType_t i = 0; i < n; i++) {
        static const char state_ch[] = { 'X', 'R', 'B', 'S', 'D', '?' };
        const unsigned state = st[i].eCurrentState <= eDeleted ? (unsigned)st[i].eCurrentState : 5;
        unsigned pct10 = 0;
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
        if (total > 0) {
            pct10 = (unsigned)((uint64_t)st[i].ulRunTimeCounter * 1000ULL / (uint64_t)total);
        }
#endif
#if CONFIG_FREERTOS_VTASKLIST_INCLUDE_COREID
        const int core = (st[i].xCoreID == tskNO_AFFINITY) ? -1 : (int)st[i].xCoreID;
#else
        const int core = -1;
#endif
        printf("%-17s   %c   %3u  %3d   %9u   %3u.%u\n", st[i].pcTaskName, state_ch[state],
               (unsigned)st[i].uxCurrentPriority, core, (unsigned)st[i].usStackHighWaterMark, pct10 / 10, pct10 % 10);
    }
    free(st);
#else
    printf("task statistics need CONFIG_FREERTOS_USE_TRACE_FACILITY\n");
#endif
}
