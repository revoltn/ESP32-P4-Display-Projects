/*
 * PC tests: drive state machine.
 * Compiled twice: read-only build (BC_CARD_WRITE=0) and with BC_CARD_WRITE=1.
 * SPDX-License-Identifier: MIT
 */
#include <string.h>

#include "bctest.h"
#include "blink_core.h"

typedef struct {
    bc_jentry_t ring[16];
    bc_journal_t j;
    bc_drive_t d;
} rig_t;

/* A drive whose card came up at t=0. */
static void rig_ready(rig_t *r)
{
    bc_journal_init(&r->j, r->ring, 16, NULL, 0);
    bc_drive_init(&r->d, NULL, &r->j, 0);
    CHECK_EQ(bc_drive_poll(&r->d, 0), BC_ACT_CARD_INIT);
    bc_drive_on_card_init(&r->d, true, 0);
}

static void host_write(rig_t *r, bc_ms_t t)
{
    bc_journal_note_write(&r->j, 5000, 16, t);
}

static void drive_defaults(void)
{
    bc_drive_cfg_t c;
    bc_drive_cfg_default(&c);
    CHECK_EQ(c.write_quiet_ms, 5000);
    CHECK_EQ(c.scan_min_gap_ms, 15000);
    CHECK_EQ(c.scan_periodic_ms, 300000);
    CHECK_EQ(c.suspend_wait_ms, 2000);
    CHECK_EQ(c.card_retry_ms, 10000);
    CHECK_EQ(c.card_error_limit, 3);
    CHECK_EQ(c.cleanup_idle_ms, 120000);
    CHECK_EQ(c.cleanup_min_gap_ms, 1800000);
    CHECK_EQ(c.detach_min_ms, 5000);
    CHECK_EQ(c.cleanup_hold_max_ms, 300000);
    CHECK_EQ(c.reattach_attempts, 3);
    CHECK_EQ(c.reattach_grace_ms, 120000);
}

static void drive_boot_and_card_init(void)
{
    rig_t r;
    bc_journal_init(&r.j, r.ring, 16, NULL, 0);
    bc_drive_init(&r.d, NULL, &r.j, 0);

    CHECK_EQ(bc_drive_state(&r.d, 0), BC_DRV_SD_INIT);
    CHECK(!bc_drive_scan_due(&r.d, 0));
    CHECK(!bc_drive_upload_allowed(&r.d));
    CHECK_EQ(bc_drive_poll(&r.d, 0), BC_ACT_CARD_INIT);   /* the first attempt is due at once */
    CHECK_EQ(bc_drive_poll(&r.d, 1), BC_ACT_NONE);        /* one attempt at a time */

    bc_drive_on_card_init(&r.d, false, 100);
    CHECK_EQ(bc_drive_state(&r.d, 100), BC_DRV_SD_INIT);
    CHECK_EQ(bc_drive_poll(&r.d, 10099), BC_ACT_NONE);    /* retried every 10 s */
    CHECK_EQ(bc_drive_poll(&r.d, 10100), BC_ACT_CARD_INIT);

    bc_drive_on_card_init(&r.d, true, 10200);
    CHECK_EQ(bc_drive_state(&r.d, 10200), BC_DRV_WAIT_HOST);
    CHECK_EQ(bc_drive_poll(&r.d, 10300), BC_ACT_NONE);
    CHECK(bc_drive_upload_allowed(&r.d));
}

