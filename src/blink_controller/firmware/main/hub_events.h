/* The hub link task: registration, configuration (ETag, cached in NVS), the camera list and
 * stills, and the events WebSocket with its status heartbeat (technical approach 3.7, 4).
 * SPDX-License-Identifier: MIT
 *
 * One task (core 1, priority 4, PSRAM stack) does all of it in order, so the REST calls and the
 * socket never race each other:
 *   1. wait for provisioning and Wi-Fi;
 *   2. POST /device/register (back-off 1, 2, 5, 10, 30 s): clock, time zone, heartbeat;
 *   3. GET /device/config with If-None-Match; a 200 is cached in NVS (via the worker);
 *   4. GET /cameras, then the stills that changed;
 *   5. WS /api/v1/device/ws: hello within 10 s, status every heartbeat, close after 120 s of
 *      silence, reconnect with back-off (bc_evlink_t); hub messages are handled here, cmd
 *      messages answered with cmd_result; warnings from the journal go up as "journal".
 * Message parsing and building are blink_core's (bc_hubmsg.h, PC-tested). */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#include "bc_hubmsg.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool             provisioned;
    bool             registered;
    const char      *ws_state;            /* bc_evl_state_str() */
    bc_blink_state_t blink;
    char             hub_version[32];
    char             device_name[BC_LABEL_MAX];
    char             config_etag[BC_ETAG_MAX];
    int              last_http_status;    /* of the last REST call, -1 = no answer */
    uint32_t         ws_connects, ws_drops, statuses_sent, cmds, messages;
    int64_t          last_rx_epoch;       /* wall time of the last hub message, 0 = none */
    uint32_t         cameras;
    char             last_error[48];
} hub_status_t;

/* Read the cached configuration from NVS and apply it (time zone, summary cameras). Call from
 * an internal-stack task before hub_events_start(). */
void hub_events_load_cached_config(void);

/* Boot step 6. */
esp_err_t hub_events_start(void);

/* Wake the task (settings changed, Wi-Fi came up). */
void hub_events_kick(void);

void hub_events_get_status(hub_status_t *out);
/* The configuration's screen sleep window; false when there is none. */
bool hub_events_screen_sleep(uint16_t *start_min, uint16_t *end_min);
void hub_events_print_status(void);

#ifdef __cplusplus
}
#endif
