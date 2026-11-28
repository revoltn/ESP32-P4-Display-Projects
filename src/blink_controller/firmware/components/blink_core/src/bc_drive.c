/*
 * blink_core: drive state machine.
 * SPDX-License-Identifier: MIT
 */
#include <string.h>

#include "bc_drive.h"

#if BC_CARD_WRITE
enum {
    CL_IDLE = 0,
    CL_DISCONNECT,      /* USB_DISCONNECT handed out (or about to be); waiting for DETACHED */
    CL_DETACHED,        /* detached; waiting out detach_min_ms */
    CL_WORK,            /* the device holds the card */
    CL_CONNECT,         /* USB_CONNECT about to be handed out */
    CL_ATTACH_WAIT      /* waiting for the host to configure us again */
};
#endif

void bc_drive_cfg_default(bc_drive_cfg_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->write_quiet_ms = 5000;
    cfg->scan_min_gap_ms = 15000;
    cfg->scan_periodic_ms = 300000;
    cfg->suspend_wait_ms = 2000;
    cfg->card_retry_ms = 10000;
    cfg->card_error_limit = 3;
    cfg->cleanup_idle_ms = 120000;
    cfg->cleanup_min_gap_ms = 1800000;
    cfg->detach_min_ms = 5000;
    cfg->cleanup_hold_max_ms = 300000;
    cfg->reattach_wait_ms = 30000;
    cfg->reattach_attempts = 3;
    cfg->reattach_grace_ms = 120000;
}

void bc_drive_init(bc_drive_t *d, const bc_drive_cfg_t *cfg, const bc_journal_t *journal, bc_ms_t now)
{
    memset(d, 0, sizeof(*d));
    if (cfg != NULL) {
        d->cfg = *cfg;
    } else {
        bc_drive_cfg_default(&d->cfg);
    }
    d->journal = journal;
    d->card = BC_CARD_INIT;
    d->card_next_init = now;       /* the first attempt is due at once */
    d->scan_wanted = true;
    d->last_scan_end = now;
}

static bool cleanup_active(const bc_drive_t *d)
{
#if BC_CARD_WRITE
    return d->cleanup_phase != CL_IDLE;
#else
    (void)d;
    return false;
#endif
}

bc_ms_t bc_drive_idle_ms(const bc_drive_t *d, bc_ms_t now)
{
    if (d->journal == NULL) {
        return now;
    }
    return bc_journal_idle_ms(d->journal, now);
}

/* The host wrote less than write_quiet_ms ago. */
static bool host_wrote_recently(const bc_drive_t *d, bc_ms_t now)
{
    if (d->journal == NULL || !bc_journal_last_write(d->journal, NULL)) {
        return false;
    }
    return bc_journal_idle_ms(d->journal, now) < d->cfg.write_quiet_ms;
}

bc_host_state_t bc_drive_host_state(const bc_drive_t *d, bc_ms_t now)
{
    if (!d->usb_attached) {
        return BC_HOST_ABSENT;
    }
    if (d->usb_suspended && now - d->usb_suspended_since > d->cfg.suspend_wait_ms) {
        return BC_HOST_ABSENT;
    }
    return host_wrote_recently(d, now) ? BC_HOST_WRITING : BC_HOST_IDLE;
}

/* ---- events ------------------------------------------------------------ */

void bc_drive_on_card_init(bc_drive_t *d, bool ok, bc_ms_t now)
{
    d->card_init_running = false;
    if (ok) {
        d->card = BC_CARD_OK;
        d->card_errors = 0;
        d->card_inited_once = true;
        d->fs = BC_FSS_UNKNOWN;
        d->scan_wanted = true;
    } else {
        d->card = d->card_inited_once ? BC_CARD_ERROR : BC_CARD_INIT;
        d->card_next_init = now + d->cfg.card_retry_ms;
    }
}