static void drive_host_states(void)
{
    rig_t r;
    rig_ready(&r);

    CHECK_EQ(bc_drive_host_state(&r.d, 100), BC_HOST_ABSENT);
    CHECK_EQ(bc_drive_state(&r.d, 100), BC_DRV_WAIT_HOST);

    bc_drive_on_usb(&r.d, BC_USB_ATTACHED, 1000);
    CHECK_EQ(bc_drive_state(&r.d, 1000), BC_DRV_HOST_IDLE);

    host_write(&r, 20000);
    CHECK_EQ(bc_drive_state(&r.d, 20000), BC_DRV_HOST_WRITING);
    CHECK_EQ(bc_drive_state(&r.d, 24999), BC_DRV_HOST_WRITING);
    CHECK_EQ(bc_drive_state(&r.d, 25000), BC_DRV_HOST_IDLE);       /* quiet for 5 s */
    CHECK_EQ(bc_drive_idle_ms(&r.d, 26000), 6000);

    /* A suspend shorter than 2 s is not "no host". */
    bc_drive_on_usb(&r.d, BC_USB_SUSPENDED, 30000);
    CHECK_EQ(bc_drive_state(&r.d, 32000), BC_DRV_HOST_IDLE);
    CHECK_EQ(bc_drive_state(&r.d, 32001), BC_DRV_WAIT_HOST);
    bc_drive_on_usb(&r.d, BC_USB_SUSPENDED, 33000);                /* repeated event keeps the first time */
    CHECK_EQ(bc_drive_state(&r.d, 33500), BC_DRV_WAIT_HOST);
    bc_drive_on_usb(&r.d, BC_USB_RESUMED, 34000);
    CHECK_EQ(bc_drive_state(&r.d, 34000), BC_DRV_HOST_IDLE);

    bc_drive_on_usb(&r.d, BC_USB_DETACHED, 40000);
    CHECK_EQ(bc_drive_state(&r.d, 40000), BC_DRV_WAIT_HOST);
}

static void drive_scan_schedule(void)
{
    rig_t r;
    rig_ready(&r);
    bc_drive_on_usb(&r.d, BC_USB_ATTACHED, 0);

    /* The first scan may start as soon as the card is up. */
    CHECK(bc_drive_scan_due(&r.d, 0));
    bc_drive_scan_begin(&r.d, 0);
    CHECK_EQ(bc_drive_state(&r.d, 500), BC_DRV_SCANNING);
    CHECK(!bc_drive_scan_due(&r.d, 500));                 /* not twice at once */
    CHECK(!bc_drive_scan_must_abort(&r.d, 500));
    bc_drive_scan_end(&r.d, BC_SCAN_END_OK, 0, 1000);
    CHECK_EQ(bc_drive_state(&r.d, 1000), BC_DRV_HOST_IDLE);

    /* Nothing changed: only the 5-minute scan. */
    CHECK(!bc_drive_scan_due(&r.d, 16000));
    CHECK(!bc_drive_scan_due(&r.d, 300999));
    CHECK(bc_drive_scan_due(&r.d, 301000));

    /* The host wrote: scan once it has been quiet for 5 s. */
    host_write(&r, 20000);
    CHECK(!bc_drive_scan_due(&r.d, 20000));               /* HOST_WRITING: no new scan */
    CHECK(!bc_drive_scan_due(&r.d, 24999));
    CHECK(bc_drive_scan_due(&r.d, 25000));
    bc_drive_scan_begin(&r.d, 25000);
    bc_drive_scan_end(&r.d, BC_SCAN_END_OK, 0, 25100);

    /* It wrote again right away: quiet at 31 s, but two scans are 15 s apart. */
    host_write(&r, 26000);
    CHECK(!bc_drive_scan_due(&r.d, 31000));
    CHECK(!bc_drive_scan_due(&r.d, 40099));
    CHECK(bc_drive_scan_due(&r.d, 40100));
    bc_drive_scan_begin(&r.d, 40100);

    /* The scan found clips waiting for their second sighting in 10 s: the
     * next scan comes after the minimum gap, without any host write. */
    bc_drive_scan_end(&r.d, BC_SCAN_END_OK, 10000, 41000);
    CHECK(!bc_drive_scan_due(&r.d, 51000));
    CHECK(!bc_drive_scan_due(&r.d, 55999));
    CHECK(bc_drive_scan_due(&r.d, 56000));
    bc_drive_scan_begin(&r.d, 56000);

    /* A recheck further away than the gap waits for its time. */
    bc_drive_scan_end(&r.d, BC_SCAN_END_OK, 30000, 56500);
    CHECK(!bc_drive_scan_due(&r.d, 71500));
    CHECK(!bc_drive_scan_due(&r.d, 86499));
    CHECK(bc_drive_scan_due(&r.d, 86500));
    bc_drive_scan_begin(&r.d, 86500);
    bc_drive_scan_end(&r.d, BC_SCAN_END_OK, 0, 87000);

    /* An explicit request (hub command) still honours the gap. */
    bc_drive_request_scan(&r.d);
    CHECK(!bc_drive_scan_due(&r.d, 90000));
    CHECK(bc_drive_scan_due(&r.d, 102000));
    CHECK_EQ(r.d.scans_started, 5);
}

