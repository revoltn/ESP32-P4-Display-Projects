/* The display's screens. See ui.h.
 * SPDX-License-Identifier: MIT
 *
 * LVGL rule inherited from bedside_clock (technical approach 3.7): callbacks never block; work
 * goes to the worker; other tasks take the display lock with a timeout. Everything here runs
 * in the LVGL task except ui_init() and the two stills.c entry points (lock held). */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_timer.h"
#include "lvgl.h"
#include "lvgl_private.h"   /* lv_image_cache_drop(): a tile's picture changes behind the same descriptor */
#include "sdkconfig.h"

#include "alerts.h"
#include "app.h"
#include "app_fonts.h"
#include "board_display.h"
#include "clip_scan.h"
#include "clip_upload.h"
#include "clock_sync.h"
#include "evlog.h"
#include "hub_events.h"
#include "live_audio.h"
#include "live_session.h"
#include "live_video.h"
#include "media_jpeg.h"
#include "sd_card.h"
#include "sd_gate.h"
#include "settings.h"
#include "stills.h"
#include "ui.h"
#include "ui_alerts.h"
#include "ui_live.h"
#include "usb_drive.h"
#include "wifi_mgr.h"

#define COL_BG      0x101418
#define COL_TILE    0x1C2128
#define COL_BAR     0x0B0E11
#define COL_TEXT    0xE8EDF2
#define COL_DIM     0x8B949E
#define COL_WARN    0xD29922
#define COL_BTN     0x30363D
#define COL_ACCENT  0x58A6FF
#define COL_TOAST   0x22272E
#define COL_OK      0x3FB950
#define COL_BAD     0xF85149
#define COL_UNLIT   0x30363D

/* Wi-Fi strength in the summary bar: four rising bars, as bedside_clock's clock face. */
#define WIFI_BARS   4
#define WIFI_BAR_W  7
#define WIFI_BAR_GAP 4
#define WIFI_BOX_H  28

#define TILE_W      640
#define TILE_H      360
#define BAR_H       80
#define OVERLAY_H   48
#define TITLE_H     64

#define BRIGHT_DAY   80
#define BRIGHT_NIGHT 10
#define BRIGHT_WAKE_NIGHT 40     /* an alert inside the sleep window: not the full day level */
#define WAKE_MS      60000

_Static_assert(2 * TILE_H + BAR_H == UI_H && 2 * TILE_W == UI_W, "2x2 tiles of 640x360 plus an 80 px bar");

typedef struct {
    lv_obj_t      *box;
    lv_obj_t      *img;
    lv_obj_t      *placeholder;
    lv_obj_t      *placeholder_text;
    lv_obj_t      *name;
    lv_obj_t      *info;
    lv_image_dsc_t dsc;
    const uint8_t *shown;
} ui_tile_t;

static bool s_safe_mode;
static lv_obj_t *s_scr_summary, *s_scr_status, *s_scr_diag;
static ui_tile_t s_tiles[BC_TILES_MAX];
static lv_obj_t *s_bar_usb, *s_bar_left;
static lv_obj_t *s_bar_wifi, *s_bar_wifi_bars[WIFI_BARS], *s_bar_dbm, *s_bar_hub, *s_bar_clock;
static lv_obj_t *s_status_left, *s_status_journal, *s_status_banner;
static lv_obj_t *s_diag_left, *s_diag_right;
static uint32_t s_layout_seen = UINT32_MAX;
static lv_obj_t *s_toast, *s_toast_text;
static int64_t s_toast_until_ms;
static int64_t s_last_touch_ms;
static int s_brightness = -1;
static EXT_RAM_BSS_ATTR char s_buf[2048];
static size_t s_len;

/* ---------- text assembly (LVGL task only) ---------- */

static void buf_reset(void)
{
    s_len = 0;
    s_buf[0] = '\0';
}

static void buf_add(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void buf_add(const char *fmt, ...)
{
    if (s_len >= sizeof(s_buf) - 1) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int w = vsnprintf(s_buf + s_len, sizeof(s_buf) - s_len, fmt, ap);
    va_end(ap);
    if (w > 0) {
        s_len += (size_t)w;
        if (s_len > sizeof(s_buf) - 1) {
            s_len = sizeof(s_buf) - 1;
        }
    }
}

/* ---------- small builders ---------- */

static lv_obj_t *plain_box(lv_obj_t *parent, int x, int y, int w, int h, uint32_t bg)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_radius(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font, uint32_t color, const char *text)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_label_set_text(l, text);
    return l;
}

static lv_obj_t *new_screen(void)
{
    lv_obj_t *s = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s, LV_OBJ_FLAG_SCROLLABLE);
    return s;
}