void bc_drive_on_card_io(bc_drive_t *d, bool ok, bc_ms_t now)
{
    if (ok) {
        d->card_errors = 0;
        return;
    }
    if (d->card != BC_CARD_OK) {
        return;
    }
    if (d->card_errors < 0xFF) {
        d->card_errors++;
    }
    if (d->card_errors >= d->cfg.card_error_limit) {
        d->card = BC_CARD_ERROR;
        d->card_next_init = now;   /* first recovery attempt at once, then every card_retry_ms */
        d->fs = BC_FSS_UNKNOWN;
    }
}

#if BC_CARD_WRITE
static void cleanup_finish(bc_drive_t *d, bc_ms_t now)
{
    d->cleanup_phase = CL_IDLE;
    d->cleanup_act_pending = false;
    d->had_disruption = true;
    d->last_disruption = now;
    d->fs = BC_FSS_UNKNOWN;        /* the volume changed under us */
    d->scan_wanted = true;
}
#endif

void bc_drive_on_usb(bc_drive_t *d, bc_usb_event_t ev, bc_ms_t now)
{
    switch (ev) {
    case BC_USB_ATTACHED:
        d->usb_attached = true;
        d->usb_suspended = false;
        d->usb_attached_since = now;
#if BC_CARD_WRITE
        if (d->cleanup_phase == CL_ATTACH_WAIT) {
            cleanup_finish(d, now);
        }
#endif
        break;
    case BC_USB_DETACHED:
        d->usb_attached = false;
        d->usb_suspended = false;
#if BC_CARD_WRITE
        if (d->cleanup_phase == CL_DISCONNECT && !d->cleanup_act_pending) {
            d->cleanup_phase = CL_DETACHED;
            d->cleanup_t = now;
        }
#endif
        break;
    case BC_USB_SUSPENDED:
        if (!d->usb_suspended) {
            d->usb_suspended = true;
            d->usb_suspended_since = now;
        }
        break;
    case BC_USB_RESUMED:
        d->usb_suspended = false;
        break;
    default:
        break;
    }
}

/* ---- what to do -------------------------------------------------------- */

bc_drive_action_t bc_drive_poll(bc_drive_t *d, bc_ms_t now)
{
#if BC_CARD_WRITE
    switch (d->cleanup_phase) {
    case CL_DISCONNECT:
        if (d->cleanup_act_pending) {
            d->cleanup_act_pending = false;
            d->cleanup_t = now;
            return BC_ACT_USB_DISCONNECT;
        }
        if (now - d->cleanup_t >= d->cfg.reattach_wait_ms) {
            /* The application never confirmed the detach. Do not take the
             * card; put things back (rule A29: always reattach). */
            d->cleanup_phase = CL_CONNECT;
        }
        return BC_ACT_NONE;
    case CL_DETACHED:
        if (now - d->cleanup_t >= d->cfg.detach_min_ms) {
            d->cleanup_phase = CL_WORK;
            d->cleanup_t = now;
            return BC_ACT_CLEANUP_WORK;
        }
        return BC_ACT_NONE;
    case CL_WORK:
        if (now - d->cleanup_t >= d->cfg.cleanup_hold_max_ms) {
            d->cleanup_phase = CL_CONNECT;      /* held too long: give the card back regardless */
        }
        return BC_ACT_NONE;
    case CL_CONNECT:
        d->cleanup_attempt++;
        d->cleanup_t = now;
        if (d->cleanup_host_was) {
            d->cleanup_phase = CL_ATTACH_WAIT;
        } else {
            cleanup_finish(d, now);             /* nobody was attached before: nobody to wait for */
        }
        return BC_ACT_USB_CONNECT;
    case CL_ATTACH_WAIT:
        if (now - d->cleanup_t >= d->cfg.reattach_wait_ms) {
            if (d->cleanup_attempt < d->cfg.reattach_attempts) {
                d->cleanup_phase = CL_CONNECT;
                return BC_ACT_NONE;
            }
            cleanup_finish(d, now);
            if (!d->cleanup_alerted) {
                d->cleanup_alerted = true;
                return BC_ACT_ALERT_NO_REATTACH;
            }
        }
        return BC_ACT_NONE;
    default:
        break;
    }
#endif

    if (d->card != BC_CARD_OK && !d->card_init_running && now >= d->card_next_init) {
        d->card_init_running = true;
        return d->usb_attached ? BC_ACT_CARD_REINIT : BC_ACT_CARD_INIT;
    }
    return BC_ACT_NONE;
}