static void drive_scan_runs_without_host(void)
{
    /* WAIT_HOST: the drive stays exported and scans run, still read-only. */
    rig_t r;
    rig_ready(&r);
    CHECK_EQ(bc_drive_state(&r.d, 0), BC_DRV_WAIT_HOST);
    CHECK(bc_drive_scan_due(&r.d, 0));
    bc_drive_scan_begin(&r.d, 0);
    bc_drive_scan_end(&r.d, BC_SCAN_END_OK, 10000, 300);
    CHECK(bc_drive_scan_due(&r.d, 15300));

    /* Without a journal the host never counts as writing. */
    bc_drive_t d;
    bc_drive_init(&d, NULL, NULL, 0);
    (void)bc_drive_poll(&d, 0);
    bc_drive_on_card_init(&d, true, 0);
    bc_drive_on_usb(&d, BC_USB_ATTACHED, 0);
    CHECK_EQ(bc_drive_state(&d, 1), BC_DRV_HOST_IDLE);
    CHECK(bc_drive_scan_due(&d, 1));
    bc_drive_scan_begin(&d, 1);
    CHECK(!bc_drive_scan_must_abort(&d, 2));
}

static void drive_scan_discarded_by_host_write(void)
{
    rig_t r;
    rig_ready(&r);
    bc_drive_on_usb(&r.d, BC_USB_ATTACHED, 0);
    bc_drive_scan_begin(&r.d, 100);
    CHECK(!bc_drive_scan_must_abort(&r.d, 150));
    host_write(&r, 200);
    CHECK(bc_drive_scan_must_abort(&r.d, 201));           /* a running scan is discarded */
    bc_drive_scan_end(&r.d, BC_SCAN_END_DISCARDED, 0, 250);
    CHECK_EQ(r.d.scans_discarded, 1);
    CHECK_EQ(bc_drive_state(&r.d, 250), BC_DRV_HOST_WRITING);
    CHECK(!bc_drive_scan_due(&r.d, 5199));                /* host still counts as writing */
    CHECK(!bc_drive_scan_due(&r.d, 15249));               /* then the gap */
    CHECK(bc_drive_scan_due(&r.d, 15250));
    CHECK(!bc_drive_scan_must_abort(&r.d, 15250));        /* nothing is running */

    /* A failed scan is retried the same way. */
    bc_drive_scan_begin(&r.d, 15250);
    bc_drive_scan_end(&r.d, BC_SCAN_END_FAILED, 0, 15300);
    CHECK(!bc_drive_scan_due(&r.d, 30299));
    CHECK(bc_drive_scan_due(&r.d, 30300));
}