static lv_obj_t *button(lv_obj_t *parent, const char *text, int x, int w, lv_event_cb_t cb)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_pos(b, x, 8);
    lv_obj_set_size(b, w, TITLE_H - 16);
    lv_obj_set_style_bg_color(b, lv_color_hex(COL_BTN), 0);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *l = label(b, &lv_font_montserrat_20, COL_TEXT, text);
    lv_obj_center(l);
    return b;
}

static lv_obj_t *title_bar(lv_obj_t *scr, const char *title)
{
    lv_obj_t *bar = plain_box(scr, 0, 0, UI_W, TITLE_H, COL_BAR);
    lv_obj_t *t = label(bar, &lv_font_montserrat_28, COL_TEXT, title);
    lv_obj_align(t, LV_ALIGN_LEFT_MID, 20, 0);
    return bar;
}

static lv_obj_t *wrap_label(lv_obj_t *scr, const lv_font_t *font, uint32_t color, int x, int y, int w)
{
    lv_obj_t *l = label(scr, font, color, "");
    lv_obj_set_pos(l, x, y);
    lv_obj_set_width(l, w);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_WRAP);
    return l;
}

/* ---------- navigation ---------- */

static void go_summary(lv_event_t *e)
{
    (void)e;
    lv_screen_load(s_scr_summary);
}

static void go_status(lv_event_t *e)
{
    (void)e;
    lv_screen_load(s_scr_status);
}

static void go_diag(lv_event_t *e)
{
    (void)e;
    lv_screen_load(s_scr_diag);
}

/* ---------- formatting ---------- */

static void fmt_when(char *out, size_t cap, uint64_t epoch)
{
    if (epoch == 0 || !clock_sync_time_valid()) {
        snprintf(out, cap, "-");
        return;
    }
    time_t now = time(NULL);
    int64_t ago = (int64_t)now - (int64_t)epoch;
    if (ago >= 0 && ago < 60) {
        snprintf(out, cap, "just now");
        return;
    }
    if (ago >= 0 && ago < 3600) {
        snprintf(out, cap, "%d min ago", (int)(ago / 60));
        return;
    }
    time_t t = (time_t)epoch;
    struct tm tm, tn;
    clock_sync_localtime(&t, &tm);
    clock_sync_localtime(&now, &tn);
    if (tm.tm_year == tn.tm_year && tm.tm_yday == tn.tm_yday) {
        strftime(out, cap, "%H:%M", &tm);
    } else {
        strftime(out, cap, "%d %b %H:%M", &tm);
    }
}

static const char *usb_word(void)
{
    usb_drive_status_t u;
    usb_drive_get_status(&u);
    if (!u.started) {
        return "USB off";
    }
    return u.configured ? (u.high_speed ? "Sync Module attached" : "attached (not high speed)") : "no host";
}

static const char *host_word(bc_host_state_t h)
{
    return h == BC_HOST_ABSENT ? "absent" : (h == BC_HOST_WRITING ? "writing" : "idle");
}

/* ---------- summary ---------- */