/* ---- scanning ---------------------------------------------------------- */

void bc_drive_request_scan(bc_drive_t *d)
{
    d->scan_wanted = true;
}

bool bc_drive_scan_due(const bc_drive_t *d, bc_ms_t now)
{
    if (d->card != BC_CARD_OK || d->scanning || cleanup_active(d)) {
        return false;
    }
    if (host_wrote_recently(d, now)) {
        return false;                           /* HOST_WRITING: no new scan */
    }
    bc_ms_t since = now - d->last_scan_end;
    if (d->scanned_once && since < d->cfg.scan_min_gap_ms) {
        return false;
    }
    if (d->scan_wanted) {
        return true;
    }
    if (d->journal != NULL && bc_journal_any_since(d->journal, d->scan_mark)) {
        return true;                            /* something changed since the last scan began */
    }
    if (d->recheck_pending && now >= d->recheck_at) {
        return true;                            /* clips waiting for their second sighting */
    }
    return since >= d->cfg.scan_periodic_ms;
}

void bc_drive_scan_begin(bc_drive_t *d, bc_ms_t now)
{
    (void)now;
    d->scanning = true;
    d->scan_wanted = false;
    d->recheck_pending = false;
    d->scan_mark = d->journal != NULL ? bc_journal_mark(d->journal) : 0;
    d->scans_started++;
}

bool bc_drive_scan_must_abort(const bc_drive_t *d, bc_ms_t now)
{
    (void)now;
    if (!d->scanning) {
        return false;
    }
    if (d->card != BC_CARD_OK || cleanup_active(d)) {
        return true;
    }
    return d->journal != NULL && bc_journal_any_since(d->journal, d->scan_mark);
}

void bc_drive_scan_end(bc_drive_t *d, bc_scan_end_t how, uint32_t recheck_in_ms, bc_ms_t now)
{
    d->scanning = false;
    d->scanned_once = true;
    d->last_scan_end = now;
    switch (how) {
    case BC_SCAN_END_OK:
        d->fs = BC_FSS_OK;
        break;
    case BC_SCAN_END_UNSUPPORTED:
        d->fs = BC_FSS_UNSUPPORTED;
        break;
    case BC_SCAN_END_DISCARDED:
        d->scans_discarded++;
        d->scan_wanted = true;
        break;
    case BC_SCAN_END_FAILED:
    default:
        d->scan_wanted = true;
        break;
    }
    if (recheck_in_ms != 0) {
        d->recheck_pending = true;
        d->recheck_at = now + recheck_in_ms;
    }
}

/* ---- uploading --------------------------------------------------------- */

bool bc_drive_upload_allowed(const bc_drive_t *d)
{
    return d->card == BC_CARD_OK && !cleanup_active(d);
}

void bc_drive_set_uploading(bc_drive_t *d, bool uploading)
{
    d->uploading = uploading;
}

/* ---- queries ----------------------------------------------------------- */

bc_drive_state_t bc_drive_state(const bc_drive_t *d, bc_ms_t now)
{
    if (d->card == BC_CARD_INIT) {
        return BC_DRV_SD_INIT;
    }
    if (d->card == BC_CARD_ERROR) {
        return BC_DRV_SD_ERROR;
    }
    if (cleanup_active(d)) {
        return BC_DRV_CLEANUP;
    }
    if (d->scanning) {
        return BC_DRV_SCANNING;
    }
    if (d->uploading) {
        return BC_DRV_UPLOADING;
    }
    bc_host_state_t h = bc_drive_host_state(d, now);
    if (h == BC_HOST_WRITING) {
        return BC_DRV_HOST_WRITING;
    }
    if (d->fs == BC_FSS_UNSUPPORTED) {
        return BC_DRV_FS_UNSUPPORTED;
    }
    return h == BC_HOST_IDLE ? BC_DRV_HOST_IDLE : BC_DRV_WAIT_HOST;
}