static void drive_fs_unsupported(void)
{
    rig_t r;
    rig_ready(&r);
    bc_drive_on_usb(&r.d, BC_USB_ATTACHED, 0);
    bc_drive_scan_begin(&r.d, 0);
    bc_drive_scan_end(&r.d, BC_SCAN_END_UNSUPPORTED, 0, 100);
    CHECK_EQ(bc_drive_state(&r.d, 100), BC_DRV_FS_UNSUPPORTED);   /* "waiting for Blink to format" */
    CHECK(bc_drive_upload_allowed(&r.d));                 /* nothing forbids it; there is just nothing to send */
    CHECK_EQ(bc_drive_poll(&r.d, 200), BC_ACT_NONE);      /* the drive keeps being served */

    /* The Blink app formats the drive: writes, then quiet, then a rescan. */
    host_write(&r, 60000);
    CHECK_EQ(bc_drive_state(&r.d, 60001), BC_DRV_HOST_WRITING);
    CHECK(!bc_drive_scan_due(&r.d, 64999));
    CHECK(bc_drive_scan_due(&r.d, 65000));                /* rescan on the next idle */
    bc_drive_scan_begin(&r.d, 65000);
    bc_drive_scan_end(&r.d, BC_SCAN_END_OK, 0, 65500);
    CHECK_EQ(bc_drive_state(&r.d, 65500), BC_DRV_HOST_IDLE);

    /* Unsupported with no host attached is still shown as unsupported. */
    bc_drive_on_usb(&r.d, BC_USB_DETACHED, 70000);
    bc_drive_scan_begin(&r.d, 400000);
    bc_drive_scan_end(&r.d, BC_SCAN_END_UNSUPPORTED, 0, 400100);
    CHECK_EQ(bc_drive_state(&r.d, 400100), BC_DRV_FS_UNSUPPORTED);
}

static void drive_card_errors(void)
{
    rig_t r;
    rig_ready(&r);
    bc_drive_on_usb(&r.d, BC_USB_ATTACHED, 0);
    bc_drive_scan_begin(&r.d, 0);
    bc_drive_scan_end(&r.d, BC_SCAN_END_OK, 0, 100);

    /* Two errors and a success: not a failed card. */
    bc_drive_on_card_io(&r.d, false, 1000);
    bc_drive_on_card_io(&r.d, false, 1001);
    bc_drive_on_card_io(&r.d, true, 1002);
    bc_drive_on_card_io(&r.d, false, 1003);
    bc_drive_on_card_io(&r.d, false, 1004);
    CHECK_EQ(bc_drive_state(&r.d, 1005), BC_DRV_HOST_IDLE);

    /* Three in a row. */
    bc_drive_scan_begin(&r.d, 20000);
    bc_drive_on_card_io(&r.d, false, 20001);
    CHECK_EQ(bc_drive_state(&r.d, 20001), BC_DRV_SD_ERROR);
    CHECK(bc_drive_scan_must_abort(&r.d, 20002));
    bc_drive_scan_end(&r.d, BC_SCAN_END_FAILED, 0, 20003);
    CHECK(!bc_drive_scan_due(&r.d, 100000));
    CHECK(!bc_drive_upload_allowed(&r.d));

    /* A host is attached: soft-disconnect, re-init, reconnect. */
    CHECK_EQ(bc_drive_poll(&r.d, 20004), BC_ACT_CARD_REINIT);
    CHECK_EQ(bc_drive_poll(&r.d, 20005), BC_ACT_NONE);
    bc_drive_on_card_init(&r.d, false, 21000);
    CHECK_EQ(bc_drive_state(&r.d, 21000), BC_DRV_SD_ERROR);
    CHECK_EQ(bc_drive_poll(&r.d, 30999), BC_ACT_NONE);
    CHECK_EQ(bc_drive_poll(&r.d, 31000), BC_ACT_CARD_REINIT);

    /* With no host there is nobody to disconnect from. */
    bc_drive_on_card_init(&r.d, false, 31500);
    bc_drive_on_usb(&r.d, BC_USB_DETACHED, 32000);
    CHECK_EQ(bc_drive_poll(&r.d, 41500), BC_ACT_CARD_INIT);

    /* Recovery: back in service, and the volume is looked at afresh. */
    bc_drive_on_card_init(&r.d, true, 42000);
    CHECK_EQ(bc_drive_state(&r.d, 42000), BC_DRV_WAIT_HOST);
    CHECK(bc_drive_scan_due(&r.d, 42000));
    CHECK(bc_drive_upload_allowed(&r.d));

    /* The error count starts again after a recovery. */
    bc_drive_on_card_io(&r.d, false, 42001);
    bc_drive_on_card_io(&r.d, false, 42002);
    CHECK_EQ(bc_drive_state(&r.d, 42003), BC_DRV_WAIT_HOST);
    bc_drive_on_card_io(&r.d, false, 42004);
    CHECK_EQ(bc_drive_state(&r.d, 42005), BC_DRV_SD_ERROR);
}

