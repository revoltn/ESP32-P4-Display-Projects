/* blink_controller: what app_main.c offers the other modules.
 * SPDX-License-Identifier: MIT
 *
 * Task rules (technical approach 3.11):
 *   - tasks with a PSRAM stack (clip_scan, clip_upload, hub_link) never touch flash, NVS
 *     included: reads and writes go through the worker (app_run_async / app_run_sync);
 *   - LVGL callbacks never block: work goes to the worker, and other tasks take the display
 *     lock with a timeout.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_timer.h"

#include "bc_boot.h"
#include "bc_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* This firmware's NVS namespace (settings, crash counter, cursor, config cache, journal). */
#define APP_NVS_NS "blinkctl"

/* Board name sent to the hub. */
#define APP_HARDWARE "JC8012P4A1C (ESP32-P4 + C6)"

static inline bc_ms_t app_now_ms(void)
{
    return (bc_ms_t)(esp_timer_get_time() / 1000);
}

/* Run fn(arg) on the worker task (internal stack). False if the queue is full; the caller
 * still owns arg. */
bool app_run_async(void (*fn)(void *), void *arg);

/* Run fn(arg) on the worker and wait for it to finish. Runs inline when called from the
 * worker itself. For NVS access from tasks with a PSRAM stack. */
void app_run_sync(void (*fn)(void *), void *arg);

typedef struct {
    bc_reset_t reset;
    uint32_t   crash_count;
    bool       safe_mode;
    bool       coredump;            /* a core dump from an earlier crash is stored */
    bool       nvs_erased;          /* NVS had to be erased at this boot */
    int64_t    usb_ready_ms;        /* ms after reset when the USB drive was exported; -1 = not yet */
    int64_t    display_ready_ms;
    bool       display_ok;
} app_boot_info_t;

const app_boot_info_t *app_boot_info(void);
const char *app_version(void);
/* The USB drive has just been exported (records the first time after reset). */
void app_note_usb_ready(void);

/* Planned restart (hub command, esp_hosted transport failure, console). It happens when the
 * Sync Module is write-idle (bc_drive_restart_ok), or after max_wait_ms (0 = never forced). */
void app_request_restart(const char *reason, uint32_t max_wait_ms);
/* The same, but the restart is an abort, so a core dump records every task (ui_watch). */
void app_request_restart_dump(const char *reason, uint32_t max_wait_ms);
bool app_restart_pending(void);
/* Called once a second by the drive task with bc_drive_restart_ok(). */
void app_restart_poll(bool drive_ok);

#ifdef __cplusplus
}
#endif
