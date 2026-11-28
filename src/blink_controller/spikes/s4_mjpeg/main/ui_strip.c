/* SPDX-License-Identifier: MIT
 *
 * Spike S4: the LVGL side of the live screen (technical_approach_v01.md 3.8).
 *
 * The landscape screen is 1280 x 800. LVGL owns the 160 px strip on the right
 * (x 1120..1279 = panel rows 0..159 at rotation 90); the decoder owns the rest.
 * Everything LVGL draws while a stream runs is a child of the strip, so no
 * invalidated area ever reaches into the video band. The strip carries a spinner
 * and a bouncing block that never stop: with the stream running they keep the PPA
 * rotation and the panel's 2D-DMA copy busy next to the JPEG decoder, which is the
 * contention the soak test is about, and their step times give the "ui" pause
 * figure in the report.
 *
 * LVGL rule kept from bedside_clock: callbacks never block (they post to the control
 * task) and other tasks take the display lock with a timeout.
 */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "lvgl.h"
#include "sdkconfig.h"

#include "app.h"
#include "board_display.h"
#include "stats.h"
#include "ui_strip.h"
#include "video_sink.h"

static const char *TAG = "ui";

#define STRIP_X      LAND_VIDEO_W
#define BTN_W        148
#define BTN_H        50
#define STRINGIFY_(x) #x
#define STRINGIFY(x)  STRINGIFY_(x)

static lv_obj_t *s_idle;        /* covers the video area when no stream runs */
static lv_obj_t *s_idle_label;
static lv_obj_t *s_state;
static lv_obj_t *s_stats;
static lv_obj_t *s_btn_run_label;
static lv_obj_t *s_btn_q_label;
static lv_obj_t *s_btn_fps_label;
static lv_obj_t *s_btn_page_label;
static int s_page;
static bool s_video_active;

static void set_text_if_changed(lv_obj_t *label, const char *text)
{
    if (strcmp(lv_label_get_text(label), text) != 0) {
        lv_label_set_text(label, text);
    }
}

/* ---------- callbacks (LVGL task): post and return ---------- */

static void on_run(lv_event_t *e)
{
    (void)e;
    app_post(APP_EV_TOGGLE, 0, 0);
}

static void on_quality(lv_event_t *e)
{
    (void)e;
    app_post(APP_EV_CYCLE_Q, 0, 0);
}

static void on_fps(lv_event_t *e)
{
    (void)e;
    app_post(APP_EV_CYCLE_FPS, 0, 0);
}

static void on_page(lv_event_t *e)
{
    (void)e;
    app_post(APP_EV_STATS_PAGE, 0, 0);
}

static void on_reset(lv_event_t *e)
{
    (void)e;
    app_post(APP_EV_RESET_STATS, 0, 0);
}

static void anim_x_cb(void *obj, int32_t v)
{
    lv_obj_set_x(obj, v);
    stats_ui_beat();   /* one call per animation step = the UI heartbeat */
}

static lv_obj_t *make_button(lv_obj_t *parent, int y, const char *text, lv_event_cb_t cb,
                             lv_obj_t **label_out)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, BTN_W, BTN_H);
    lv_obj_set_pos(btn, 0, y);
    lv_obj_set_style_radius(btn, 6, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);   /* nothing may spill out of the strip */
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *label = lv_label_create(btn);
    lv_obj_set_style_text_font(label, &lv_font_montserrat_20, 0);
    lv_label_set_text(label, text);
    lv_obj_center(label);
    if (label_out != NULL) {
        *label_out = label;
    }
    return btn;
}