static void drive_uploads_and_restart(void)
{
    rig_t r;
    rig_ready(&r);
    bc_drive_on_usb(&r.d, BC_USB_ATTACHED, 0);
    bc_drive_scan_begin(&r.d, 0);
    bc_drive_scan_end(&r.d, BC_SCAN_END_OK, 0, 100);

    bc_drive_set_uploading(&r.d, true);
    CHECK_EQ(bc_drive_state(&r.d, 200), BC_DRV_UPLOADING);
    CHECK(bc_drive_restart_ok(&r.d, 200));                /* an upload is simply resumed later */

    /* Uploads of validated files continue while the host writes. */
    host_write(&r, 1000);
    CHECK(bc_drive_upload_allowed(&r.d));
    CHECK_EQ(bc_drive_host_state(&r.d, 1001), BC_HOST_WRITING);
    CHECK_EQ(bc_drive_state(&r.d, 1001), BC_DRV_UPLOADING);
    /* A planned restart waits for the host to be idle (FR-USB-14). */
    CHECK(!bc_drive_restart_ok(&r.d, 1001));
    CHECK(!bc_drive_restart_ok(&r.d, 5999));
    CHECK(bc_drive_restart_ok(&r.d, 6000));

    bc_drive_set_uploading(&r.d, false);
    CHECK_EQ(bc_drive_state(&r.d, 6000), BC_DRV_HOST_IDLE);

    /* A scan outranks an upload in the single reported state. */
    bc_drive_set_uploading(&r.d, true);
    bc_drive_scan_begin(&r.d, 20000);
    CHECK_EQ(bc_drive_state(&r.d, 20000), BC_DRV_SCANNING);

    static const bc_drive_state_t all[] = {
        BC_DRV_SD_INIT, BC_DRV_SD_ERROR, BC_DRV_WAIT_HOST, BC_DRV_HOST_IDLE, BC_DRV_HOST_WRITING,
        BC_DRV_SCANNING, BC_DRV_UPLOADING, BC_DRV_CLEANUP, BC_DRV_FS_UNSUPPORTED
    };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        CHECK(strcmp(bc_drive_state_str(all[i]), "unknown") != 0);
    }
}

#if !BC_CARD_WRITE

static void drive_no_cleanup_in_read_only_build(void)
{
    rig_t r;
    bc_cleanup_inputs_t in = { true, true, true, true };
    rig_ready(&r);
    /* Every precondition met, and still: this build has no cleanup. */
    CHECK_EQ(bc_drive_cleanup_check(&r.d, &in, 10000000), BC_CLEANUP_NOT_BUILT);
    CHECK(!bc_drive_in_reattach_grace(&r.d, 10000000));
    CHECK(bc_drive_state(&r.d, 10000000) != BC_DRV_CLEANUP);
}

#else

/* Card up, host attached, one scan done, host quiet since t=0. */
static void rig_cleanup(rig_t *r)
{
    rig_ready(r);
    bc_drive_on_usb(&r->d, BC_USB_ATTACHED, 0);
    bc_drive_scan_begin(&r->d, 0);
    bc_drive_scan_end(&r->d, BC_SCAN_END_OK, 0, 100);
}

