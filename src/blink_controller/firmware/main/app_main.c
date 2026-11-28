/* blink_controller display firmware, milestone M1: the clip pump and the summary screen.
 * SPDX-License-Identifier: MIT
 *
 * Board: Guition JC8012P4A1C 10.1" (ESP32-P4 rev v1.3, ESP32-C6 over SDIO). The display is the
 * Blink Sync Module 2's USB drive: it serves the microSD card to the Sync Module, reads the card
 * without ever writing, and uploads each finished clip to the hub. Design:
 * docs/technical_approach_v01.md section 3.
 *
 * Boot steps 1-4 run here (the drive first: a reset of the display is a drive unplug for the
 * Sync Module); steps 5-7 run on the worker (boot_seq.c).
 *
 * The worker, crash guard, core-dump check and failed-allocation trace are adapted from
 * src/bedside_clock/main/app_main.c (MIT, same author); the safe-mode decision is blink_core's
 * bc_boot (PC-tested). */
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_app_desc.h"
#include "esp_core_dump.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "app.h"
#include "app_fonts.h"
#include "board_display.h"
#include "boot_seq.h"
#include "clip_scan.h"
#include "clock_sync.h"
#include "console_cmds.h"
#include "console_io.h"
#include "evlog.h"
#include "ota.h"
#include "sd_gate.h"
#include "settings.h"
#include "ui.h"
#include "ui_watch.h"
#include "usb_drive.h"
#include "wifi_mgr.h"

static const char *TAG = "app_main";

#define WORKER_STACK  8192        /* resource plan 3.11: internal, priority 5 */
#define WORKER_PRIO   5
#define WORKER_QUEUE  24
#define NVS_KEY_CRASH "crash_count"

static app_boot_info_t s_boot = { .usb_ready_ms = -1, .display_ready_ms = -1 };

/* ---------- worker: blocking jobs and every flash write ---------- */

typedef struct {
    void (*fn)(void *);
    void *arg;
} job_t;

static QueueHandle_t s_jobs;
static TaskHandle_t s_worker;

bool app_run_async(void (*fn)(void *), void *arg)
{
    job_t job = { .fn = fn, .arg = arg };
    if (s_jobs == NULL || xQueueSend(s_jobs, &job, 0) != pdTRUE) {
        return false;
    }
    return true;
}

typedef struct {
    void (*fn)(void *);
    void *arg;
    SemaphoreHandle_t done;
} sync_job_t;

static void sync_trampoline(void *a)
{
    sync_job_t *j = a;
    j->fn(j->arg);
    xSemaphoreGive(j->done);
}

void app_run_sync(void (*fn)(void *), void *arg)
{
    if (s_worker == NULL || xTaskGetCurrentTaskHandle() == s_worker) {
        fn(arg);
        return;
    }
    sync_job_t j = { .fn = fn, .arg = arg, .done = xSemaphoreCreateBinary() };
    if (j.done == NULL) {
        return;
    }
    while (!app_run_async(sync_trampoline, &j)) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    xSemaphoreTake(j.done, portMAX_DELAY);
    vSemaphoreDelete(j.done);
}

static void worker_task(void *arg)
{
    (void)arg;
    job_t job;
    for (;;) {
        if (xQueueReceive(s_jobs, &job, portMAX_DELAY) == pdTRUE && job.fn != NULL) {
            job.fn(job.arg);
        }
    }
}

/* ---------- boot facts ---------- */

const app_boot_info_t *app_boot_info(void)
{
    return &s_boot;
}

const char *app_version(void)
{
    return esp_app_get_description()->version;
}

void app_note_usb_ready(void)
{
    if (s_boot.usb_ready_ms < 0) {
        s_boot.usb_ready_ms = (int64_t)(esp_timer_get_time() / 1000);
    }
}

