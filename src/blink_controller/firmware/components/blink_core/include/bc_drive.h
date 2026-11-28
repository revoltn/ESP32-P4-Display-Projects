/*
 * blink_core: drive state machine.
 * SPDX-License-Identifier: MIT
 *
 * Tracks the card, the USB host (the Sync Module 2) and the device's own work,
 * and answers the timing questions of design section 3.6: may a scan start,
 * must a running scan be thrown away, is it safe to restart, is the card due
 * for another init attempt.
 *
 * The object is passive. The application feeds it events (bc_drive_on_*) and
 * the current time, asks bc_drive_poll() what to do next, and reports back.
 * It never touches hardware. Callers serialise access to it themselves (one
 * mutex around every bc_drive_* call is enough).
 */
#ifndef BC_DRIVE_H
#define BC_DRIVE_H

#include "bc_journal.h"
#include "bc_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The state shown to the user and the hub (FR-USB-08). Several facts can be
 * true at once (uploading while the host writes, for instance); this is the
 * most significant one, in the order of bc_drive_state()'s documentation. */
typedef enum {
    BC_DRV_SD_INIT = 0,      /* card not initialised yet */
    BC_DRV_SD_ERROR,         /* card failed; init is retried */
    BC_DRV_WAIT_HOST,        /* no host attached, or suspended for a while */
    BC_DRV_HOST_IDLE,        /* host attached and quiet */
    BC_DRV_HOST_WRITING,     /* host wrote recently */
    BC_DRV_SCANNING,
    BC_DRV_UPLOADING,
    BC_DRV_CLEANUP,          /* only with BC_CARD_WRITE=1 */
    BC_DRV_FS_UNSUPPORTED    /* no FAT/exFAT volume or no blink/ folder: waiting for a format */
} bc_drive_state_t;

typedef enum { BC_HOST_ABSENT = 0, BC_HOST_IDLE, BC_HOST_WRITING } bc_host_state_t;
typedef enum { BC_CARD_INIT = 0, BC_CARD_OK, BC_CARD_ERROR } bc_card_state_t;
typedef enum { BC_FSS_UNKNOWN = 0, BC_FSS_OK, BC_FSS_UNSUPPORTED } bc_fs_status_t;

typedef enum {
    BC_USB_ATTACHED = 0,     /* configured by a host (tud_mount_cb) */
    BC_USB_DETACHED,         /* tud_umount_cb, or our own soft disconnect */
    BC_USB_SUSPENDED,        /* tud_suspend_cb */
    BC_USB_RESUMED           /* tud_resume_cb */
} bc_usb_event_t;

/* How a scan ended, as far as the state machine cares. */
typedef enum {
    BC_SCAN_END_OK = 0,      /* completed; the volume is an SM2 volume */
    BC_SCAN_END_UNSUPPORTED, /* completed; no usable filesystem or no blink/ folder */
    BC_SCAN_END_DISCARDED,   /* the host wrote while it ran */
    BC_SCAN_END_FAILED       /* I/O error or inconsistent read; try again later */
} bc_scan_end_t;

/* What the application should do now. */
typedef enum {
    BC_ACT_NONE = 0,
    BC_ACT_CARD_INIT,        /* initialise the card, then call bc_drive_on_card_init() */
    BC_ACT_CARD_REINIT,      /* a host is attached: soft-disconnect USB, re-initialise the
                                card, reconnect, then call bc_drive_on_card_init() */
    BC_ACT_USB_DISCONNECT,   /* cleanup: tud_disconnect(), then bc_drive_on_usb(DETACHED) */
    BC_ACT_CLEANUP_WORK,     /* cleanup: the card is ours; delete, then bc_drive_cleanup_work_done() */
    BC_ACT_USB_CONNECT,      /* cleanup: tud_connect(); ATTACHED is expected to follow */
    BC_ACT_ALERT_NO_REATTACH /* cleanup: the host did not come back after every attempt */
} bc_drive_action_t;