static void cleanup_preconditions(void)
{
    rig_t r;
    bc_cleanup_inputs_t ok = { true, true, true, true };
    bc_cleanup_inputs_t in;
    bc_ms_t t = 500000;
    rig_cleanup(&r);

    CHECK_EQ(bc_drive_cleanup_check(&r.d, &ok, t), BC_CLEANUP_GO);
    in = ok; in.retention_due = false;
    CHECK_EQ(bc_drive_cleanup_check(&r.d, &in, t), BC_CLEANUP_NOT_DUE);
    in = ok; in.in_window = false;
    CHECK_EQ(bc_drive_cleanup_check(&r.d, &in, t), BC_CLEANUP_OUTSIDE_WINDOW);
    in = ok; in.queue_empty = false;
    CHECK_EQ(bc_drive_cleanup_check(&r.d, &in, t), BC_CLEANUP_QUEUE_BUSY);
    in = ok; in.hub_ok = false;
    CHECK_EQ(bc_drive_cleanup_check(&r.d, &in, t), BC_CLEANUP_HUB_DOWN);

    /* Host write-idle for 120 s (A22, A23). */
    host_write(&r, t);
    CHECK_EQ(bc_drive_cleanup_check(&r.d, &ok, t + 119999), BC_CLEANUP_HOST_ACTIVE);
    CHECK_EQ(bc_drive_cleanup_check(&r.d, &ok, t + 120000), BC_CLEANUP_GO);
    /* ... counted from boot when the host has never written. */
    rig_t fresh;
    rig_cleanup(&fresh);
    CHECK_EQ(bc_drive_cleanup_check(&fresh.d, &ok, 119999), BC_CLEANUP_HOST_ACTIVE);

    t += 200000;
    bc_drive_scan_begin(&r.d, t);
    CHECK_EQ(bc_drive_cleanup_check(&r.d, &ok, t), BC_CLEANUP_BUSY);
    bc_drive_scan_end(&r.d, BC_SCAN_END_OK, 0, t);
    bc_drive_set_uploading(&r.d, true);
    CHECK_EQ(bc_drive_cleanup_check(&r.d, &ok, t), BC_CLEANUP_BUSY);
    bc_drive_set_uploading(&r.d, false);

    for (int i = 0; i < 3; i++) {
        bc_drive_on_card_io(&r.d, false, t);
    }
    CHECK_EQ(bc_drive_cleanup_check(&r.d, &ok, t), BC_CLEANUP_CARD_NOT_OK);
    CHECK_EQ(bc_drive_cleanup_begin(&r.d, &ok, t), BC_CLEANUP_CARD_NOT_OK);
    CHECK(bc_drive_state(&r.d, t) != BC_DRV_CLEANUP);
}

