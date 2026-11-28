/* The live view screen. See ui_live.h.
 * SPDX-License-Identifier: MIT
 *
 * The strip follows spike S4's ui_strip.c (no shadow or outline that could spill out of the
 * strip, the "let LVGL finish its repaint before the first frame" step); its content is the
 * product's: name, state, countdown, notes, volume, mute, Stop. LVGL callbacks never block:
 * Stop posts to the session task, volume and mute only store a value the speaker task applies.
 *
 * A doorbell-opened session ends by itself at its limit unless the screen is touched. The touch is
 * caught by a transparent object under the strip's buttons that covers the whole screen: it has no
 * style at all, so pressing it changes nothing LVGL would redraw (the band stays the decoder's). */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "lvgl.h"

#include "alerts.h"
#include "app_fonts.h"
#include "board_display.h"
#include "live_audio.h"
#include "live_session.h"
#include "ui.h"
#include "ui_alerts.h"
#include "ui_live.h"
#include "wifi_mgr.h"

static const char *TAG = "ui_live";

#define COL_BG      0x000000
#define COL_COVER   0x101418
#define COL_STRIP   0x1C2128
#define COL_TEXT    0xE8EDF2
#define COL_DIM     0x8B949E
#define COL_ACCENT  0x58A6FF
#define COL_WARN    0xD29922
#define COL_BTN     0x30363D
#define COL_STOP    0xB62324

#define PAD         8
#define INNER_W     (LIVE_STRIP_W - 2 * PAD)   /* 144 */
#define LOCK_MS     1000
#define REPAINT_MS  500
#define VOL_STEP    10

static lv_obj_t *s_scr;
static lv_obj_t *s_cover, *s_cover_title, *s_cover_name, *s_spinner;
static lv_obj_t *s_name, *s_state, *s_count, *s_info, *s_note, *s_vol, *s_mute;
static bool s_video;                       /* the decoder owns the band (cover hidden) */

/* ---------- helpers ---------- */

static void append(char *buf, size_t cap, size_t *n, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static void append(char *buf, size_t cap, size_t *n, const char *fmt, ...)
{
    if (*n >= cap - 1) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int w = vsnprintf(buf + *n, cap - *n, fmt, ap);
    va_end(ap);
    if (w > 0) {
        *n += (size_t)w;
        if (*n > cap - 1) {
            *n = cap - 1;
        }
    }
}

static void set_text(lv_obj_t *l, const char *text)
{
    if (strcmp(lv_label_get_text(l), text) != 0) {
        lv_label_set_text(l, text);       /* only a change invalidates */
    }
}

static lv_obj_t *box(lv_obj_t *parent, int x, int y, int w, int h, uint32_t bg)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    return o;
}

static lv_obj_t *text(lv_obj_t *parent, const lv_font_t *font, uint32_t color, int x, int y, int w, int h)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_pos(l, x, y);
    lv_obj_set_size(l, w, h);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_CLIP);
    lv_label_set_text(l, "");
    return l;
}

static lv_obj_t *button(lv_obj_t *parent, int x, int y, int w, int h, uint32_t color, const char *caption,
                        lv_event_cb_t cb, void *user, lv_obj_t **label_out)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_bg_color(b, lv_color_hex(color), 0);
    lv_obj_set_style_radius(b, 8, 0);
    /* nothing may spill out of the strip, in any state */
    lv_obj_set_style_shadow_width(b, 0, LV_PART_MAIN | LV_STATE_ANY);
    lv_obj_set_style_outline_width(b, 0, LV_PART_MAIN | LV_STATE_ANY);
    lv_obj_set_style_transform_width(b, 0, LV_PART_MAIN | LV_STATE_ANY);
    lv_obj_set_style_transform_height(b, 0, LV_PART_MAIN | LV_STATE_ANY);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, user);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(COL_TEXT), 0);
    lv_label_set_text(l, caption);
    lv_obj_center(l);
    if (label_out != NULL) {
        *label_out = l;
    }
    return b;
}

static void show_volume(void)
{
    char buf[24];
    snprintf(buf, sizeof(buf), "Volume %d %%", live_audio_volume());
    set_text(s_vol, buf);
    set_text(s_mute, live_audio_muted() ? LV_SYMBOL_MUTE " Muted" : LV_SYMBOL_VOLUME_MAX " Mute");
}

/* ---------- callbacks (LVGL task): never block ---------- */

static void on_stop(lv_event_t *e)
{
    (void)e;
    live_stop();
    set_text(s_state, "Stopping...");
}

/* Any touch but Stop: someone is watching, so a doorbell session runs to the normal cap. */
static void on_touch(lv_event_t *e)
{
    (void)e;
    live_touch();
}

static void on_mute(lv_event_t *e)
{
    (void)e;
    live_touch();
    live_audio_set_muted(!live_audio_muted());
    show_volume();
}

