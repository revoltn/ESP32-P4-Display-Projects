/* Diagnostics: boot journal, heap, tasks. See diag.h. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "sdkconfig.h"

#include "common.h"
#include "diag.h"
#include "evt.h"

#define BJ_MAGIC 0x53314A4Cu

typedef struct {
    uint32_t magic;
    uint32_t boots;               /* since power-on */
    uint32_t unexpected_restarts; /* since power-on */
    uint32_t uptime_s;            /* of the run in progress, refreshed every second */
    uint32_t ordered;             /* the "reboot" command asked for the restart */
    char restart_task[16];        /* task that called esp_restart(), if any */
} boot_journal_t;

/* .noinit: internal RAM the start-up code does not clear. It survives esp_restart(), a
 * panic and a watchdog reset, but not a power cycle (the magic then mismatches). */
static __NOINIT_ATTR boot_journal_t s_bj;

static boot_journal_t s_prev;
static bool s_prev_valid;
static bool s_prev_unexpected;
static esp_reset_reason_t s_reason;

static const char *reset_reason_str(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON:   return "power-on or reset button/flashing tool";
    case ESP_RST_EXT:       return "external pin";
    case ESP_RST_SW:        return "software restart (esp_restart)";
    case ESP_RST_PANIC:     return "PANIC (exception or abort)";
    case ESP_RST_INT_WDT:   return "INTERRUPT WATCHDOG";
    case ESP_RST_TASK_WDT:  return "TASK WATCHDOG";
    case ESP_RST_WDT:       return "other watchdog";
    case ESP_RST_DEEPSLEEP: return "deep-sleep wake";
    case ESP_RST_BROWNOUT:  return "BROWNOUT (supply dipped)";
    case ESP_RST_SDIO:      return "SDIO";
    case ESP_RST_USB:       return "USB peripheral (USB-Serial/JTAG RTS line: a flashing tool or monitor)";
    case ESP_RST_JTAG:      return "JTAG";
    case ESP_RST_EFUSE:     return "eFuse error";
    case ESP_RST_PWR_GLITCH: return "POWER GLITCH";
    case ESP_RST_CPU_LOCKUP: return "CPU LOCKUP (double exception)";
    default:                return "not identified by IDF";
    }
}

/* Runs inside esp_restart(), in the task that called it. */
static void shutdown_hook(void)
{
    strlcpy(s_bj.restart_task, pcTaskGetName(NULL), sizeof(s_bj.restart_task));
}

static void uptime_tick(void *arg)
{
    (void)arg;
    s_bj.uptime_s = (uint32_t)(esp_timer_get_time() / 1000000);
}

void diag_boot(void)
{
    s_reason = esp_reset_reason();
    s_prev_valid = (s_bj.magic == BJ_MAGIC);
    if (s_prev_valid) {
        s_prev = s_bj;
        s_prev.restart_task[sizeof(s_prev.restart_task) - 1] = '\0';
    } else {
        memset(&s_bj, 0, sizeof(s_bj));
        s_bj.magic = BJ_MAGIC;
    }

    const bool crashed = diag_last_boot_crashed();
    s_prev_unexpected = s_prev_valid && (crashed || s_reason == ESP_RST_BROWNOUT ||
                                         (s_reason == ESP_RST_SW && !s_prev.ordered));
    if (s_prev_unexpected) {
        s_bj.unexpected_restarts++;
    }
    s_bj.boots++;
    s_bj.uptime_s = 0;
    s_bj.ordered = 0;
    s_bj.restart_task[0] = '\0';

    esp_register_shutdown_handler(shutdown_hook);
    const esp_timer_create_args_t targs = { .callback = uptime_tick, .name = "bj_uptime" };
    esp_timer_handle_t t = NULL;
    if (esp_timer_create(&targs, &t) == ESP_OK) {
        esp_timer_start_periodic(t, 1000000);
    }
}

bool diag_last_boot_crashed(void)
{
    return s_reason == ESP_RST_PANIC || s_reason == ESP_RST_INT_WDT || s_reason == ESP_RST_TASK_WDT ||
           s_reason == ESP_RST_WDT;
}

uint32_t diag_unexpected_restarts(void)
{
    return s_bj.unexpected_restarts;
}

void diag_reboot(void)
{
    s_bj.ordered = 1;
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(100));
    esp_restart();
}

void diag_print_boot(void)
{
    printf("boot %lu since power-on; reset reason: %s (%d)\n", (unsigned long)s_bj.boots, reset_reason_str(s_reason),
           (int)s_reason);
    if (s_prev_valid) {
        printf("  previous run lasted %lu s", (unsigned long)s_prev.uptime_s);
        if (s_prev.restart_task[0] != '\0') {
            printf("; esp_restart() was called from task \"%s\"%s\n", s_prev.restart_task,
                   s_prev.ordered ? " (the \"reboot\" command)" : "");
        } else {
            printf("; no esp_restart() call was recorded\n");
        }
        if (s_prev_unexpected) {
            printf("  *** UNEXPECTED RESTART. If the task above is an esp_hosted one (sdio_read, sdio_write,\n"
                   "  *** sdio_process_rx, rpc_...), the Wi-Fi coprocessor link failed and the library\n"
                   "  *** restarted the chip: that is an \"esp_hosted error\" for the S1 report.\n");
        }
    } else {
        printf("  no journal from a previous run (first boot after power-on)\n");
    }
    printf("  unexpected restarts since power-on: %lu\n", (unsigned long)s_bj.unexpected_restarts);
}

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
        static const char state_ch[] = { 'X', 'R', 'B', 'S', 'D', '?' }; /* running ready blocked suspended deleted */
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
               (unsigned)st[i].uxCurrentPriority, core, (unsigned)st[i].usStackHighWaterMark, pct10 / 10,
               pct10 % 10);
    }
    printf("(core -1 = not pinned; stack-free is the smallest free stack the task ever had, in bytes;\n"
           " cpu%% is the share of all CPU time, so the two idle tasks together approach 100)\n");
    free(st);
#else
    printf("task statistics need CONFIG_FREERTOS_USE_TRACE_FACILITY\n");
#endif
}
