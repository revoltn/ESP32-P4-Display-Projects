/* The drive state machine, the clip table and the scan (technical approach 3.6).
 * SPDX-License-Identifier: MIT
 *
 * clip_scan owns blink_core's bc_drive_t, bc_cliptab_t and bc_scan_t, and runs the drive task
 * (core 0, priority 4, PSRAM stack), which
 *   - answers the state machine's card actions: first init, retries every 10 s, and
 *     re-initialisation behind a USB soft disconnect when a host is attached;
 *   - starts the USB drive once a card is there;
 *   - from boot step 7 on, scans when bc_drive_scan_due() says so, and wakes the uploader;
 *   - performs hub commands that touch the drive (usb_reconnect) and planned restarts.
 * The loop is test_host/tests/test_e2e.c's dev_tick() with real hardware behind it.
 *
 * Every bc_drive_* call is made under one spinlock (they are all short); the clip table has
 * its own recursive mutex (bc_cliptab_t.lock), shared with clip_upload.c. */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#include "blink_core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Allocations, the stored cursor (NVS), the log sink. app_main, internal stack. */
void clip_scan_init(void);

/* Boot steps 2-3: the first card init through the state machine and, if a card answered,
 * the USB drive. Returns true when the drive is exported. app_main. */
bool clip_scan_boot_drive(void);

/* The drive task. Runs in safe mode too (card retries, USB). */
esp_err_t clip_scan_start_task(void);

/* Boot step 7: scanning on. */
void clip_scan_enable(void);

/* Events (any task). */
void clip_scan_on_usb(bc_usb_event_t ev);
void clip_scan_on_card_io(bool ok);
void clip_scan_request(void);
/* The hub's system.card.archive_backup_folder (from each configuration applied, cached or
 * fetched): walk and upload blink_backup/ too. Takes effect in the drive task before its next
 * scan, without a restart; switched off, entries from blink_backup/ are dropped at once. */
void clip_scan_set_backup(bool on);
/* Hub command usb_reconnect: soft disconnect, at least 5 s detached, connect. False when the
 * Sync Module is writing (the hub is told to try later). */
bool clip_scan_request_usb_reconnect(void);

/* For the uploader. */
bool clip_scan_upload_allowed(void);
void clip_scan_set_uploading(bool uploading);
/* After an upload outcome: REJECTED / SOURCE_CHANGED ask for a scan (two fresh sightings). */
void clip_scan_after_outcome(bc_upload_outcome_t o);
bc_cliptab_t *clip_scan_table(void);
const bc_journal_t *clip_scan_journal(void);
/* "%08X" of the volume serial once a scan has read the volume; false before that or when the
 * card holds no usable volume. */
bool clip_scan_volume(char out[9]);
bool clip_scan_restart_ok(void);

typedef struct {
    bc_drive_state_t state;
    bc_host_state_t  host;
    uint32_t         idle_s;            /* since the Sync Module's last write */
    bool             card_ok;
    bool             scanning_enabled;
    bc_fs_type_t     fs;
    uint32_t         serial;
    uint32_t         cursor_day;        /* of blink/; blink_backup/ has none */
    bool             backup_on;         /* blink_backup/ archived (hub switch) */
    bool             backup_found;      /* ... and the last scan found the folder */
    uint32_t         backup_clips;      /* clips the last scan saw there */
    bc_clip_counts_t counts;            /* counts.backup / backup_done: table entries from blink_backup/ */
    uint32_t         capacity;
    uint32_t         scans, discarded;
    bc_err_t         last_status;
    uint32_t         last_scan_ms;      /* duration of the last scan */
    int64_t          last_scan_end_ms;  /* uptime ms; -1 = none */
    uint32_t         last_newly_ready;
} clip_scan_status_t;

void clip_scan_get_status(clip_scan_status_t *out);
void clip_scan_print_status(void);
void clip_scan_print_table(int max);

#ifdef __cplusplus
}
#endif