static bc_reset_t map_reset(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON:    return BC_RST_POWERON;
    case ESP_RST_EXT:        return BC_RST_EXT;
    case ESP_RST_SW:         return BC_RST_SW;
    case ESP_RST_PANIC:      return BC_RST_PANIC;
    case ESP_RST_INT_WDT:    return BC_RST_INT_WDT;
    case ESP_RST_TASK_WDT:   return BC_RST_TASK_WDT;
    case ESP_RST_WDT:        return BC_RST_WDT;
    case ESP_RST_DEEPSLEEP:  return BC_RST_DEEPSLEEP;
    case ESP_RST_BROWNOUT:   return BC_RST_BROWNOUT;
    case ESP_RST_SDIO:       return BC_RST_SDIO;
    case ESP_RST_USB:        return BC_RST_USB;
    case ESP_RST_JTAG:       return BC_RST_JTAG;
    case ESP_RST_EFUSE:      return BC_RST_EFUSE;
    case ESP_RST_PWR_GLITCH: return BC_RST_PWR_GLITCH;
    case ESP_RST_CPU_LOCKUP: return BC_RST_CPU_LOCKUP;
    default:                 return BC_RST_UNKNOWN;
    }
}

/* ---------- crash counter (bedside_clock's crash-loop breaker, rule in bc_boot) ---------- */