static void tile_set_picture(ui_tile_t *t, const stills_tile_t *st)
{
    if (!st->used || st->pixels == NULL) {
        if (t->shown != NULL) {
            lv_image_cache_drop(&t->dsc);
            lv_obj_add_flag(t->img, LV_OBJ_FLAG_HIDDEN);
            t->shown = NULL;
        }
        lv_obj_remove_flag(t->placeholder, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_image_cache_drop(&t->dsc);
    memset(&t->dsc, 0, sizeof(t->dsc));
    t->dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    t->dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    t->dsc.header.w = st->w;
    t->dsc.header.h = st->h;
    t->dsc.header.stride = st->stride_bytes;
    t->dsc.data_size = st->stride_bytes * st->h;
    t->dsc.data = st->pixels;
    lv_image_set_src(t->img, &t->dsc);
    lv_obj_center(t->img);
    lv_obj_remove_flag(t->img, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(t->placeholder, LV_OBJ_FLAG_HIDDEN);
    lv_obj_invalidate(t->img);
    t->shown = st->pixels;
}

static void tile_set_text(ui_tile_t *t, const stills_tile_t *st)
{
    if (!st->used) {
        lv_label_set_text(t->name, "");
        lv_label_set_text(t->info, "");
        lv_label_set_text(t->placeholder_text, "");
        return;
    }
    lv_label_set_text(t->name, st->name);
    char when[24], info[64];
    fmt_when(when, sizeof(when), st->last_motion);
    snprintf(info, sizeof(info), "%s%s%s", st->last_motion ? when : "no motion yet",
             st->online == 0 ? "  offline" : "", st->battery_low == 1 ? "  battery low" : "");
    lv_label_set_text(t->info, info);
    lv_label_set_text(t->placeholder_text, st->have_still ? "loading still..." : "no still yet");
}

void ui_summary_tile_image(unsigned i)
{
    if (i >= BC_TILES_MAX || s_scr_summary == NULL) {
        return;
    }
    stills_tile_t st[BC_TILES_MAX];
    stills_get_tiles(st, NULL);
    tile_set_picture(&s_tiles[i], &st[i]);
}

void ui_summary_relayout(void)
{
    if (s_scr_summary == NULL) {
        return;
    }
    stills_tile_t st[BC_TILES_MAX];
    uint32_t layout = 0;
    stills_get_tiles(st, &layout);
    for (unsigned i = 0; i < BC_TILES_MAX; i++) {
        tile_set_picture(&s_tiles[i], &st[i]);
        tile_set_text(&s_tiles[i], &st[i]);
    }
    s_layout_seen = layout;
}

/* A tap on a tile opens live view of its camera (milestone M3). LVGL task: never blocks. */
static void tile_clicked(lv_event_t *e)
{
    unsigned i = (unsigned)(uintptr_t)lv_event_get_user_data(e);
    stills_tile_t st[BC_TILES_MAX];
    stills_get_tiles(st, NULL);
    if (i >= BC_TILES_MAX || !st[i].used) {
        return;
    }
    ui_alerts_tile_tapped(st[i].id);              /* a tap ends the tile's highlight */
    const char *why = NULL;
    if (!live_open(st[i].id, st[i].name, &why) && why != NULL) {
        ui_toast(why, 4000);
    }
}

static void build_summary(void)
{
    s_scr_summary = new_screen();
    for (unsigned i = 0; i < BC_TILES_MAX; i++) {
        ui_tile_t *t = &s_tiles[i];
        int x = (int)(i % 2) * TILE_W;
        int y = (int)(i / 2) * TILE_H;
        t->box = plain_box(s_scr_summary, x, y, TILE_W, TILE_H, COL_TILE);
        lv_obj_set_style_border_width(t->box, 1, 0);
        lv_obj_set_style_border_color(t->box, lv_color_hex(COL_BG), 0);
        /* the whole tile is the touch target; a pressed tile gets an accent frame over its picture */
        lv_obj_add_flag(t->box, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_border_post(t->box, true, 0);
        lv_obj_set_style_border_width(t->box, 4, LV_STATE_PRESSED);
        lv_obj_set_style_border_color(t->box, lv_color_hex(COL_ACCENT), LV_STATE_PRESSED);
        lv_obj_add_event_cb(t->box, tile_clicked, LV_EVENT_CLICKED, (void *)(uintptr_t)i);

        t->img = lv_image_create(t->box);
        lv_obj_remove_flag(t->img, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(t->img, LV_OBJ_FLAG_HIDDEN);

        t->placeholder = plain_box(t->box, 0, 0, TILE_W, TILE_H - OVERLAY_H, COL_TILE);
        lv_obj_remove_flag(t->placeholder, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_opa(t->placeholder, LV_OPA_TRANSP, 0);
        t->placeholder_text = label(t->placeholder, &lv_font_montserrat_20, COL_DIM, "");
        lv_obj_center(t->placeholder_text);

        lv_obj_t *ov = plain_box(t->box, 0, TILE_H - OVERLAY_H, TILE_W, OVERLAY_H, 0x000000);
        lv_obj_remove_flag(ov, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_opa(ov, LV_OPA_60, 0);
        t->name = label(ov, &app_font_20, COL_TEXT, "");
        lv_label_set_long_mode(t->name, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_width(t->name, 380);
        lv_obj_align(t->name, LV_ALIGN_LEFT_MID, 14, 0);
        t->info = label(ov, &lv_font_montserrat_16, COL_DIM, "");
        lv_obj_align(t->info, LV_ALIGN_RIGHT_MID, -14, 0);
        ui_alerts_build_tile(t->box, i);         /* last: the highlight draws over everything above */
    }
    lv_obj_t *bar = plain_box(s_scr_summary, 0, UI_H - BAR_H, UI_W, BAR_H, COL_BAR);
    lv_obj_add_flag(bar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(bar, go_status, LV_EVENT_CLICKED, NULL);
    /* left: USB icon (green = the Sync Module is attached) and the drive / queue words */
    s_bar_usb = label(bar, &lv_font_montserrat_28, COL_DIM, LV_SYMBOL_USB);
    lv_obj_align(s_bar_usb, LV_ALIGN_LEFT_MID, 20, 0);
    s_bar_left = label(bar, &lv_font_montserrat_20, COL_TEXT, "");
    lv_obj_align(s_bar_left, LV_ALIGN_LEFT_MID, 64, 0);

    /* right: Wi-Fi word + strength bars + dBm, hub, clock; a non-clickable row, so a tap
     * anywhere on the bar still opens Status */
    lv_obj_t *row = lv_obj_create(bar);
    lv_obj_remove_style_all(row);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(row, LV_SIZE_CONTENT, BAR_H);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 12, 0);
    lv_obj_align(row, LV_ALIGN_RIGHT_MID, -20, 0);
    s_bar_wifi = label(row, &lv_font_montserrat_20, COL_TEXT, LV_SYMBOL_WIFI " Wi-Fi");
    lv_obj_t *box = lv_obj_create(row);
    lv_obj_remove_style_all(box);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(box, WIFI_BARS * WIFI_BAR_W + (WIFI_BARS - 1) * WIFI_BAR_GAP, WIFI_BOX_H);
    for (int i = 0; i < WIFI_BARS; i++) {
        lv_obj_t *b = lv_obj_create(box);
        lv_obj_remove_style_all(b);
        lv_obj_remove_flag(b, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(b, WIFI_BAR_W, WIFI_BOX_H - (WIFI_BARS - 1 - i) * 6);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(COL_UNLIT), 0);
        lv_obj_set_style_radius(b, 2, 0);
        lv_obj_align(b, LV_ALIGN_BOTTOM_LEFT, i * (WIFI_BAR_W + WIFI_BAR_GAP), 0);
        s_bar_wifi_bars[i] = b;
    }
    s_bar_dbm = label(row, &lv_font_montserrat_16, COL_DIM, "");
    s_bar_hub = label(row, &lv_font_montserrat_20, COL_TEXT, "");
    lv_obj_set_style_margin_left(s_bar_hub, 14, 0);
    s_bar_clock = label(row, &lv_font_montserrat_20, COL_TEXT, "");
    lv_obj_set_style_margin_left(s_bar_clock, 14, 0);
    label(row, &lv_font_montserrat_20, COL_DIM, LV_SYMBOL_RIGHT);

    /* Short messages (live view starting or refused, how a session ended): on the summary
     * screen only, never on the live screen, so they cannot draw into the video band. */
    s_toast = plain_box(s_scr_summary, 0, 0, 900, 72, COL_TOAST);
    lv_obj_set_style_radius(s_toast, 12, 0);
    lv_obj_set_style_border_width(s_toast, 2, 0);
    lv_obj_set_style_border_color(s_toast, lv_color_hex(COL_ACCENT), 0);
    lv_obj_align(s_toast, LV_ALIGN_BOTTOM_MID, 0, -(BAR_H + 24));
    lv_obj_remove_flag(s_toast, LV_OBJ_FLAG_CLICKABLE);
    s_toast_text = label(s_toast, &app_font_20, COL_TEXT, "");
    lv_obj_set_width(s_toast_text, 860);
    lv_label_set_long_mode(s_toast_text, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_align(s_toast_text, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(s_toast_text);
    lv_obj_add_flag(s_toast, LV_OBJ_FLAG_HIDDEN);
}

lv_obj_t *ui_summary_screen(void)
{
    return s_scr_summary;
}

void ui_toast(const char *text, uint32_t ms)
{
    if (s_toast == NULL || !board_display_lock(500)) {
        return;
    }
    if (text == NULL || text[0] == '\0' || ms == 0) {
        lv_obj_add_flag(s_toast, LV_OBJ_FLAG_HIDDEN);
        s_toast_until_ms = 0;
    } else {
        lv_label_set_text(s_toast_text, text);
        lv_obj_remove_flag(s_toast, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_toast);
        s_toast_until_ms = (int64_t)app_now_ms() + ms;
    }
    board_display_unlock();
}

static void refresh_summary(void)
{
    stills_tile_t st[BC_TILES_MAX];
    uint32_t layout = 0;
    stills_get_tiles(st, &layout);
    if (layout != s_layout_seen) {
        ui_summary_relayout();
    } else {
        for (unsigned i = 0; i < BC_TILES_MAX; i++) {
            tile_set_text(&s_tiles[i], &st[i]);
        }
    }

    clip_scan_status_t cs;
    clip_scan_get_status(&cs);
    clip_upload_status_t up;
    clip_upload_get_status(&up);
    uint32_t waiting = cs.counts.pending + cs.counts.ready + cs.counts.queued + cs.counts.uploading;
    buf_reset();
    buf_add("%s   %s   " LV_SYMBOL_UPLOAD " %lu waiting   " LV_SYMBOL_OK " %lu stored", bc_drive_state_str(cs.state),
            usb_word(), (unsigned long)waiting, (unsigned long)up.stored);
    lv_label_set_text(s_bar_left, s_buf);
    usb_drive_status_t us;
    usb_drive_get_status(&us);
    lv_obj_set_style_text_color(s_bar_usb, lv_color_hex(us.configured ? COL_OK : COL_WARN), 0);

    hub_status_t hs;
    hub_events_get_status(&hs);
    char clock[8] = "--:--";
    if (clock_sync_time_valid()) {
        time_t now = time(NULL);
        struct tm tm;
        clock_sync_localtime(&now, &tm);
        strftime(clock, sizeof(clock), "%H:%M", &tm);
    }
    bool hub_up = strcmp(hs.ws_state, "up") == 0;
    bool wifi_up = wifi_mgr_is_connected();
    int rssi = 0;
    bool have_rssi = wifi_up && wifi_mgr_rssi(&rssi);
    /* bedside_clock's thresholds; this display's link mostly sits at one bar (-90 and below) */
    int lit = !wifi_up ? 0 : !have_rssi ? 1 : rssi >= -55 ? 4 : rssi >= -65 ? 3 : rssi >= -75 ? 2 : 1;
    uint32_t lit_col = lit >= 2 ? COL_OK : COL_WARN;
    for (int i = 0; i < WIFI_BARS; i++) {
        lv_obj_set_style_bg_color(s_bar_wifi_bars[i], lv_color_hex(i < lit ? lit_col : COL_UNLIT), 0);
    }
    lv_label_set_text(s_bar_wifi, wifi_up ? LV_SYMBOL_WIFI " Wi-Fi" : LV_SYMBOL_WIFI " Wi-Fi --");
    lv_obj_set_style_text_color(s_bar_wifi, lv_color_hex(wifi_up ? COL_TEXT : COL_BAD), 0);
    if (have_rssi) {
        lv_label_set_text_fmt(s_bar_dbm, "%d dBm", rssi);
    } else {
        lv_label_set_text(s_bar_dbm, "");
    }
    lv_label_set_text(s_bar_hub, hub_up ? LV_SYMBOL_DRIVE " Hub" : LV_SYMBOL_DRIVE " Hub --");
    lv_obj_set_style_text_color(s_bar_hub, lv_color_hex(hub_up ? COL_TEXT : COL_WARN), 0);
    lv_label_set_text(s_bar_clock, clock);
}

/* ---------- status ---------- */

static void build_status(void)
{
    s_scr_status = new_screen();
    lv_obj_t *bar = title_bar(s_scr_status, "Status");
    if (!s_safe_mode) {
        button(bar, LV_SYMBOL_HOME " Summary", UI_W - 2 * 250 - 20, 240, go_summary);
    }
    button(bar, LV_SYMBOL_SETTINGS " Diagnostics", UI_W - 250, 240, go_diag);
    s_status_banner = wrap_label(s_scr_status, &lv_font_montserrat_20, COL_WARN, 20, TITLE_H + 8, UI_W - 40);
    s_status_left = wrap_label(s_scr_status, &app_font_20, COL_TEXT, 20, TITLE_H + 80, 640);
    lv_obj_t *jt = label(s_scr_status, &lv_font_montserrat_20, COL_DIM, "Journal");
    lv_obj_set_pos(jt, 690, TITLE_H + 80);
    s_status_journal = wrap_label(s_scr_status, &lv_font_montserrat_14, COL_TEXT, 690, TITLE_H + 112, UI_W - 710);
}

static void refresh_status(void)
{
    const app_boot_info_t *bi = app_boot_info();
    buf_reset();
    if (s_safe_mode) {
        buf_add("SAFE MODE after %lu crashes in a row: USB drive, card, Wi-Fi and diagnostics only. No scan, no "
                "upload, no hub link. Read the core dump (idf.py coredump-info), then restart.",
                (unsigned long)bi->crash_count);
    } else if (!settings_provisioned()) {
        buf_add("Not provisioned. On a serial terminal (CH340 socket USB1 at 115200, or the USB-Serial/JTAG port) "
                "type:  wifi set \"<network>\" \"<password>\"   hub url http://<host>:<port>   hub id <device-id>"
                "   hub key <device-key>   (then \"wifi join\", or reboot)");
    } else if (app_restart_pending()) {
        buf_add("Restart pending: waits until the Sync Module has stopped writing.");
    }
    lv_label_set_text(s_status_banner, s_buf);

    clip_scan_status_t cs;
    clip_scan_get_status(&cs);
    sd_card_info_t ci;
    sd_card_get_info(&ci);
    usb_drive_status_t us;
    usb_drive_get_status(&us);
    clip_upload_status_t up;
    clip_upload_get_status(&up);
    hub_status_t hs;
    hub_events_get_status(&hs);
    settings_t set;
    settings_get(&set);
    char ip[16];
    wifi_mgr_ip(ip, sizeof(ip));
    int rssi = 0;
    bool have_rssi = wifi_mgr_rssi(&rssi);
    char vol[9];
    clip_scan_volume(vol);
    char when[24];
    fmt_when(when, sizeof(when), (uint64_t)up.last_epoch);

    buf_reset();
    buf_add("Drive    %s, host %s, idle %lu s\n", bc_drive_state_str(cs.state), host_word(cs.host),
            (unsigned long)cs.idle_s);
    buf_add("Card     %s %lu MB, %s %s\n", ci.ready ? ci.name : "NOT READY", (unsigned long)(ci.sectors / 2048),
            bc_fs_type_str(cs.fs), vol);
    buf_add("USB      %s, %lu attaches%s\n", usb_word(), (unsigned long)us.attaches, us.tripwire ? ", TRIPWIRE" : "");
    buf_add("Wi-Fi    %s %s", wifi_mgr_state_str(), wifi_mgr_is_connected() ? ip : "");
    if (have_rssi) {
        buf_add(", %d dBm", rssi);
    }
    buf_add("\nHub      %s\n         %s, events %s, Blink %s\n", set.hub_url[0] ? set.hub_url : "not set",
            hs.registered ? "registered" : "not registered", hs.ws_state, bc_blink_state_str(hs.blink));
    buf_add("Queue    pending %lu, ready %lu, queued %lu, uploading %lu\n         done %lu, quarantined %lu\n",
            (unsigned long)cs.counts.pending, (unsigned long)cs.counts.ready, (unsigned long)cs.counts.queued,
            (unsigned long)cs.counts.uploading, (unsigned long)cs.counts.done, (unsigned long)cs.counts.quarantined);
    if (cs.backup_on) {
        buf_add("Backup   blink_backup/ on: %lu in table, %lu done%s\n", (unsigned long)cs.counts.backup,
                (unsigned long)cs.counts.backup_done, cs.backup_found ? "" : " (no folder)");
    } else {
        buf_add("Backup   blink_backup/ not archived (hub switch off)\n");
    }
    buf_add("Uploads  %lu stored, %lu held, %lu failed, %lu refused, %llu MB\n", (unsigned long)up.stored,
            (unsigned long)up.held, (unsigned long)up.failed, (unsigned long)up.refused,
            (unsigned long long)(up.bytes / 1048576u));
    if (up.busy && up.cur_size > 0) {
        buf_add("Sending  [%s] ...%s %llu%%\n", bc_sm2_root_tag((bc_root_t)up.cur_root), up.cur_path,
                (unsigned long long)(up.cur_pos * 100u / up.cur_size));
    }
    if (up.last_outcome[0] != '\0') {
        buf_add("Last     %s: [%s] ...%s (%s)\n", up.last_outcome, bc_sm2_root_tag((bc_root_t)up.last_root),
                up.last_path, when);
    }
    lv_label_set_text(s_status_left, s_buf);
    memset(&set, 0, sizeof(set));

    buf_reset();
    int count = evlog_count();
    for (int i = count > 22 ? count - 22 : 0; i < count; i++) {
        char line[EVLOG_TEXT_LEN + 32];
        if (evlog_format(i, line, sizeof(line))) {
            buf_add("%s\n", line);
        }
    }
    lv_label_set_text(s_status_journal, s_buf);
}

/* ---------- diagnostics ---------- */

static void build_diag(void)
{
    s_scr_diag = new_screen();
    lv_obj_t *bar = title_bar(s_scr_diag, "Diagnostics");
    button(bar, LV_SYMBOL_LEFT " Status", UI_W - 250, 240, go_status);
    s_diag_left = wrap_label(s_scr_diag, &lv_font_montserrat_16, COL_TEXT, 20, TITLE_H + 16, 610);
    s_diag_right = wrap_label(s_scr_diag, &lv_font_montserrat_16, COL_TEXT, 650, TITLE_H + 16, 610);
}

static void refresh_diag(void)
{
    const app_boot_info_t *bi = app_boot_info();
    const esp_app_desc_t *app = esp_app_get_description();
    settings_t set;
    settings_get(&set);
    hub_status_t hs;
    hub_events_get_status(&hs);

    buf_reset();
    buf_add("Firmware   %s (%s %s)\n           ESP-IDF %s\n", app->version, app->date, app->time,
            esp_get_idf_version());
    buf_add("Reset      %s; crashes in a row %lu%s\n", bc_reset_name(bi->reset), (unsigned long)bi->crash_count,
            bi->safe_mode ? ", SAFE MODE" : "");
    if (bi->coredump) {
        buf_add("           core dump stored (idf.py coredump-info)\n");
    }
    if (bi->nvs_erased) {
        buf_add("           NVS was erased at this boot\n");
    }
    buf_add("Uptime     %lld s; USB exported at %lld ms; display at %lld ms\n",
            (long long)(esp_timer_get_time() / 1000000), (long long)bi->usb_ready_ms, (long long)bi->display_ready_ms);
    buf_add("Memory     internal %u free (min %u, largest %u)\n           DMA largest %u, PSRAM %u free\n",
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
            (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    buf_add("Provision  Wi-Fi %s, id %s, key %s\n           hub %s\n", set.wifi_ssid[0] ? "set" : "NOT SET",
            set.dev_id[0] ? set.dev_id : "NOT SET", set.dev_key[0] ? "set" : "NOT SET",
            set.hub_url[0] ? set.hub_url : "NOT SET");
    buf_add("Hub        %s, version %s, config %s\n", hs.registered ? "registered" : "not registered",
            hs.hub_version[0] ? hs.hub_version : "-", hs.config_etag[0] ? hs.config_etag : "-");
    buf_add("Events     %s: %lu connects, %lu drops, %lu status sent\n           %lu messages, %lu commands\n",
            hs.ws_state, (unsigned long)hs.ws_connects, (unsigned long)hs.ws_drops, (unsigned long)hs.statuses_sent,
            (unsigned long)hs.messages, (unsigned long)hs.cmds);
    buf_add("           last HTTP status %d %s\n", hs.last_http_status, hs.last_error);
    buf_add("Wi-Fi      esp_hosted transport failures %lu\n", (unsigned long)wifi_mgr_transport_failures());
    if (app_restart_pending()) {
        buf_add("RESTART PENDING (waits for the drive to be write-idle)\n");
    }
    memset(&set, 0, sizeof(set));
    lv_label_set_text(s_diag_left, s_buf);

    usb_drive_status_t us;
    usb_drive_get_status(&us);
    sd_gate_stats_t gs;
    sd_gate_get_stats(&gs);
    sd_card_info_t ci;
    sd_card_get_info(&ci);
    media_jpeg_stats_t js;
    media_jpeg_get_stats(&js);
    clip_scan_status_t cs;
    clip_scan_get_status(&cs);

    buf_reset();
    buf_add("USB safety (asserted at boot): mount point USB, never format,\n"
            "  auto mount off, 8192 B buffer, async I/O %s,\n  high-speed port. Tripwire hits %lu.\n",
#if CONFIG_TINYUSB_MSC_ASYNC_IO
            "on",
#else
            "OFF (fallback build)",
#endif
            (unsigned long)us.tripwire);
    buf_add("USB        identity %s, UA after attach %s\n           %s\n", usb_drive_identity_name(us.identity),
            us.ua_on_attach ? "on" : "off", usb_word());
    buf_add("           attaches %lu, detaches %lu, suspends %lu, enum %lld ms\n", (unsigned long)us.attaches,
            (unsigned long)us.detaches, (unsigned long)us.suspends, (long long)us.enum_ms);
    buf_add("SCSI       READ10 %lu, WRITE10 %lu, unsupported %lu\n           TUR ready %lu, not ready %lu\n",
            (unsigned long)us.scsi_reads, (unsigned long)us.scsi_writes, (unsigned long)us.unsupported,
            (unsigned long)us.tur_ready, (unsigned long)us.tur_not_ready);
    buf_add("Card       %s, %d kHz %d-bit, inits %lu, failures %lu\n", ci.ready ? "ready" : "NOT ready", ci.freq_khz,
            ci.width, (unsigned long)ci.inits, (unsigned long)ci.failures);
    buf_add("Card I/O   host reads %lu, host writes %lu, own reads %lu\n"
            "           errors: timeout %lu, CRC %lu, other %lu\n",
            (unsigned long)gs.gate.usb_reads, (unsigned long)gs.gate.usb_writes, (unsigned long)gs.gate.device_reads,
            (unsigned long)gs.io_err_timeout, (unsigned long)gs.io_err_crc, (unsigned long)gs.io_err_other);
    buf_add("Write gate REFUSED %lu (must be 0), own writes %lu (must be 0)\n", (unsigned long)gs.gate.denied,
            (unsigned long)gs.gate.device_writes);
    buf_add("Scan       %lu scans (%lu discarded), last %s, %lu ms\n           cursor day %06lu, blink_backup/ %s\n",
            (unsigned long)cs.scans, (unsigned long)cs.discarded, bc_err_str(cs.last_status),
            (unsigned long)cs.last_scan_ms, (unsigned long)cs.cursor_day, cs.backup_on ? "on" : "off");
    buf_add("JPEG       %lu decodes, %lu errors, %lu timeouts\n           last %lu ms, max %lu ms\n",
            (unsigned long)js.decodes, (unsigned long)js.errors, (unsigned long)js.timeouts,
            (unsigned long)js.last_ms, (unsigned long)js.max_ms);

    live_status_t ls;
    live_get_status(&ls);
    live_video_stats_t vs;
    live_video_get_stats(&vs);
    live_audio_stats_t as;
    live_audio_get_stats(&as);
    board_display_stats_t ds;
    board_display_get_stats(&ds);
    buf_add("Live       %s%s, %lu sessions (%lu failed)\n", live_available() ? "" : "UNAVAILABLE, ",
            live_state_str(ls.state), (unsigned long)ls.sessions, (unsigned long)ls.failed);
    if (ls.last_end[0] != '\0') {
        buf_add("           last: %.48s\n", ls.last_end);
    }
    buf_add("           video %s: %lu shown, %lu refused, %lu gaps,\n           decode avg %lu.%lu max %lu ms,"
            " timeouts %lu\n", vs.in_place ? "in place" : "via copy", (unsigned long)vs.shown,
            (unsigned long)(vs.refused + vs.nobuf), (unsigned long)vs.gaps, (unsigned long)(vs.dec_avg_ms10 / 10),
            (unsigned long)(vs.dec_avg_ms10 % 10), (unsigned long)vs.dec_max_ms, (unsigned long)vs.decode_timeouts);
    buf_add("           sound %s, volume %d, %lu frames, %lu underruns\n", as.codec_ok ? "on" : "OFF",
            live_audio_volume(), (unsigned long)as.frames, (unsigned long)as.underruns);
    buf_add("           2D-DMA arbiter %s, waits failed %lu/%lu\n", board_display_arbiter_on() ? "on" : "off",
            (unsigned long)ds.arb_lvgl_waits_failed, (unsigned long)js.arb_waits_failed);
    lv_label_set_text(s_diag_right, s_buf);
}

/* ---------- the 1 s timer ---------- */

static volatile int s_bright_override = -1;

void ui_set_brightness_override(int percent)
{
    s_bright_override = percent < 0 ? -1 : (percent > 100 ? 100 : percent);
}

int ui_brightness_override(void)
{
    return s_bright_override;
}

static void apply_brightness(void)
{
    int want = BRIGHT_DAY;
    uint16_t a, b;
    if (s_bright_override >= 0) {
        want = s_bright_override;
    } else if (!live_active() && clock_sync_time_valid() && hub_events_screen_sleep(&a, &b) &&
        (int64_t)app_now_ms() - s_last_touch_ms > WAKE_MS) {
        time_t now = time(NULL);
        struct tm tm;
        clock_sync_localtime(&now, &tm);
        if (bc_time_in_window(a, b, (uint16_t)(tm.tm_hour * 60 + tm.tm_min))) {
            want = alerts_wake_active() ? BRIGHT_WAKE_NIGHT : BRIGHT_NIGHT;
        }
    }
    if (want != s_brightness) {
        s_brightness = want;
        board_display_set_brightness(want);
    }
}

static void touch_cb(lv_event_t *e)
{
    (void)e;
    s_last_touch_ms = (int64_t)app_now_ms();
    if (s_bright_override < 0 && s_brightness != BRIGHT_DAY) {
        s_brightness = BRIGHT_DAY;
        board_display_set_brightness(BRIGHT_DAY);
    }
}

static void refresh_cb(lv_timer_t *t)
{
    (void)t;
    lv_obj_t *act = lv_screen_active();
    if (act == s_scr_summary) {
        refresh_summary();
        if (s_toast_until_ms != 0 && (int64_t)app_now_ms() >= s_toast_until_ms) {
            lv_obj_add_flag(s_toast, LV_OBJ_FLAG_HIDDEN);
            s_toast_until_ms = 0;
        }
    } else if (act == s_scr_status) {
        refresh_status();
    } else if (act == s_scr_diag) {
        refresh_diag();
    } else {
        ui_live_refresh(act);              /* the strip only: never inside the video band */
    }
    ui_alerts_tick();                      /* every screen: banner expiry, tile highlights */
    apply_brightness();
}

void ui_init(bool safe_mode)
{
    s_safe_mode = safe_mode;
    if (!board_display_lock(0)) {
        return;
    }
    build_summary();
    build_status();
    build_diag();
    ui_live_build();
    ui_alerts_build_banner();
    lv_screen_load((safe_mode || !settings_provisioned()) ? s_scr_status : s_scr_summary);
    lv_timer_create(refresh_cb, 1000, NULL);
    lv_indev_t *indev = lv_indev_get_next(NULL);
    if (indev != NULL) {
        lv_indev_add_event_cb(indev, touch_cb, LV_EVENT_PRESSED, NULL);
    }
    s_last_touch_ms = (int64_t)app_now_ms();
    refresh_cb(NULL);
    board_display_unlock();
}