typedef struct {
    uint32_t write_quiet_ms;      /* host counts as writing until this long after a write (5 s) */
    uint32_t scan_min_gap_ms;     /* least time between two scans (15 s) */
    uint32_t scan_periodic_ms;    /* scan at least this often even if nothing changed (5 min) */
    uint32_t suspend_wait_ms;     /* a suspend longer than this counts as "no host" (2 s) */
    uint32_t card_retry_ms;       /* gap between card init attempts (10 s) */
    uint8_t  card_error_limit;    /* consecutive I/O errors that mean "card failed" (3) */
    uint32_t cleanup_idle_ms;     /* host must have been write-idle this long (120 s) */
    uint32_t cleanup_min_gap_ms;  /* least time between two disruptive cycles (30 min) */
    uint32_t detach_min_ms;       /* stay detached at least this long (5 s) */
    uint32_t cleanup_hold_max_ms; /* longest the card may be held (5 min) */
    uint32_t reattach_wait_ms;    /* wait for the host after tud_connect() (30 s) */
    uint8_t  reattach_attempts;   /* connect attempts before the alert (3) */
    uint32_t reattach_grace_ms;   /* host housekeeping after reattach is ignored (120 s) */
} bc_drive_cfg_t;

typedef struct {
    bc_drive_cfg_t  cfg;
    const bc_journal_t *journal;  /* source of "last host write"; may be NULL */

    bc_card_state_t card;
    uint8_t  card_errors;         /* consecutive */
    bool     card_init_running;
    bool     card_inited_once;
    bc_ms_t  card_next_init;

    bool     usb_attached;
    bool     usb_suspended;
    bc_ms_t  usb_suspended_since;
    bc_ms_t  usb_attached_since;

    bc_fs_status_t fs;
    bool     scanning;
    bool     uploading;
    bool     scan_wanted;         /* first scan, or one asked for explicitly */
    bool     scanned_once;
    bool     recheck_pending;
    bc_ms_t  recheck_at;
    bc_ms_t  last_scan_end;
    uint32_t scan_mark;           /* journal mark when the last scan began */
    uint32_t scans_started, scans_discarded;

    bool     had_disruption;
    bc_ms_t  last_disruption;     /* end of the last cleanup cycle */
#if BC_CARD_WRITE
    uint8_t  cleanup_phase;
    uint8_t  cleanup_attempt;
    bool     cleanup_act_pending;
    bool     cleanup_alerted;
    bool     cleanup_host_was;    /* a host was attached when the cycle began */
    bc_ms_t  cleanup_t;           /* start of the current phase */
#endif
} bc_drive_t;

/* The design's starting values (rules A21, A24-A27). Spike S2 replaces them. */
void bc_drive_cfg_default(bc_drive_cfg_t *cfg);

/* cfg NULL = defaults. journal may be NULL (then the host never counts as writing). */
void bc_drive_init(bc_drive_t *d, const bc_drive_cfg_t *cfg, const bc_journal_t *journal, bc_ms_t now);

/* ---- events ---- */
void bc_drive_on_card_init(bc_drive_t *d, bool ok, bc_ms_t now);
/* Result of one card transfer. card_error_limit failures in a row mean SD_ERROR. */
void bc_drive_on_card_io(bc_drive_t *d, bool ok, bc_ms_t now);
void bc_drive_on_usb(bc_drive_t *d, bc_usb_event_t ev, bc_ms_t now);

/* ---- what to do ---- */
bc_drive_action_t bc_drive_poll(bc_drive_t *d, bc_ms_t now);

/* ---- scanning ---- */
/* Ask for a scan at the next opportunity (hub command "rescan", volume change). */
void bc_drive_request_scan(bc_drive_t *d);
/* True when a scan may start now. */
bool bc_drive_scan_due(const bc_drive_t *d, bc_ms_t now);
void bc_drive_scan_begin(bc_drive_t *d, bc_ms_t now);
/* True if the running scan must stop and its result be thrown away. */
bool bc_drive_scan_must_abort(const bc_drive_t *d, bc_ms_t now);
/* recheck_in_ms: 0, or how soon the scan wants another look (clips waiting for
 * their second sighting). The minimum scan gap still applies. */