static uint32_t crash_guard_check(bc_reset_t reset)
{
    uint32_t prev = 0;
    nvs_handle_t h;
    if (nvs_open(APP_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return 0;
    }
    nvs_get_u32(h, NVS_KEY_CRASH, &prev);
    uint32_t count = bc_boot_next_crash_count(prev, reset);
    if (count != prev) {
        nvs_set_u32(h, NVS_KEY_CRASH, count);
        nvs_commit(h);
    }
    nvs_close(h);
    return count;
}

static esp_timer_handle_t s_stable_timer;

static void crash_clear_job(void *arg)
{
    (void)arg;
    nvs_handle_t h;
    bool ok = false;
    if (nvs_open(APP_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        ok = nvs_set_u32(h, NVS_KEY_CRASH, 0) == ESP_OK && nvs_commit(h) == ESP_OK;
        nvs_close(h);
    }
    if (ok && s_stable_timer != NULL) {
        esp_timer_stop(s_stable_timer);
        ESP_LOGI(TAG, "stable for %u s: crash counter cleared", (unsigned)(BC_BOOT_STABLE_MS / 1000));
    }
}

static void crash_stable_cb(void *arg)
{
    (void)arg;
    if (bc_boot_should_clear(s_boot.crash_count, (bc_ms_t)(esp_timer_get_time() / 1000))) {
        app_run_async(crash_clear_job, NULL);   /* the periodic timer retries if the queue is full */
    }
}

/* ---------- allocation-failure trace (bedside_clock) ---------- */

static void failed_alloc_cb(size_t size, uint32_t caps, const char *fn)
{
    static int64_t s_last_us;
    int64_t now = esp_timer_get_time();
    if (s_last_us != 0 && now - s_last_us < 5 * 1000000) {
        return;
    }
    s_last_us = now;
    esp_rom_printf("E app_main: alloc FAILED %u B caps=0x%x in %s (internal free %u, largest %u)\n", (unsigned)size,
                   (unsigned)caps, fn != NULL ? fn : "?", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                   (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
}

/* ---------- planned restarts ---------- */

static portMUX_TYPE s_rb_mux = portMUX_INITIALIZER_UNLOCKED;
static bc_reboot_t s_rb;
static bool s_rb_dump;
static bool s_rb_posted;

static void restart_job(void *arg)
{
    (void)arg;
    evlog_warn(EV_BOOT, "restarting: %s", s_rb.reason);
    vTaskDelay(pdMS_TO_TICKS(700));      /* let the last messages out */
    if (s_rb_dump) {
        esp_system_abort(s_rb.reason);   /* core dump of every task */
    }
    esp_restart();
}

static void request(const char *reason, uint32_t max_wait_ms, bool dump)
{
    taskENTER_CRITICAL(&s_rb_mux);
    bool first = !s_rb.pending;
    bc_reboot_request(&s_rb, reason, max_wait_ms, (bc_ms_t)(esp_timer_get_time() / 1000));
    if (dump) {
        s_rb_dump = true;
    }
    taskEXIT_CRITICAL(&s_rb_mux);
    if (first) {
        evlog(EV_BOOT, "restart requested: %.30s", reason);
    }
}

void app_request_restart(const char *reason, uint32_t max_wait_ms)
{
    request(reason, max_wait_ms, false);
}

void app_request_restart_dump(const char *reason, uint32_t max_wait_ms)
{
    request(reason, max_wait_ms, true);
}

bool app_restart_pending(void)
{
    return s_rb.pending;
}

void app_restart_poll(bool drive_ok)
{
    bool due;
    taskENTER_CRITICAL(&s_rb_mux);
    due = !s_rb_posted && bc_reboot_due(&s_rb, drive_ok, (bc_ms_t)(esp_timer_get_time() / 1000));
    if (due) {
        s_rb_posted = true;
    }
    taskEXIT_CRITICAL(&s_rb_mux);
    if (due && !app_run_async(restart_job, NULL)) {
        restart_job(NULL);
    }
}

/* ---------- boot ---------- */

void app_main(void)
{
    /* --- step 1: NVS, crash counter, event journal --- */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
        s_boot.nvs_erased = true;
    }
    ESP_ERROR_CHECK(err);

    s_boot.reset = map_reset(esp_reset_reason());
    s_boot.crash_count = crash_guard_check(s_boot.reset);
    s_boot.safe_mode = bc_boot_safe_mode(s_boot.crash_count);
    s_boot.coredump = esp_core_dump_image_check() == ESP_OK;
    evlog_init(bc_reset_name(s_boot.reset), s_boot.crash_count, s_boot.coredump);
    if (s_boot.nvs_erased) {
        evlog_warn(EV_BOOT, "NVS was erased (no free pages / new version)");
    }
    heap_caps_register_failed_alloc_callback(failed_alloc_cb);
    settings_init();

    s_jobs = xQueueCreate(WORKER_QUEUE, sizeof(job_t));
    if (s_jobs == NULL ||
        xTaskCreatePinnedToCore(worker_task, "worker", WORKER_STACK, NULL, WORKER_PRIO, &s_worker, tskNO_AFFINITY) !=
            pdPASS) {
        ESP_LOGE(TAG, "no worker task: NVS writes from other tasks are lost");
    }
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    clock_sync_early_init(NULL);
    ota_boot_check();

    /* --- steps 2 and 3: SD card and USB drive, before anything else can fail --- */
    sd_gate_init();
    usb_drive_init();
    usb_drive_boot_selfcheck();          /* prints PASS lines; any FAIL stops here */
    clip_scan_init();
    if (clip_scan_boot_drive()) {
        ESP_LOGI(TAG, "USB drive exported %lld ms after reset", (long long)s_boot.usb_ready_ms);
    } else {
        ESP_LOGW(TAG, "no card yet: the drive task retries every 10 s and exports the drive then");
    }
    if (clip_scan_start_task() != ESP_OK) {
        ESP_LOGE(TAG, "drive task not started");
    }
    wifi_mgr_boot();                     /* event registration only; the C6 is not touched yet */

    const esp_timer_create_args_t stable_args = { .callback = crash_stable_cb, .name = "crash_stable" };
    if (s_boot.crash_count > 0 && esp_timer_create(&stable_args, &s_stable_timer) == ESP_OK) {
        esp_timer_start_periodic(s_stable_timer, 10 * 1000000ULL);
    }
    if (s_boot.safe_mode) {
        evlog_err(EV_BOOT, "SAFE MODE after %lu crashes", (unsigned long)s_boot.crash_count);
    }

    /* --- step 4: display, LVGL, status screen --- */
    if (board_display_start() == ESP_OK) {
        s_boot.display_ok = true;
        app_fonts_init();
        ui_init(s_boot.safe_mode);
        if (board_display_lock(0)) {
            ui_watch_start();
            board_display_unlock();
        }
        s_boot.display_ready_ms = (int64_t)(esp_timer_get_time() / 1000);
    }

    /* Console on both serial ports (provisioning, diagnostics), in every mode. */
    if (console_io_init() == ESP_OK) {
        console_cmds_register();
        console_io_start();
    }

    /* --- steps 5-7 on the worker --- */
    boot_seq_start(s_boot.safe_mode);
    ESP_LOGI(TAG, "boot steps 1-4 done at %lld ms", (long long)(esp_timer_get_time() / 1000));
}
