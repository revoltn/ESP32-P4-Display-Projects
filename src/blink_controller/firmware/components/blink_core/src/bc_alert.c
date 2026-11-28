/*
 * blink_core: what the display does with an alert. See bc_alert.h.
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <string.h>

#include "bc_alert.h"

bool bc_alertcfg_camera_ok(const bc_alertcfg_t *cfg, const char *camera)
{
    if (cfg->n_cameras == 0) {
        return true;
    }
    for (unsigned i = 0; i < cfg->n_cameras && i < BC_ALERT_CAMS_MAX; i++) {
        if (strcmp(cfg->cameras[i], camera) == 0) {
            return true;
        }
    }
    return false;
}

static bool in_quiet_window(const bc_alertcfg_t *cfg, int minute_of_day)
{
    if (!cfg->have_quiet) {
        return false;
    }
    if (minute_of_day < 0) {
        return true;                       /* time of day unknown: assume the night */
    }
    return bc_time_in_window(cfg->quiet_start, cfg->quiet_end, (uint16_t)minute_of_day);
}

uint32_t bc_hl_seconds(const bc_alertcfg_t *cfg, const bc_camera_hl_t *cam, bc_hl_kind_t kind)
{
    if (cam != NULL && cam->have) {
        switch (kind) {
        case BC_HL_DOORBELL: return cam->bell_s;
        case BC_HL_MOTION:   return cam->mov_s;
        case BC_HL_CLIP:     return cam->clip_s;
        default:             return 0;
        }
    }
    switch (kind) {
    case BC_HL_DOORBELL: return cfg->ring_s;
    case BC_HL_MOTION:
    case BC_HL_CLIP:     return cfg->hl_s;
    default:             return 0;
    }
}

uint32_t bc_hl_plan(const bc_alertcfg_t *cfg, const bc_camera_hl_t *cam, bc_hl_kind_t kind, int64_t age_s)
{
    if (kind == BC_HL_CLIP && age_s >= BC_HL_ALERT_MAX_AGE_S) {
        return 0;                                          /* a backlog never highlights */
    }
    return bc_hl_seconds(cfg, cam, kind);
}

bool bc_hl_wins(bc_hl_kind_t cur_kind, int64_t cur_until_ms, bc_hl_kind_t new_kind, int64_t now_ms)
{
    if (cur_kind == BC_HL_NONE || now_ms >= cur_until_ms) {
        return true;
    }
    return (int)new_kind >= (int)cur_kind;
}

bool bc_hl_event_is_fresh_clip(const char *kind, const char *src, bool fresh)
{
    return fresh && kind != NULL && src != NULL && strcmp(kind, "motion") == 0 && strcmp(src, "clip") == 0;
}

void bc_hl_pill_text(bc_hl_kind_t kind, const char *label, const char *title, const char *age, char *out, size_t cap)
{
    if (cap == 0) {
        return;
    }
    out[0] = '\0';
    if (kind == BC_HL_DOORBELL || kind == BC_HL_NONE) {
        return;
    }
    const char *what = label != NULL && label[0] != '\0' ? label : (title != NULL && title[0] != '\0' ? title : NULL);
    const char *when = age != NULL ? age : "";
    if (what != NULL) {
        snprintf(out, cap, "%s - %s", what, when);
    } else if (kind == BC_HL_CLIP) {
        snprintf(out, cap, "Clip - Movement");
    } else {
        snprintf(out, cap, "Movement - %s", when);
    }
}

void bc_alert_decide(const bc_alertcfg_t *cfg, const bc_alert_in_t *in, bc_alert_out_t *out)
{
    memset(out, 0, sizeof(*out));

    /* The highlight: this camera's own seconds (0 = off); a clip alert only while its clip is young. */
    const bc_hl_kind_t hk = in->doorbell ? BC_HL_DOORBELL : BC_HL_CLIP;
    const uint32_t hs = bc_hl_plan(cfg, &in->cam_hl, hk, in->doorbell ? -1 : in->age_s);
    out->highlight = hs > 0 ? hk : BC_HL_NONE;
    out->highlight_s = hs;

    const bool fresh = in->age_s < BC_ALERT_STALE_S;       /* unknown (negative) is fresh */
    if (!fresh || !in->camera_ok) {
        return;
    }
    out->wake = in->wake_enabled;
    if (cfg->banner) {
        if (in->live_active) {
            out->strip_note = true;
        } else {
            out->banner = true;
        }
    }
    if (cfg->chime && !in->live_active && !in_quiet_window(cfg, in->minute_of_day) &&
        (in->since_chime_s < 0 || in->since_chime_s >= BC_ALERT_CHIME_GAP_S)) {
        out->chime = in->doorbell ? BC_CHIME_DINGDONG : BC_CHIME_RISING;
    }
}