static void on_volume(lv_event_t *e)
{
    live_touch();
    int dir = (int)(intptr_t)lv_event_get_user_data(e);
    int v = live_audio_volume() + dir * VOL_STEP;
    live_audio_set_volume(v < 0 ? 0 : (v > 100 ? 100 : v));
    if (live_audio_muted() && dir > 0) {
        live_audio_set_muted(false);      /* turning it up means "I want to hear it" */
    }
    show_volume();
}

/* ---------- build ---------- */

void ui_live_build(void)
{
    s_scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
    /* a touch on the picture must not scroll, press or otherwise repaint the screen */
    lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    /* cover over the video area until the first frame */
    s_cover = box(s_scr, 0, 0, LIVE_VIDEO_W, UI_H, COL_COVER);
    s_cover_title = lv_label_create(s_cover);
    lv_obj_set_style_text_font(s_cover_title, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(s_cover_title, lv_color_hex(COL_TEXT), 0);
    lv_label_set_text(s_cover_title, "Connecting...");
    lv_obj_align(s_cover_title, LV_ALIGN_CENTER, 0, 90);
    s_cover_name = lv_label_create(s_cover);
    lv_obj_set_style_text_font(s_cover_name, &app_font_28, 0);
    lv_obj_set_style_text_color(s_cover_name, lv_color_hex(COL_DIM), 0);
    lv_label_set_text(s_cover_name, "");
    lv_obj_align(s_cover_name, LV_ALIGN_CENTER, 0, 140);

    /* the touch catcher: whole screen, above the cover, below the strip's buttons; no style, so a
     * press never invalidates anything (lv_obj state changes without a style difference do not) */
    lv_obj_t *touch = lv_obj_create(s_scr);
    lv_obj_remove_style_all(touch);
    lv_obj_set_pos(touch, 0, 0);
    lv_obj_set_size(touch, UI_W, UI_H);
    lv_obj_remove_flag(touch, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICK_FOCUSABLE | LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_flag(touch, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(touch, on_touch, LV_EVENT_PRESSED, NULL);

    /* the control strip: x 1120..1279 = panel rows 0..159 */
    lv_obj_t *strip = box(s_scr, LIVE_VIDEO_W, 0, LIVE_STRIP_W, UI_H, COL_STRIP);
    s_name = text(strip, &app_font_20, COL_TEXT, PAD, 12, INNER_W, 52);
    lv_label_set_long_mode(s_name, LV_LABEL_LONG_MODE_DOTS);
    s_state = text(strip, &lv_font_montserrat_16, COL_ACCENT, PAD, 72, INNER_W, 44);
    lv_label_set_long_mode(s_state, LV_LABEL_LONG_MODE_WRAP);
    s_count = text(strip, &lv_font_montserrat_28, COL_TEXT, PAD, 120, INNER_W, 36);
    s_info = text(strip, &lv_font_montserrat_14, COL_DIM, PAD, 168, INNER_W, 280);
    lv_label_set_long_mode(s_info, LV_LABEL_LONG_MODE_WRAP);

    /* an alert that arrives during live view: one wrapped line here instead of the banner */
    s_note = text(strip, &app_font_16, COL_WARN, PAD, 372, INNER_W, 84);
    lv_label_set_long_mode(s_note, LV_LABEL_LONG_MODE_DOTS);

    s_vol = text(strip, &lv_font_montserrat_16, COL_TEXT, PAD, 462, INNER_W, 24);
    button(strip, PAD, 492, 68, 64, COL_BTN, LV_SYMBOL_MINUS, on_volume, (void *)(intptr_t)-1, NULL);
    button(strip, PAD + 76, 492, 68, 64, COL_BTN, LV_SYMBOL_PLUS, on_volume, (void *)(intptr_t)1, NULL);
    button(strip, PAD, 568, INNER_W, 64, COL_BTN, "", on_mute, NULL, &s_mute);
    button(strip, PAD, 676, INNER_W, 108, COL_STOP, LV_SYMBOL_STOP " Stop", on_stop, NULL, NULL);
    show_volume();
}

bool ui_live_showing(void)
{
    return s_scr != NULL && lv_screen_active() == s_scr;
}

/* ---------- the session's steps (other tasks: take the lock) ---------- */

void ui_live_enter(const char *name)
{
    if (s_scr == NULL || !board_display_lock(LOCK_MS)) {
        return;
    }
    s_video = false;
    lv_obj_remove_flag(s_cover, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(s_cover_title, "Connecting...");
    lv_label_set_text(s_cover_name, name != NULL ? name : "");
    lv_label_set_text(s_name, name != NULL ? name : "");
    lv_label_set_text(s_state, "Connecting...");
    lv_label_set_text(s_count, "");
    lv_label_set_text(s_info, "");
    lv_label_set_text(s_note, "");
    ui_alerts_banner_hide();              /* the top layer would draw into the video band */
    if (s_spinner == NULL) {
        s_spinner = lv_spinner_create(s_cover);
        lv_obj_set_size(s_spinner, 96, 96);
        lv_obj_align(s_spinner, LV_ALIGN_CENTER, 0, -40);
        lv_spinner_set_anim_params(s_spinner, 1200, 240);
    }
    show_volume();
    lv_screen_load(s_scr);
    board_display_unlock();
}

void ui_live_video_begin(void)
{
    if (s_scr == NULL || !board_display_lock(LOCK_MS)) {
        ESP_LOGW(TAG, "display lock busy: the cover may flash over the first frames");
        return;
    }
    bool was = s_video;
    uint32_t mark = board_display_refresh_count();
    if (!was) {
        s_video = true;
        if (s_spinner != NULL) {
            lv_obj_delete(s_spinner);     /* its animation must not draw into the band */
            s_spinner = NULL;
        }
        lv_obj_add_flag(s_cover, LV_OBJ_FLAG_HIDDEN);
    }
    board_display_unlock();
    if (!was) {
        /* Let the LVGL task finish this repaint, so it has nothing left to draw in the band. */
        if (!board_display_wait_refresh(mark, REPAINT_MS)) {
            ESP_LOGW(TAG, "LVGL did not finish the repaint within %d ms", REPAINT_MS);
        }
        board_display_wait_flush_idle(100);
    }
}

void ui_live_leave(const char *msg)
{
    if (s_scr == NULL) {
        return;
    }
    if (board_display_lock(LOCK_MS)) {
        s_video = false;
        if (s_spinner != NULL) {
            lv_obj_delete(s_spinner);
            s_spinner = NULL;
        }
        lv_obj_remove_flag(s_cover, LV_OBJ_FLAG_HIDDEN);
        lv_obj_t *summary = ui_summary_screen();
        if (summary != NULL && lv_screen_active() == s_scr) {
            lv_screen_load(summary);      /* a full repaint over the last frame */
        }
        board_display_unlock();
    }
    if (msg != NULL && msg[0] != '\0') {
        ui_toast(msg, 6000);
    }
}

/* ---------- the 1 s refresh (LVGL task) ---------- */

bool ui_live_refresh(lv_obj_t *scr)
{
    if (s_scr == NULL || scr != s_scr) {
        return false;
    }
    live_status_t st;
    live_get_status(&st);
    const char *state = "";
    switch (st.state) {
    case LIVE_REQUESTING:
    case LIVE_CONNECTING:
        state = "Connecting...";
        break;
    case LIVE_STARTING:
        state = "Waking the camera...";
        break;
    case LIVE_STREAMING:
        state = "Live";
        break;
    case LIVE_STOPPING:
        state = "Stopping...";
        break;
    default:
        break;
    }
    set_text(s_state, state);
    if (!s_video) {
        set_text(s_cover_title, state);   /* the cover is still LVGL's */
    }

    char buf[160];
    if (st.remaining_s >= 0) {
        snprintf(buf, sizeof(buf), "%d:%02d", (int)(st.remaining_s / 60), (int)(st.remaining_s % 60));
    } else {
        buf[0] = '\0';
    }
    set_text(s_count, buf);

    size_t n = 0;
    buf[0] = '\0';
    if (st.doorbell) {
        /* two short lines: the strip is 144 px wide and the countdown above shows the time left */
        append(buf, sizeof(buf), &n, "Doorbell: %u s\nTouch to keep it\n", (unsigned)st.doorbell_s);
    }
    if (st.reduced) {
        int rssi = 0;
        if (wifi_mgr_rssi(&rssi)) {
            append(buf, sizeof(buf), &n, "Picture reduced\n(weak link, %d dBm)\n", rssi);
        } else {
            append(buf, sizeof(buf), &n, "Picture reduced\n(weak link)\n");
        }
    }
    if (st.state == LIVE_STARTING || st.state == LIVE_STREAMING) {
        const char *snd = !live_audio_ready() ? "No speaker" :
                          !st.audio_up        ? "No sound from the hub" :
                          !st.audio_heard     ? "Sound: none yet" :
                          live_audio_muted()  ? "Sound muted" : "";
        if (snd[0] != '\0') {
            append(buf, sizeof(buf), &n, "%s\n", snd);
        }
    }
    if (st.state == LIVE_STREAMING) {
        append(buf, sizeof(buf), &n, "%u.%u fps\n%u kbit/s\nq %u, max %u fps", (unsigned)(st.shown_fps10 / 10),
               (unsigned)(st.shown_fps10 % 10), (unsigned)st.kbit_s, st.q, st.fps);
    }
    set_text(s_info, buf);
    char note[BC_TITLE_MAX + 16];
    set_text(s_note, alerts_strip_note(note, sizeof(note)) ? note : "");
    show_volume();
    return true;
}
