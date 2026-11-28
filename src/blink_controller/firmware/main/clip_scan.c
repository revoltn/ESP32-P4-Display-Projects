/* The drive state machine, the clip table and the scan. See clip_scan.h.
 * SPDX-License-Identifier: MIT */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "nvs.h"

#include "bc_fatfs_idf.h"

#include "app.h"
#include "clip_scan.h"
#include "clip_upload.h"
#include "evlog.h"
#include "sd_card.h"
#include "sd_gate.h"
#include "usb_drive.h"

static const char *TAG = "clip_scan";

#define TABLE_CLIPS      2048       /* about 230 bytes each, PSRAM */
#define TABLE_SEALED     400
#define DRIVE_TASK_STACK 8192
#define DRIVE_TASK_PRIO  4
#define DRIVE_TASK_CORE  0
#define DETACH_MIN_MS    5000       /* rule A24: stay detached at least 5 s */
#define REINIT_DRAIN_MS  500
#define USB_RETRY_MS     10000
#define NVS_KEY_CURSOR   "cursor"

static portMUX_TYPE s_drive_mux = portMUX_INITIALIZER_UNLOCKED;
static bc_drive_t s_drive;

static bc_cliptab_t s_tab;
static SemaphoreHandle_t s_tab_mtx;
static bc_clip_t *s_clips;
static bc_sealed_day_t *s_sealed;

static bc_fatvol_t *s_scanvol;      /* the scan's own FatFs volume (the reader has another) */
static bc_scan_t *s_scan;
static bc_scan_result_t *s_res;

static TaskHandle_t s_task;
static volatile bool s_scan_enabled;
static volatile bool s_backup_want;     /* the hub's system.card.archive_backup_folder, as last fetched */
static bool s_backup_applied;           /* drive task only: what the scan has been told */
static volatile bool s_usb_reconnect_req;
static bool s_usb_held_off;         /* disconnected for a re-init that failed: connect once the card is back */
static int64_t s_last_usb_try_ms = -USB_RETRY_MS;

static portMUX_TYPE s_stat_mux = portMUX_INITIALIZER_UNLOCKED;
static char s_volume[9];
static clip_scan_status_t s_st;
static bc_err_t s_last_logged_status = BC_OK;
static bool s_logged_once;

/* ---------- locks ---------- */

#define DRIVE_LOCK()   taskENTER_CRITICAL(&s_drive_mux)
#define DRIVE_UNLOCK() taskEXIT_CRITICAL(&s_drive_mux)

static void tab_lock(void *ctx)
{
    xSemaphoreTakeRecursive((SemaphoreHandle_t)ctx, portMAX_DELAY);
}

static void tab_unlock(void *ctx)
{
    xSemaphoreGiveRecursive((SemaphoreHandle_t)ctx);
}

/* ---------- blink_core's log sink -> the event journal ---------- */

static void bc_log_sink(void *ctx, int level, const char *tag, const char *fmt, va_list ap)
{
    (void)ctx;
    char line[160];
    vsnprintf(line, sizeof(line), fmt, ap);
    if (level == BC_LOG_ERROR) {
        evlog_err(EV_CLIP, "%s", line);
    } else if (level == BC_LOG_WARN) {
        evlog_warn(EV_CLIP, "%s", line);
    } else if (level == BC_LOG_INFO) {
        ESP_LOGI(tag, "%s", line);
    } else {
        ESP_LOGD(tag, "%s", line);
    }
}

/* ---------- cursor record in NVS (worker task) ---------- */

typedef struct {
    uint8_t blob[BC_CURSOR_BLOB_SIZE];
    bool erase;
} cursor_job_t;