void ui_strip_create(void)
{
    if (!lvgl_port_lock(0)) {
        return;
    }
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    /* idle cover over the video area */
    s_idle = lv_obj_create(scr);
    lv_obj_remove_style_all(s_idle);
    lv_obj_set_pos(s_idle, 0, 0);
    lv_obj_set_size(s_idle, LAND_VIDEO_W, LAND_H);
    lv_obj_set_style_bg_color(s_idle, lv_color_hex(0x101820), 0);
    lv_obj_set_style_bg_opa(s_idle, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_idle, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    s_idle_label = lv_label_create(s_idle);
    lv_obj_set_style_text_font(s_idle_label, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(s_idle_label, lv_color_hex(0xC0D0E0), 0);
    lv_obj_set_style_text_align(s_idle_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_idle_label, "S4: JPEG into the rotated panel\n\nstarting...");
    lv_obj_center(s_idle_label);

    /* control strip */
    lv_obj_t *strip = lv_obj_create(scr);
    lv_obj_remove_style_all(strip);
    lv_obj_set_pos(strip, STRIP_X, 0);
    lv_obj_set_size(strip, LAND_STRIP_W, LAND_H);
    lv_obj_set_style_bg_color(strip, lv_color_hex(0x202428), 0);
    lv_obj_set_style_bg_opa(strip, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(strip, 6, 0);
    lv_obj_remove_flag(strip, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(strip);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(title, lv_color_white(), 0);
    lv_label_set_text(title, "S4 MJPEG");
    lv_obj_set_pos(title, 0, 0);

    /* the animation that must never stop: a spinner and a block that runs to and fro */
    lv_obj_t *spin = lv_spinner_create(strip);
    lv_obj_set_size(spin, 44, 44);
    lv_obj_set_pos(spin, 100, 0);
    lv_obj_set_style_arc_width(spin, 6, LV_PART_MAIN);
    lv_obj_set_style_arc_width(spin, 6, LV_PART_INDICATOR);
    lv_spinner_set_anim_params(spin, 1200, 200);

    lv_obj_t *track = lv_obj_create(strip);
    lv_obj_remove_style_all(track);
    lv_obj_set_pos(track, 0, 50);
    lv_obj_set_size(track, BTN_W, 22);
    lv_obj_set_style_bg_color(track, lv_color_hex(0x101010), 0);
    lv_obj_set_style_bg_opa(track, LV_OPA_COVER, 0);
    lv_obj_remove_flag(track, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *dot = lv_obj_create(track);
    lv_obj_remove_style_all(dot);
    lv_obj_set_size(dot, 28, 22);
    lv_obj_set_style_bg_color(dot, lv_color_hex(0x00C8FF), 0);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, dot);
    lv_anim_set_exec_cb(&a, anim_x_cb);
    lv_anim_set_values(&a, 0, BTN_W - 28);
    lv_anim_set_duration(&a, 900);
    lv_anim_set_reverse_duration(&a, 900);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_start(&a);

    s_state = lv_label_create(strip);
    lv_obj_set_style_text_font(s_state, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_state, lv_color_hex(0xFFE060), 0);
    lv_obj_set_width(s_state, BTN_W);
    lv_label_set_long_mode(s_state, LV_LABEL_LONG_MODE_CLIP);
    lv_label_set_text(s_state, "BOOT");
    lv_obj_set_pos(s_state, 0, 78);

    make_button(strip, 150, "Start", on_run, &s_btn_run_label);
    make_button(strip, 208, "Q 60", on_quality, &s_btn_q_label);
    make_button(strip, 266, "15 fps", on_fps, &s_btn_fps_label);
    make_button(strip, 324, "Last " STRINGIFY(CONFIG_S4_REPORT_PERIOD_S) " s", on_page, &s_btn_page_label);
    make_button(strip, 382, "Reset", on_reset, NULL);

    s_stats = lv_label_create(strip);
    lv_obj_set_style_text_font(s_stats, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_stats, lv_color_hex(0xE0E0E0), 0);
    lv_obj_set_width(s_stats, BTN_W);
    lv_label_set_long_mode(s_stats, LV_LABEL_LONG_MODE_CLIP);
    lv_label_set_text(s_stats, "");
    lv_obj_set_pos(s_stats, 0, 442);

    lvgl_port_unlock();
    ESP_LOGI(TAG, "strip at x %d..%d, video area 0..%d", STRIP_X, LAND_W - 1, LAND_VIDEO_W - 1);
}

void ui_video_begin(void)
{
    if (!lvgl_port_lock(1000)) {
        ESP_LOGW(TAG, "display lock busy: the idle text may flash over the first frames");
        return;
    }
    bool was_active = s_video_active;
    uint32_t mark = board_display_refresh_count();
    if (!was_active) {
        s_video_active = true;
        lv_obj_add_flag(s_idle, LV_OBJ_FLAG_HIDDEN);
    }
    lvgl_port_unlock();
    if (!was_active) {
        /* Let the LVGL task finish this repaint, so that it has nothing left to draw in
         * the band when the first frame arrives. (esphome-p4-mjpeg-video does the same
         * with lv_refr_now(); here the LVGL task does the drawing, on its own stack.) */
        if (!board_display_wait_refresh(mark, 500)) {
            ESP_LOGW(TAG, "LVGL did not finish the repaint within 500 ms");
        }
        board_display_wait_flush_idle(100);
    }
}

void ui_video_end(void)
{
    if (!lvgl_port_lock(1000)) {
        return;
    }
    if (s_video_active) {
        s_video_active = false;
        lv_obj_remove_flag(s_idle, LV_OBJ_FLAG_HIDDEN);
        lv_obj_invalidate(lv_screen_active());   /* full repaint over the last video frame */
    }
    lvgl_port_unlock();
}

void ui_strip_next_page(void)
{
    s_page = (s_page + 1) % 2;
    ui_strip_refresh(false);
}

void ui_strip_update_controls(int quality, int fps, bool running)
{
    if (!lvgl_port_lock(300)) {
        return;
    }
    char buf[24];
    set_text_if_changed(s_btn_run_label, running ? "Stop" : "Start");
    snprintf(buf, sizeof(buf), "Q %d", quality);
    set_text_if_changed(s_btn_q_label, buf);
    snprintf(buf, sizeof(buf), "%d fps", fps);
    set_text_if_changed(s_btn_fps_label, buf);
    lvgl_port_unlock();
    ui_strip_refresh(false);
}

void ui_strip_refresh(bool ui_stalled)
{
    if (ui_stalled) {
        return;   /* the LVGL task holds the lock and is not coming back: do not queue up behind it */
    }
    stats_snapshot_t s;
    stats_latest(&s);
    sink_counters_t sc;
    video_sink_counters(&sc);
    s4_settings_t cfg;
    settings_get(&cfg);
    char ip[16];
    net_wifi_ip(ip, sizeof(ip));

    char state[96];
    snprintf(state, sizeof(state), "%s\n%s\n%s%s%s", app_state_name(), ip,
             video_sink_mode_name(video_sink_mode()), video_sink_arbiter() ? " +arb" : "",
             video_sink_vsync() ? " +vs" : "");

    const stats_view_t *v = s_page == 0 ? &s.win : &s.tot;
    char txt[400];
    snprintf(txt, sizeof(txt),
             "fps   %.1f\n"
             "p95   %" PRIu32 " ms\n"
             "max   %" PRIu32 " ms\n"
             "dec   %.1f ms\n"
             "d95   %.1f ms\n"
             "size  %.0f KB\n"
             "lag   %" PRIu32 "/%" PRIu32 "\n"
             "drop  %" PRIu32 "\n"
             "tmo   %" PRIu32 " err %" PRIu32 "\n"
             "gap   %" PRIu32 "\n"
             "int   %" PRIu32 " k\n"
             "min   %" PRIu32 " k\n"
             "ui    %" PRIu32 " ms\n"
             "ppa   %" PRIu32 "\n"
             "panel %.1f Hz\n"
             "rssi  %d\n"
             "frames %" PRIu32,
             v->fps, v->ivl_p95_ms, v->ivl_max_ms, v->dec_avg_ms, v->dec_p95_ms, v->kb_per_frame,
             v->lag_avg_ms, v->lag_max_ms,
             v->cnt[ST_DROP_NOBUF] + v->cnt[ST_DROP_BAD] + v->cnt[ST_NOT_SHOWN],
             v->cnt[ST_DEC_TIMEOUT], v->cnt[ST_DEC_ERR], v->cnt[ST_SEQ_GAP],
             s.int_free / 1024, s.int_min / 1024,
             s_page == 0 ? s.ui_gap_win_ms : s.ui_gap_max_ms, stats_log_hits(0), s.panel_hz, s.rssi,
             s.tot.frames);

    char idle[320];
    snprintf(idle, sizeof(idle),
             "S4: JPEG into the rotated panel\n\n"
             "Wi-Fi: %s%s%s\n"
             "PC: %s%s%u\n\n"
             "Serial console (115200): help\n"
             "wifi <ssid> <password>    host <pc-ip>[:port]\n"
             "then press Start",
             cfg.ssid[0] ? cfg.ssid : "not set", net_wifi_is_up() ? "  " : "  (not connected)",
             net_wifi_is_up() ? ip : "",
             cfg.host[0] ? cfg.host : "not set", cfg.host[0] ? ":" : " ", cfg.port);

    if (!lvgl_port_lock(200)) {
        return;
    }
    set_text_if_changed(s_state, state);
    set_text_if_changed(s_stats, txt);
    set_text_if_changed(s_btn_page_label,
                        s_page == 0 ? "Last " STRINGIFY(CONFIG_S4_REPORT_PERIOD_S) " s" : "Totals");
    if (!s_video_active) {
        /* never touch anything in the video area while the decoder owns it */
        set_text_if_changed(s_idle_label, idle);
    }
    lvgl_port_unlock();
}