bool bc_drive_restart_ok(const bc_drive_t *d, bc_ms_t now)
{
    return !cleanup_active(d) && !host_wrote_recently(d, now);
}

bool bc_drive_in_reattach_grace(const bc_drive_t *d, bc_ms_t now)
{
    return d->had_disruption && now - d->last_disruption < d->cfg.reattach_grace_ms;
}

const char *bc_drive_state_str(bc_drive_state_t s)
{
    switch (s) {
    case BC_DRV_SD_INIT:        return "sd_init";
    case BC_DRV_SD_ERROR:       return "sd_error";
    case BC_DRV_WAIT_HOST:      return "wait_host";
    case BC_DRV_HOST_IDLE:      return "host_idle";
    case BC_DRV_HOST_WRITING:   return "host_writing";
    case BC_DRV_SCANNING:       return "scanning";
    case BC_DRV_UPLOADING:      return "uploading";
    case BC_DRV_CLEANUP:        return "cleanup";
    case BC_DRV_FS_UNSUPPORTED: return "fs_unsupported";
    default:                    return "unknown";
    }
}

/* ---- cleanup ----------------------------------------------------------- */

bc_cleanup_verdict_t bc_drive_cleanup_check(const bc_drive_t *d, const bc_cleanup_inputs_t *in, bc_ms_t now)
{
#if !BC_CARD_WRITE
    (void)d;
    (void)in;
    (void)now;
    return BC_CLEANUP_NOT_BUILT;
#else
    if (!in->retention_due) {
        return BC_CLEANUP_NOT_DUE;
    }
    if (!in->in_window) {
        return BC_CLEANUP_OUTSIDE_WINDOW;
    }
    if (!in->queue_empty) {
        return BC_CLEANUP_QUEUE_BUSY;
    }
    if (!in->hub_ok) {
        return BC_CLEANUP_HUB_DOWN;
    }
    if (d->card != BC_CARD_OK) {
        return BC_CLEANUP_CARD_NOT_OK;
    }
    if (d->scanning || d->uploading || cleanup_active(d)) {
        return BC_CLEANUP_BUSY;
    }
    if (bc_drive_idle_ms(d, now) < d->cfg.cleanup_idle_ms) {
        return BC_CLEANUP_HOST_ACTIVE;
    }
    if (d->had_disruption && now - d->last_disruption < d->cfg.cleanup_min_gap_ms) {
        return BC_CLEANUP_TOO_SOON;
    }
    return BC_CLEANUP_GO;
#endif
}

#if BC_CARD_WRITE
bc_cleanup_verdict_t bc_drive_cleanup_begin(bc_drive_t *d, const bc_cleanup_inputs_t *in, bc_ms_t now)
{
    bc_cleanup_verdict_t v = bc_drive_cleanup_check(d, in, now);
    if (v == BC_CLEANUP_GO) {
        d->cleanup_phase = CL_DISCONNECT;
        d->cleanup_act_pending = true;
        d->cleanup_attempt = 0;
        d->cleanup_alerted = false;
        d->cleanup_host_was = d->usb_attached;
        d->cleanup_t = now;
    }
    return v;
}

bool bc_drive_exclusive(const bc_drive_t *d)
{
    return d->cleanup_phase == CL_WORK;
}

bool bc_drive_cleanup_must_stop(const bc_drive_t *d, bc_ms_t now)
{
    return d->cleanup_phase != CL_WORK || now - d->cleanup_t >= d->cfg.cleanup_hold_max_ms;
}

void bc_drive_cleanup_work_done(bc_drive_t *d, bc_ms_t now)
{
    (void)now;
    if (d->cleanup_phase == CL_WORK) {
        d->cleanup_phase = CL_CONNECT;
    }
}
#endif