static void cursor_save_job(void *arg)
{
    cursor_job_t *job = arg;
    nvs_handle_t h;
    if (nvs_open(APP_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        esp_err_t err = job->erase ? nvs_erase_key(h, NVS_KEY_CURSOR)
                                   : nvs_set_blob(h, NVS_KEY_CURSOR, job->blob, sizeof(job->blob));
        if (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) {
            nvs_commit(h);
        } else {
            ESP_LOGW(TAG, "cursor not saved: %s", esp_err_to_name(err));
        }
        nvs_close(h);
    }
    free(job);
}

static void cursor_save(void)
{
    cursor_job_t *job = calloc(1, sizeof(*job));
    if (job == NULL) {
        return;
    }
    bc_cursor_rec_t rec;
    if (!bc_cursor_from_table(&s_tab, &rec) || bc_cursor_encode(&rec, job->blob, sizeof(job->blob)) == 0) {
        free(job);
        return;
    }
    if (!app_run_async(cursor_save_job, job)) {
        free(job);     /* the next scan that moves the cursor tries again */
    }
}

static void cursor_load(void)
{
    nvs_handle_t h;
    if (nvs_open(APP_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    uint8_t blob[BC_CURSOR_BLOB_SIZE];
    size_t len = sizeof(blob);
    bc_cursor_rec_t rec;
    if (nvs_get_blob(h, NVS_KEY_CURSOR, blob, &len) == ESP_OK && bc_cursor_decode(blob, len, &rec)) {
        bc_cursor_apply(&s_tab, &rec);
        ESP_LOGI(TAG, "cursor: volume %08lX, every day before %06lu is complete", (unsigned long)rec.serial,
                 (unsigned long)rec.cursor_day);
    }
    nvs_close(h);
}

/* ---------- init ---------- */

static bool scan_abort_cb(void *ctx)
{
    (void)ctx;
    bool stop;
    DRIVE_LOCK();
    stop = bc_drive_scan_must_abort(&s_drive, app_now_ms());
    DRIVE_UNLOCK();
    return stop;
}

void clip_scan_init(void)
{
    bc_log_set(bc_log_sink, NULL);

    s_tab_mtx = xSemaphoreCreateRecursiveMutex();
    s_clips = heap_caps_calloc(TABLE_CLIPS, sizeof(bc_clip_t), MALLOC_CAP_SPIRAM);
    s_sealed = heap_caps_calloc(TABLE_SEALED, sizeof(bc_sealed_day_t), MALLOC_CAP_SPIRAM);
    s_scanvol = heap_caps_calloc(1, sizeof(bc_fatvol_t), MALLOC_CAP_SPIRAM);
    s_scan = heap_caps_calloc(1, sizeof(bc_scan_t), MALLOC_CAP_SPIRAM);
    s_res = heap_caps_calloc(1, sizeof(bc_scan_result_t), MALLOC_CAP_SPIRAM);
    if (s_tab_mtx == NULL || s_clips == NULL || s_sealed == NULL || s_scanvol == NULL || s_scan == NULL ||
        s_res == NULL) {
        /* Without PSRAM nothing here can work; the drive itself still does. */
        evlog_err(EV_CLIP, "no memory for the clip table: scanning off");
        return;
    }
    const bc_lock_t lock = { .lock = tab_lock, .unlock = tab_unlock, .ctx = s_tab_mtx };
    bc_cliptab_init(&s_tab, s_clips, TABLE_CLIPS, s_sealed, TABLE_SEALED, &lock);
    cursor_load();

    bc_drive_init(&s_drive, NULL, sd_gate_journal(), app_now_ms());

    if (bc_fatfs_idf_attach(s_scanvol, sd_card_blkdev()) != BC_OK) {
        evlog_err(EV_CLIP, "no FatFs drive number for the scan");
        free(s_scan);
        s_scan = NULL;
        return;
    }
    bc_scan_init(s_scan, bc_fatvol_fs(s_scanvol), &s_tab, sd_gate_journal(), NULL);
    bc_scan_set_abort(s_scan, scan_abort_cb, NULL);
    s_st.capacity = TABLE_CLIPS;
    s_st.last_scan_end_ms = -1;
}

/* ---------- card and USB ---------- */

static void try_usb_start(void)
{
    if (usb_drive_started() || !sd_card_ready()) {
        return;
    }
    int64_t now = (int64_t)app_now_ms();
    if (now - s_last_usb_try_ms < USB_RETRY_MS) {
        return;
    }
    s_last_usb_try_ms = now;
    esp_err_t err = usb_drive_start();
    if (err == ESP_OK) {
        app_note_usb_ready();
    } else {
        evlog_err(EV_USB, "USB start failed 0x%x; retry in 10 s", err);
    }
}

/* Answer BC_ACT_CARD_INIT / BC_ACT_CARD_REINIT. */
static void do_card_action(bool reinit)
{
    int64_t t_disc = -1;
    if (reinit && usb_drive_started()) {
        usb_drive_soft_disconnect();
        t_disc = (int64_t)app_now_ms();
        s_usb_held_off = true;
        /* With async I/O a write already acknowledged to the host may still be on its way to
         * the card in esp_tinyusb's task: let it finish (or fail) before the card structure
         * is re-initialised under it. */
        vTaskDelay(pdMS_TO_TICKS(REINIT_DRAIN_MS));
    }
    esp_err_t err = sd_card_handle() == NULL ? sd_card_init() : sd_card_reinit();
    bool ok = err == ESP_OK;
    DRIVE_LOCK();
    bc_drive_on_card_init(&s_drive, ok, app_now_ms());
    DRIVE_UNLOCK();
    if (!ok) {
        return;      /* the state machine asks again in 10 s; USB stays off the bus meanwhile */
    }
    if (!usb_drive_started()) {
        s_last_usb_try_ms = -USB_RETRY_MS;
        try_usb_start();
        return;
    }
    if (s_usb_held_off) {
        if (t_disc >= 0) {
            int64_t left = DETACH_MIN_MS - ((int64_t)app_now_ms() - t_disc);
            if (left > 0) {
                vTaskDelay(pdMS_TO_TICKS(left));
            }
        }
        usb_drive_soft_connect();
        s_usb_held_off = false;
    }
}

bool clip_scan_boot_drive(void)
{
    bc_drive_action_t act;
    DRIVE_LOCK();
    act = bc_drive_poll(&s_drive, app_now_ms());
    DRIVE_UNLOCK();
    if (act == BC_ACT_CARD_INIT || act == BC_ACT_CARD_REINIT) {
        do_card_action(false);
    }
    return usb_drive_started();
}

static void do_usb_reconnect(void)
{
    if (!usb_drive_started()) {
        return;
    }
    usb_drive_soft_disconnect();
    vTaskDelay(pdMS_TO_TICKS(DETACH_MIN_MS));
    usb_drive_soft_connect();
}

/* ---------- scan ---------- */

static void log_scan_result(const bc_scan_result_t *r)
{
    if (r->status == BC_ERR_ABORTED) {
        return;                                 /* routine while the Sync Module writes */
    }
    if (s_logged_once && r->status == s_last_logged_status && !r->volume_changed) {
        return;
    }
    s_logged_once = true;
    s_last_logged_status = r->status;
    switch (r->status) {
    case BC_OK:
        if (r->backup_on) {
            evlog(EV_SD, "volume %s %08lX: %lu clips (%lu in blink_backup/)", bc_fs_type_str(r->vol.vbr.fs_type),
                  (unsigned long)r->vol.vbr.serial, (unsigned long)r->clips, (unsigned long)r->backup_clips);
        } else {
            evlog(EV_SD, "volume %s %08lX: %lu clips", bc_fs_type_str(r->vol.vbr.fs_type),
                  (unsigned long)r->vol.vbr.serial, (unsigned long)r->clips);
        }
        break;
    case BC_ERR_NO_FS:
        evlog_warn(EV_SD, "no FAT/exFAT volume on the card");
        break;
    case BC_ERR_NOT_FOUND:
        evlog_warn(EV_SD, "volume has no blink/ folder");
        break;
    default:
        evlog_warn(EV_SD, "scan failed: %s", bc_err_str(r->status));
        break;
    }
}

static void maybe_scan(void)
{
    if (s_scan == NULL) {
        return;
    }
    bc_ms_t now = app_now_ms();
    bool due;
    DRIVE_LOCK();
    due = bc_drive_scan_due(&s_drive, now);
    if (due) {
        bc_drive_scan_begin(&s_drive, now);
    }
    DRIVE_UNLOCK();
    if (!due) {
        return;
    }
    bc_scan_run(s_scan, now, s_res);
    bc_ms_t end = app_now_ms();
    DRIVE_LOCK();
    bc_drive_scan_end(&s_drive, bc_scan_end_kind(s_res), s_res->recheck_in_ms, end);
    DRIVE_UNLOCK();

    if (s_res->status == BC_OK) {
        char vol[9];
        bc_volume_serial_str(s_res->vol.vbr.serial, vol);
        taskENTER_CRITICAL(&s_stat_mux);
        memcpy(s_volume, vol, sizeof(s_volume));
        taskEXIT_CRITICAL(&s_stat_mux);
        if (s_res->volume_changed || s_res->cursor_moved) {
            cursor_save();
        }
    } else if (s_res->status == BC_ERR_NO_FS || s_res->status == BC_ERR_NOT_FOUND) {
        taskENTER_CRITICAL(&s_stat_mux);
        s_volume[0] = '\0';
        taskEXIT_CRITICAL(&s_stat_mux);
    }
    log_scan_result(s_res);

    taskENTER_CRITICAL(&s_stat_mux);
    s_st.scans++;
    if (s_res->status == BC_ERR_ABORTED) {
        s_st.discarded++;
    }
    s_st.last_status = s_res->status;
    s_st.last_scan_ms = (uint32_t)(end - now);
    s_st.last_scan_end_ms = (int64_t)end;
    s_st.counts = s_res->counts;
    s_st.cursor_day = s_res->cursor_day;
    s_st.last_newly_ready = s_res->newly_ready;
    if (s_res->status == BC_OK) {
        s_st.fs = s_res->vol.vbr.fs_type;
        s_st.serial = s_res->vol.vbr.serial;
        s_st.backup_found = s_res->backup_found;
        s_st.backup_clips = s_res->backup_clips;
    } else if (s_res->status == BC_ERR_NO_FS) {
        s_st.fs = BC_FS_NONE;
    }
    taskEXIT_CRITICAL(&s_stat_mux);

    if (s_res->counts.ready > 0 || s_res->counts.queued > 0) {
        clip_upload_kick();
    }
}

/* A new archive_backup_folder from the hub takes effect here, between two scans: switched off,
 * every entry from blink_backup/ is forgotten at once (an upload in flight is then void); either
 * way a scan is asked for, so that the change shows without waiting for the 5-minute scan. */
static void apply_backup_switch(void)
{
    bool want = s_backup_want;
    if (s_scan == NULL || want == s_backup_applied) {
        return;
    }
    s_backup_applied = want;
    bc_scan_set_backup(s_scan, want);
    if (want) {
        evlog(EV_CLIP, "blink_backup/ archived from the next scan (hub switch on)");
    } else {
        unsigned dropped = bc_cliptab_drop_root(&s_tab, BC_ROOT_BACKUP);
        evlog(EV_CLIP, "blink_backup/ not archived (hub switch off); %u entries dropped", dropped);
    }
    taskENTER_CRITICAL(&s_stat_mux);
    s_st.backup_on = want;
    s_st.backup_found = false;
    s_st.backup_clips = 0;
    taskEXIT_CRITICAL(&s_stat_mux);
    clip_scan_request();
}

/* ---------- the drive task ---------- */

static void drive_task(void *arg)
{
    (void)arg;
    for (;;) {
        bc_ms_t now = app_now_ms();
        bc_drive_action_t act;
        bool restart_ok;
        DRIVE_LOCK();
        act = bc_drive_poll(&s_drive, now);
        restart_ok = bc_drive_restart_ok(&s_drive, now);
        DRIVE_UNLOCK();

        if (act == BC_ACT_CARD_INIT || act == BC_ACT_CARD_REINIT) {
            do_card_action(act == BC_ACT_CARD_REINIT);
        }
        try_usb_start();
        if (s_usb_reconnect_req) {
            s_usb_reconnect_req = false;
            do_usb_reconnect();
        }
        app_restart_poll(restart_ok);
        apply_backup_switch();
        if (s_scan_enabled) {
            maybe_scan();
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
    }
}

esp_err_t clip_scan_start_task(void)
{
    if (s_task != NULL) {
        return ESP_OK;
    }
    if (xTaskCreatePinnedToCoreWithCaps(drive_task, "clip_scan", DRIVE_TASK_STACK, NULL, DRIVE_TASK_PRIO, &s_task,
                                        DRIVE_TASK_CORE, MALLOC_CAP_SPIRAM) != pdPASS) {
        /* PSRAM stack refused: the drive must still be looked after */
        if (xTaskCreatePinnedToCore(drive_task, "clip_scan", DRIVE_TASK_STACK, NULL, DRIVE_TASK_PRIO, &s_task,
                                    DRIVE_TASK_CORE) != pdPASS) {
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}

void clip_scan_enable(void)
{
    s_scan_enabled = true;
    taskENTER_CRITICAL(&s_stat_mux);
    s_st.scanning_enabled = true;
    taskEXIT_CRITICAL(&s_stat_mux);
    if (s_task != NULL) {
        xTaskNotifyGive(s_task);
    }
}

/* ---------- events ---------- */

void clip_scan_on_usb(bc_usb_event_t ev)
{
    DRIVE_LOCK();
    bc_drive_on_usb(&s_drive, ev, app_now_ms());
    DRIVE_UNLOCK();
}

void clip_scan_on_card_io(bool ok)
{
    DRIVE_LOCK();
    bc_drive_on_card_io(&s_drive, ok, app_now_ms());
    DRIVE_UNLOCK();
}

void clip_scan_request(void)
{
    DRIVE_LOCK();
    bc_drive_request_scan(&s_drive);
    DRIVE_UNLOCK();
    if (s_task != NULL) {
        xTaskNotifyGive(s_task);
    }
}

void clip_scan_set_backup(bool on)
{
    s_backup_want = on;
    if (s_task != NULL) {
        xTaskNotifyGive(s_task);
    }
}

bool clip_scan_request_usb_reconnect(void)
{
    if (!clip_scan_restart_ok() || !usb_drive_started()) {
        return false;
    }
    s_usb_reconnect_req = true;
    if (s_task != NULL) {
        xTaskNotifyGive(s_task);
    }
    return true;
}

bool clip_scan_upload_allowed(void)
{
    bool ok;
    DRIVE_LOCK();
    ok = bc_drive_upload_allowed(&s_drive);
    DRIVE_UNLOCK();
    return ok && s_scan != NULL;
}

void clip_scan_set_uploading(bool uploading)
{
    DRIVE_LOCK();
    bc_drive_set_uploading(&s_drive, uploading);
    DRIVE_UNLOCK();
}

void clip_scan_after_outcome(bc_upload_outcome_t o)
{
    if (o == BC_UP_REJECTED || o == BC_UP_SOURCE_CHANGED) {
        clip_scan_request();
    }
}

bc_cliptab_t *clip_scan_table(void)
{
    return s_scan != NULL ? &s_tab : NULL;
}

const bc_journal_t *clip_scan_journal(void)
{
    return sd_gate_journal();
}

bool clip_scan_volume(char out[9])
{
    taskENTER_CRITICAL(&s_stat_mux);
    memcpy(out, s_volume, 9);
    taskEXIT_CRITICAL(&s_stat_mux);
    return out[0] != '\0';
}

bool clip_scan_restart_ok(void)
{
    bool ok;
    DRIVE_LOCK();
    ok = bc_drive_restart_ok(&s_drive, app_now_ms());
    DRIVE_UNLOCK();
    return ok;
}

/* ---------- status ---------- */

void clip_scan_get_status(clip_scan_status_t *out)
{
    bc_ms_t now = app_now_ms();
    taskENTER_CRITICAL(&s_stat_mux);
    *out = s_st;
    taskEXIT_CRITICAL(&s_stat_mux);
    DRIVE_LOCK();
    out->state = bc_drive_state(&s_drive, now);
    out->host = bc_drive_host_state(&s_drive, now);
    bc_ms_t idle = bc_drive_idle_ms(&s_drive, now);
    out->card_ok = s_drive.card == BC_CARD_OK;
    DRIVE_UNLOCK();
    out->idle_s = (uint32_t)(idle / 1000);
}

void clip_scan_print_status(void)
{
    clip_scan_status_t s;
    clip_scan_get_status(&s);
    char vol[9];
    clip_scan_volume(vol);
    printf("drive: %s, host %s, idle %lu s since the last host write, card %s, scanning %s\n",
           bc_drive_state_str(s.state), s.host == BC_HOST_ABSENT ? "absent" : (s.host == BC_HOST_WRITING ? "writing" : "idle"),
           (unsigned long)s.idle_s, s.card_ok ? "ok" : "NOT ok", s.scanning_enabled ? "on" : "off (safe mode or boot)");
    printf("  volume %s %s, cursor day %06lu; scans %lu (%lu discarded), last %s in %lu ms\n",
           vol[0] ? vol : "-", bc_fs_type_str(s.fs), (unsigned long)s.cursor_day, (unsigned long)s.scans,
           (unsigned long)s.discarded, bc_err_str(s.last_status), (unsigned long)s.last_scan_ms);
    printf("  clips: pending %lu, ready %lu, queued %lu, uploading %lu, done %lu, small %lu, quarantined %lu"
           " (table %lu)\n", (unsigned long)s.counts.pending, (unsigned long)s.counts.ready,
           (unsigned long)s.counts.queued, (unsigned long)s.counts.uploading, (unsigned long)s.counts.done,
           (unsigned long)s.counts.small, (unsigned long)s.counts.quarantined, (unsigned long)s.capacity);
    if (s.backup_on) {
        printf("  blink_backup/: archived (hub switch on), %s; %lu clips seen, %lu in the table, %lu done\n",
               s.backup_found ? "folder present" : "no such folder on the card", (unsigned long)s.backup_clips,
               (unsigned long)s.counts.backup, (unsigned long)s.counts.backup_done);
    } else {
        printf("  blink_backup/: not archived (hub switch system.card.archive_backup_folder off)\n");
    }
}

void clip_scan_print_table(int max)
{
    if (s_scan == NULL) {
        printf("no clip table\n");
        return;
    }
    int shown = 0;
    for (uint32_t i = 0; i < TABLE_CLIPS && (max <= 0 || shown < max); i++) {
        bc_clip_t c;
        if (!bc_cliptab_get(&s_tab, i, &c)) {
            continue;
        }
        char path[BC_PATH_MAX];
        if (bc_clip_path(&c, path, sizeof(path)) == 0) {
            strlcpy(path, c.name, sizeof(path));
        }
        printf("  %-6s %-11s %-14s %9llu  %s\n", bc_sm2_root_tag((bc_root_t)c.root),
               bc_clip_state_str((bc_clip_state_t)c.state), bc_why_str((bc_why_t)c.why), (unsigned long long)c.size,
               path);
        shown++;
    }
    printf("%d entr%s shown\n", shown, shown == 1 ? "y" : "ies");
}