void bc_drive_scan_end(bc_drive_t *d, bc_scan_end_t how, uint32_t recheck_in_ms, bc_ms_t now);

/* ---- uploading ---- */
/* Uploads of validated clips continue while the host writes; they stop only
 * for a failed card or a cleanup cycle. */
bool bc_drive_upload_allowed(const bc_drive_t *d);
void bc_drive_set_uploading(bc_drive_t *d, bool uploading);

/* ---- queries ---- */
bc_drive_state_t bc_drive_state(const bc_drive_t *d, bc_ms_t now);
bc_host_state_t  bc_drive_host_state(const bc_drive_t *d, bc_ms_t now);
/* Milliseconds since the host's last write. */
bc_ms_t          bc_drive_idle_ms(const bc_drive_t *d, bc_ms_t now);
/* A planned restart is allowed: the host is not writing and no cleanup cycle is
 * running (FR-USB-14). A scan or an upload in progress is simply repeated. */
bool             bc_drive_restart_ok(const bc_drive_t *d, bc_ms_t now);
/* Within reattach_grace_ms of the last reattach after a cleanup cycle (A25). */
bool             bc_drive_in_reattach_grace(const bc_drive_t *d, bc_ms_t now);
const char      *bc_drive_state_str(bc_drive_state_t s);

/* ---- cleanup ---- */
typedef struct {
    bool retention_due;   /* the policy says something should be deleted */
    bool in_window;       /* inside the configured night window */
    bool queue_empty;     /* nothing waiting to upload */
    bool hub_ok;          /* hub reachable and confirming each file */
} bc_cleanup_inputs_t;

typedef enum {
    BC_CLEANUP_GO = 0,
    BC_CLEANUP_NOT_BUILT,      /* read-only build */
    BC_CLEANUP_NOT_DUE,
    BC_CLEANUP_OUTSIDE_WINDOW,
    BC_CLEANUP_QUEUE_BUSY,
    BC_CLEANUP_HUB_DOWN,
    BC_CLEANUP_CARD_NOT_OK,
    BC_CLEANUP_BUSY,           /* scanning, uploading, or already cleaning */
    BC_CLEANUP_HOST_ACTIVE,    /* host wrote within cleanup_idle_ms */
    BC_CLEANUP_TOO_SOON        /* within cleanup_min_gap_ms of the last cycle */
} bc_cleanup_verdict_t;

/* Every precondition of the cleanup table. Always BC_CLEANUP_NOT_BUILT in the
 * read-only build. */
bc_cleanup_verdict_t bc_drive_cleanup_check(const bc_drive_t *d, const bc_cleanup_inputs_t *in, bc_ms_t now);

#if BC_CARD_WRITE
/* Start a cycle. Returns the same verdict as bc_drive_cleanup_check(); the
 * cycle runs only on BC_CLEANUP_GO. bc_drive_poll() then hands out
 * USB_DISCONNECT, CLEANUP_WORK, USB_CONNECT in turn. */
bc_cleanup_verdict_t bc_drive_cleanup_begin(bc_drive_t *d, const bc_cleanup_inputs_t *in, bc_ms_t now);
/* The device holds the card: the write gate may be opened. */
bool bc_drive_exclusive(const bc_drive_t *d);
/* The deleting code calls this between files and stops when it turns true. */
bool bc_drive_cleanup_must_stop(const bc_drive_t *d, bc_ms_t now);
/* Deleting is over (whether it worked or not) and the volume is unmounted. */
void bc_drive_cleanup_work_done(bc_drive_t *d, bc_ms_t now);
#endif

#ifdef __cplusplus
}
#endif

#endif /* BC_DRIVE_H */