static void cleanup_full_cycle(void)
{
    rig_t r;
    bc_cleanup_inputs_t ok = { true, true, true, true };
    bc_ms_t t = 500000;
    rig_cleanup(&r);

    CHECK(!bc_drive_exclusive(&r.d));
    CHECK_EQ(bc_drive_cleanup_begin(&r.d, &ok, t), BC_CLEANUP_GO);
    CHECK_EQ(bc_drive_state(&r.d, t), BC_DRV_CLEANUP);
    CHECK_EQ(bc_drive_cleanup_check(&r.d, &ok, t), BC_CLEANUP_BUSY);   /* one cycle at a time */
    CHECK(!bc_drive_scan_due(&r.d, t));
    CHECK(!bc_drive_upload_allowed(&r.d));
    CHECK(!bc_drive_restart_ok(&r.d, t));

    /* Step 2: detach, and stay detached at least 5 s (A24). */
    CHECK_EQ(bc_drive_poll(&r.d, t), BC_ACT_USB_DISCONNECT);
    CHECK_EQ(bc_drive_poll(&r.d, t + 10), BC_ACT_NONE);
    CHECK(!bc_drive_exclusive(&r.d));                     /* not ours until the host is gone */
    bc_drive_on_usb(&r.d, BC_USB_DETACHED, t + 20);
    CHECK_EQ(bc_drive_poll(&r.d, t + 5019), BC_ACT_NONE);
    CHECK(!bc_drive_exclusive(&r.d));
    CHECK_EQ(bc_drive_poll(&r.d, t + 5020), BC_ACT_CLEANUP_WORK);

    /* Steps 3 and 4: the device holds the card. */
    CHECK(bc_drive_exclusive(&r.d));
    CHECK(!bc_drive_cleanup_must_stop(&r.d, t + 6000));
    CHECK_EQ(bc_drive_poll(&r.d, t + 6000), BC_ACT_NONE);
    bc_drive_cleanup_work_done(&r.d, t + 9000);
    CHECK(!bc_drive_exclusive(&r.d));

    /* Step 5: reattach and wait for the host. */
    CHECK_EQ(bc_drive_poll(&r.d, t + 9001), BC_ACT_USB_CONNECT);
    CHECK_EQ(bc_drive_poll(&r.d, t + 9002), BC_ACT_NONE);
    CHECK_EQ(bc_drive_state(&r.d, t + 9002), BC_DRV_CLEANUP);
    bc_drive_on_usb(&r.d, BC_USB_ATTACHED, t + 12000);
    CHECK_EQ(bc_drive_state(&r.d, t + 12000), BC_DRV_HOST_IDLE);

    /* Step 7 and after: the volume changed, so scan it; the host's
     * housekeeping is ignored for 120 s; no new cycle for 30 minutes (A25, A26). */
    CHECK(bc_drive_scan_due(&r.d, t + 15100));
    CHECK(bc_drive_in_reattach_grace(&r.d, t + 12000 + 119999));
    CHECK(!bc_drive_in_reattach_grace(&r.d, t + 12000 + 120000));
    CHECK_EQ(bc_drive_cleanup_check(&r.d, &ok, t + 12000 + 1799999), BC_CLEANUP_TOO_SOON);
    CHECK_EQ(bc_drive_cleanup_check(&r.d, &ok, t + 12000 + 1800000), BC_CLEANUP_GO);
}

static void cleanup_card_is_always_given_back(void)
{
    rig_t r;
    bc_cleanup_inputs_t ok = { true, true, true, true };
    bc_ms_t t = 500000;

    /* The deleting code hangs: after 5 minutes the card goes back anyway (A27, A29). */
    rig_cleanup(&r);
    CHECK_EQ(bc_drive_cleanup_begin(&r.d, &ok, t), BC_CLEANUP_GO);
    CHECK_EQ(bc_drive_poll(&r.d, t), BC_ACT_USB_DISCONNECT);
    bc_drive_on_usb(&r.d, BC_USB_DETACHED, t);
    CHECK_EQ(bc_drive_poll(&r.d, t + 5000), BC_ACT_CLEANUP_WORK);
    CHECK(!bc_drive_cleanup_must_stop(&r.d, t + 5000 + 299999));
    CHECK(bc_drive_cleanup_must_stop(&r.d, t + 5000 + 300000));
    CHECK_EQ(bc_drive_poll(&r.d, t + 5000 + 300000), BC_ACT_NONE);
    CHECK(!bc_drive_exclusive(&r.d));
    CHECK_EQ(bc_drive_poll(&r.d, t + 5000 + 300001), BC_ACT_USB_CONNECT);
    bc_drive_cleanup_work_done(&r.d, t + 400000);         /* late report: ignored */
    bc_drive_on_usb(&r.d, BC_USB_ATTACHED, t + 400001);
    CHECK_EQ(bc_drive_state(&r.d, t + 400001), BC_DRV_HOST_IDLE);

    /* The application never confirms the detach: no card access, reconnect. */
    rig_cleanup(&r);
    CHECK_EQ(bc_drive_cleanup_begin(&r.d, &ok, t), BC_CLEANUP_GO);
    CHECK_EQ(bc_drive_poll(&r.d, t), BC_ACT_USB_DISCONNECT);
    CHECK_EQ(bc_drive_poll(&r.d, t + 29999), BC_ACT_NONE);
    CHECK_EQ(bc_drive_poll(&r.d, t + 30000), BC_ACT_NONE);
    CHECK(!bc_drive_exclusive(&r.d));
    CHECK_EQ(bc_drive_poll(&r.d, t + 30001), BC_ACT_USB_CONNECT);
}

