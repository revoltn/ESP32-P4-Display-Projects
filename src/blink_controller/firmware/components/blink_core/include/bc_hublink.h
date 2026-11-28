/*
 * blink_core: the timing rules of the hub link, without sockets.
 * SPDX-License-Identifier: MIT
 *
 * bc_evlink_t is the events WebSocket's clock (design 4.4 and the contract's
 * x-websockets note):
 *   - the hub's first message is "hello"; without it within 10 s the socket is closed;
 *   - a socket silent for 120 s is closed;
 *   - the display sends "status" right after the hello, then every heartbeat
 *     (30 s, or what POST /device/register said);
 *   - a closed or failed socket is opened again after 1, 2, 5, 10, then 30 s; a
 *     hello resets the back-off.
 *
 * The object is passive like bc_drive_t: the hub task reports what happened
 * and asks bc_evlink_poll() what to do. One task owns it; no locking.
 *
 * bc_reboot_t answers "may a planned restart (hub command, esp_hosted
 * transport failure) happen now?" from the drive's restart rule (FR-USB-14)
 * and a deadline.
 */
#ifndef BC_HUBLINK_H
#define BC_HUBLINK_H

#include "bc_types.h"
#include "bc_upload.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BC_EVL_DOWN = 0,         /* no socket; a new one is due when the back-off allows */
    BC_EVL_CONNECTING,       /* asked for a socket, not open yet */
    BC_EVL_OPEN,             /* open, waiting for hello */
    BC_EVL_UP                /* hello seen */
} bc_evl_state_t;

typedef enum {
    BC_EVA_NONE = 0,
    BC_EVA_CONNECT,          /* open the socket, then bc_evlink_on_connecting() */
    BC_EVA_SEND_STATUS,      /* send a status message, then bc_evlink_status_sent() */
    BC_EVA_CLOSE_NO_HELLO,   /* close: no hello within hello_timeout_ms; then bc_evlink_on_closed() */
    BC_EVA_CLOSE_SILENT,     /* close: nothing received for silence_ms; then bc_evlink_on_closed() */
    BC_EVA_CLOSE_STUCK       /* close: connecting for longer than connect_timeout_ms */
} bc_ev_action_t;

typedef struct {
    uint32_t hello_timeout_ms;     /* 10 s */
    uint32_t silence_ms;           /* 120 s */
    uint32_t heartbeat_ms;         /* 30 s */
    uint32_t connect_timeout_ms;   /* 20 s: a connect that neither opens nor fails */
    bc_evl_state_t state;
    bc_backoff_t backoff;
    bc_ms_t  t_state;              /* when the current state began */
    bc_ms_t  t_last_rx;
    bc_ms_t  t_last_status;
    bool     status_sent;          /* at least one status on this socket */
    bool     enabled;              /* the hub task wants a socket at all (provisioned, Wi-Fi up) */
    uint32_t connects, hellos, drops;
} bc_evlink_t;

void bc_evlink_init(bc_evlink_t *l, bc_ms_t now);
/* heartbeat_s from the register answer (5..3600; anything else keeps 30 s). */
void bc_evlink_set_heartbeat(bc_evlink_t *l, uint32_t heartbeat_s);
/* Wanted or not (Wi-Fi up and provisioned). Disabling does not close a socket by
 * itself: the caller closes it and reports bc_evlink_on_closed(). */
void bc_evlink_enable(bc_evlink_t *l, bool enabled);

void bc_evlink_on_connecting(bc_evlink_t *l, bc_ms_t now);
void bc_evlink_on_open(bc_evlink_t *l, bc_ms_t now);
/* Any text frame from the hub; is_hello for "hello". */
void bc_evlink_on_message(bc_evlink_t *l, bool is_hello, bc_ms_t now);
/* The socket closed, failed to open, or was closed by us. */
void bc_evlink_on_closed(bc_evlink_t *l, bc_ms_t now);
void bc_evlink_status_sent(bc_evlink_t *l, bc_ms_t now);

bc_ev_action_t bc_evlink_poll(bc_evlink_t *l, bc_ms_t now);
const char *bc_evl_state_str(bc_evl_state_t s);

/* ---- planned restarts ---------------------------------------------------------------------- */

typedef struct {
    bool    pending;
    bc_ms_t asked_at;
    bc_ms_t deadline;            /* restart at this time even if the host is still busy; 0 = never */
    char    reason[32];
} bc_reboot_t;

/* Ask for a restart. max_wait_ms 0 = wait for the drive as long as it takes.
 * A second request keeps the earlier deadline unless the new one is sooner. */
void bc_reboot_request(bc_reboot_t *r, const char *reason, uint32_t max_wait_ms, bc_ms_t now);
/* True when the restart should happen now. drive_ok: bc_drive_restart_ok(). */
bool bc_reboot_due(const bc_reboot_t *r, bool drive_ok, bc_ms_t now);

#ifdef __cplusplus
}
#endif

#endif /* BC_HUBLINK_H */
