/*
 * blink_core: the timing rules of the hub link.
 * SPDX-License-Identifier: MIT
 */
#include <string.h>

#include "bc_hublink.h"

void bc_evlink_init(bc_evlink_t *l, bc_ms_t now)
{
    memset(l, 0, sizeof(*l));
    l->hello_timeout_ms = 10000;
    l->silence_ms = 120000;
    l->heartbeat_ms = 30000;
    l->connect_timeout_ms = 20000;
    l->state = BC_EVL_DOWN;
    l->t_state = now;
    bc_backoff_reset(&l->backoff);
}

void bc_evlink_set_heartbeat(bc_evlink_t *l, uint32_t heartbeat_s)
{
    l->heartbeat_ms = (heartbeat_s >= 5 && heartbeat_s <= 3600) ? heartbeat_s * 1000u : 30000u;
}

void bc_evlink_enable(bc_evlink_t *l, bool enabled)
{
    l->enabled = enabled;
}

static void set_state(bc_evlink_t *l, bc_evl_state_t s, bc_ms_t now)
{
    l->state = s;
    l->t_state = now;
}

void bc_evlink_on_connecting(bc_evlink_t *l, bc_ms_t now)
{
    l->connects++;
    set_state(l, BC_EVL_CONNECTING, now);
}

void bc_evlink_on_open(bc_evlink_t *l, bc_ms_t now)
{
    l->status_sent = false;
    l->t_last_rx = now;
    set_state(l, BC_EVL_OPEN, now);
}

void bc_evlink_on_message(bc_evlink_t *l, bool is_hello, bc_ms_t now)
{
    if (l->state != BC_EVL_OPEN && l->state != BC_EVL_UP) {
        return;                              /* a late frame of a socket already given up */
    }
    l->t_last_rx = now;
    if (is_hello && l->state == BC_EVL_OPEN) {
        l->hellos++;
        bc_backoff_reset(&l->backoff);
        set_state(l, BC_EVL_UP, now);
    }
}

void bc_evlink_on_closed(bc_evlink_t *l, bc_ms_t now)
{
    if (l->state == BC_EVL_DOWN) {
        return;
    }
    if (l->state == BC_EVL_UP) {
        l->drops++;
    }
    bc_backoff_fail(&l->backoff, now);
    l->status_sent = false;
    set_state(l, BC_EVL_DOWN, now);
}

void bc_evlink_status_sent(bc_evlink_t *l, bc_ms_t now)
{
    l->status_sent = true;
    l->t_last_status = now;
}

bc_ev_action_t bc_evlink_poll(bc_evlink_t *l, bc_ms_t now)
{
    switch (l->state) {
    case BC_EVL_DOWN:
        if (l->enabled && bc_backoff_due(&l->backoff, now)) {
            return BC_EVA_CONNECT;
        }
        return BC_EVA_NONE;
    case BC_EVL_CONNECTING:
        if (now - l->t_state >= l->connect_timeout_ms) {
            return BC_EVA_CLOSE_STUCK;
        }
        return BC_EVA_NONE;
    case BC_EVL_OPEN:
        if (now - l->t_state >= l->hello_timeout_ms) {
            return BC_EVA_CLOSE_NO_HELLO;
        }
        return BC_EVA_NONE;
    case BC_EVL_UP:
        if (now - l->t_last_rx >= l->silence_ms) {
            return BC_EVA_CLOSE_SILENT;
        }
        if (!l->status_sent || now - l->t_last_status >= l->heartbeat_ms) {
            return BC_EVA_SEND_STATUS;
        }
        return BC_EVA_NONE;
    default:
        return BC_EVA_NONE;
    }
}

const char *bc_evl_state_str(bc_evl_state_t s)
{
    switch (s) {
    case BC_EVL_DOWN:       return "down";
    case BC_EVL_CONNECTING: return "connecting";
    case BC_EVL_OPEN:       return "open";
    case BC_EVL_UP:         return "up";
    default:                return "?";
    }
}

/* ---- planned restarts ---------------------------------------------------------------------- */

void bc_reboot_request(bc_reboot_t *r, const char *reason, uint32_t max_wait_ms, bc_ms_t now)
{
    bc_ms_t deadline = max_wait_ms != 0 ? now + max_wait_ms : 0;
    if (!r->pending) {
        r->pending = true;
        r->asked_at = now;
        r->deadline = deadline;
        size_t n = 0;
        if (reason != NULL) {
            n = strlen(reason);
            if (n >= sizeof(r->reason)) {
                n = sizeof(r->reason) - 1;
            }
            memcpy(r->reason, reason, n);
        }
        r->reason[n] = '\0';
        return;
    }
    if (deadline != 0 && (r->deadline == 0 || deadline < r->deadline)) {
        r->deadline = deadline;
    }
}

bool bc_reboot_due(const bc_reboot_t *r, bool drive_ok, bc_ms_t now)
{
    if (!r->pending) {
        return false;
    }
    return drive_ok || (r->deadline != 0 && now >= r->deadline);
}