static void cleanup_host_does_not_come_back(void)
{
    rig_t r;
    bc_cleanup_inputs_t ok = { true, true, true, true };
    bc_ms_t t = 500000;
    rig_cleanup(&r);

    CHECK_EQ(bc_drive_cleanup_begin(&r.d, &ok, t), BC_CLEANUP_GO);
    CHECK_EQ(bc_drive_poll(&r.d, t), BC_ACT_USB_DISCONNECT);
    bc_drive_on_usb(&r.d, BC_USB_DETACHED, t);
    CHECK_EQ(bc_drive_poll(&r.d, t + 5000), BC_ACT_CLEANUP_WORK);
    bc_drive_cleanup_work_done(&r.d, t + 6000);

    /* Three attempts, 30 s each, then an alert (A29). */
    bc_ms_t c = t + 6000;
    CHECK_EQ(bc_drive_poll(&r.d, c), BC_ACT_USB_CONNECT);
    CHECK_EQ(bc_drive_poll(&r.d, c + 29999), BC_ACT_NONE);
    CHECK_EQ(bc_drive_poll(&r.d, c + 30000), BC_ACT_NONE);
    CHECK_EQ(bc_drive_poll(&r.d, c + 30001), BC_ACT_USB_CONNECT);
    CHECK_EQ(bc_drive_poll(&r.d, c + 60001), BC_ACT_NONE);
    CHECK_EQ(bc_drive_poll(&r.d, c + 60002), BC_ACT_USB_CONNECT);
    CHECK_EQ(bc_drive_state(&r.d, c + 60002), BC_DRV_CLEANUP);
    CHECK_EQ(bc_drive_poll(&r.d, c + 90002), BC_ACT_ALERT_NO_REATTACH);
    CHECK_EQ(bc_drive_poll(&r.d, c + 90003), BC_ACT_NONE);           /* alerted once */
    CHECK_EQ(bc_drive_state(&r.d, c + 90003), BC_DRV_WAIT_HOST);     /* the drive stays exported */
    CHECK(bc_drive_scan_due(&r.d, c + 90003));

    /* No host was attached to begin with: nobody to wait for, no alert. */
    rig_t n;
    rig_ready(&n);
    bc_drive_scan_begin(&n.d, 0);
    bc_drive_scan_end(&n.d, BC_SCAN_END_OK, 0, 100);
    CHECK_EQ(bc_drive_cleanup_begin(&n.d, &ok, t), BC_CLEANUP_GO);
    CHECK_EQ(bc_drive_poll(&n.d, t), BC_ACT_USB_DISCONNECT);
    bc_drive_on_usb(&n.d, BC_USB_DETACHED, t);
    CHECK_EQ(bc_drive_poll(&n.d, t + 5000), BC_ACT_CLEANUP_WORK);
    bc_drive_cleanup_work_done(&n.d, t + 6000);
    CHECK_EQ(bc_drive_poll(&n.d, t + 6001), BC_ACT_USB_CONNECT);
    CHECK_EQ(bc_drive_state(&n.d, t + 6001), BC_DRV_WAIT_HOST);
    CHECK_EQ(bc_drive_poll(&n.d, t + 200000), BC_ACT_NONE);
}

#endif /* BC_CARD_WRITE */

void suite_drive(void)
{
    RUN(drive_defaults);
    RUN(drive_boot_and_card_init);
    RUN(drive_host_states);
    RUN(drive_scan_schedule);
    RUN(drive_scan_runs_without_host);
    RUN(drive_scan_discarded_by_host_write);
    RUN(drive_fs_unsupported);
    RUN(drive_card_errors);
    RUN(drive_uploads_and_restart);
#if !BC_CARD_WRITE
    RUN(drive_no_cleanup_in_read_only_build);
#else
    RUN(cleanup_preconditions);
    RUN(cleanup_full_cycle);
    RUN(cleanup_card_is_always_given_back);
    RUN(cleanup_host_does_not_come_back);
#endif
}
