/* The alert screens. See ui_alerts.h.
 * SPDX-License-Identifier: MIT */
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "lvgl.h"
#include "lvgl_private.h"   /* lv_image_cache_drop(): the banner's picture changes behind one descriptor */

#include "alerts.h"
#include "app.h"
#include "app_fonts.h"
#include "board_display.h"
#include "clock_sync.h"
#include "live_session.h"
#include "stills.h"
#include "ui.h"
#include "ui_alerts.h"
#include "ui_live.h"

#define COL_TEXT    0xE8EDF2
#define COL_DIM     0x8B949E
#define COL_OK      0x3FB950
#define COL_CLIP    0xF2E27A                   /* a fresh clip: light yellow, readable on the dark display */
#define COL_CARD    0x22272E

#define TILE_W      640
#define HL_BORDER   6                      /* the frame (green, or yellow for a clip), inside the tile */
#define BELL_SIZE   64
#define BELL_MARGIN 16
#define PILL_PAD    12
#define PILL_MAX_W  (TILE_W / 3)           /* the note never reaches past a third of the tile */
#define PILL_MARGIN 14

#define CARD_W      760
#define CARD_H      228
#define CARD_BORDER 3
#define IMG_X       17
#define IMG_Y       21
#define TEXT_X      (IMG_X + ALERT_IMG_W + 22)
#define TEXT_W      (CARD_W - 2 * CARD_BORDER - TEXT_X - 17)

typedef struct {
    lv_obj_t    *frame, *bell, *pill, *pill_text;
    bc_hl_kind_t kind;
    uint32_t     gen;
    char         text[BC_TITLE_MAX + 40];
} hl_ui_t;

static hl_ui_t s_hl[BC_TILES_MAX];

static lv_obj_t *s_card, *s_img, *s_title, *s_cam;
static lv_image_dsc_t s_dsc;
static bool s_visible, s_have_img;
static uint32_t s_seq_shown, s_img_ver_shown;
static char s_cam_text[BC_LABEL_MAX + 24];

/* ---------- helpers ---------- */

static lv_obj_t *plain(lv_obj_t *parent)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);   /* touches reach the tile */
    return o;
}

static lv_obj_t *fixed_label(lv_obj_t *parent, const lv_font_t *font, uint32_t color, int x, int y, int w, int lines)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_pos(l, x, y);
    lv_obj_set_size(l, w, lines * lv_font_get_line_height(font));
    lv_label_set_text(l, "");
    return l;
}

static void age_text(uint64_t ts, int64_t rx_ms, char *out, size_t cap)
{
    int64_t age;
    if (ts > 0 && clock_sync_time_valid()) {
        int64_t now = (int64_t)time(NULL);
        age = now > (int64_t)ts ? now - (int64_t)ts : 0;
    } else {
        age = (app_now_ms() - rx_ms) / 1000;
    }
    if (age < 60) {
        snprintf(out, cap, "now");
    } else if (age < 3600) {
        snprintf(out, cap, "%d min", (int)(age / 60));
    } else {
        snprintf(out, cap, "%d h", (int)(age / 3600));
    }
}

/* ---------- tile highlight ---------- */

static void pulse_cb(void *obj, int32_t v)
{
    lv_obj_set_style_bg_opa(obj, (lv_opa_t)v, 0);
}

/* A few slow pulses of the chip's fill, then it rests semi-transparent. */
static void bell_pulse(lv_obj_t *bell)
{
    lv_anim_delete(bell, pulse_cb);
    lv_obj_set_style_bg_opa(bell, 110, 0);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, bell);
    lv_anim_set_exec_cb(&a, pulse_cb);
    lv_anim_set_values(&a, 110, 225);
    lv_anim_set_duration(&a, 800);
    lv_anim_set_reverse_duration(&a, 800);
    lv_anim_set_repeat_count(&a, 3);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
    lv_anim_start(&a);
}

void ui_alerts_build_tile(lv_obj_t *box, unsigned i)
{
    if (i >= BC_TILES_MAX) {
        return;
    }
    hl_ui_t *h = &s_hl[i];

    /* the frame (green, yellow for a clip): transparent inside, a border inside the tile's own area, on top of the picture */
    h->frame = plain(box);
    lv_obj_set_pos(h->frame, 0, 0);
    lv_obj_set_size(h->frame, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_opa(h->frame, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(h->frame, HL_BORDER, 0);
    lv_obj_set_style_border_color(h->frame, lv_color_hex(COL_OK), 0);
    lv_obj_set_style_border_opa(h->frame, LV_OPA_COVER, 0);
    lv_obj_add_flag(h->frame, LV_OBJ_FLAG_HIDDEN);

    /* doorbell: a small round chip floating top right */
    h->bell = plain(box);
    lv_obj_set_size(h->bell, BELL_SIZE, BELL_SIZE);
    lv_obj_align(h->bell, LV_ALIGN_TOP_RIGHT, -BELL_MARGIN, BELL_MARGIN);
    lv_obj_set_style_radius(h->bell, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(h->bell, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(h->bell, 110, 0);
    lv_obj_set_style_border_width(h->bell, 3, 0);
    lv_obj_set_style_border_color(h->bell, lv_color_hex(COL_OK), 0);
    lv_obj_t *icon = lv_label_create(h->bell);
    lv_obj_set_style_text_font(icon, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(icon, lv_color_hex(0xFFFFFF), 0);
    lv_label_set_text(icon, LV_SYMBOL_BELL);
    lv_obj_center(icon);
    lv_obj_add_flag(h->bell, LV_OBJ_FLAG_HIDDEN);

    /* camera event: one line top left, at most a third of the tile wide */
    h->pill = plain(box);
    lv_obj_set_pos(h->pill, PILL_MARGIN, PILL_MARGIN);
    lv_obj_set_style_radius(h->pill, 16, 0);
    lv_obj_set_style_bg_color(h->pill, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(h->pill, 170, 0);
    h->pill_text = fixed_label(h->pill, &app_font_20, COL_TEXT, PILL_PAD, 5, 10, 1);
    lv_obj_add_flag(h->pill, LV_OBJ_FLAG_HIDDEN);
}

static void pill_hide(hl_ui_t *h)
{
    if (!lv_obj_has_flag(h->pill, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_add_flag(h->pill, LV_OBJ_FLAG_HIDDEN);
    }
    h->text[0] = '\0';
}

/* "Person - 3 min", "Movement - now", "Clip - Movement": bc_hl_pill_text (PC-tested) does the words. */
static void pill_compose(const alerts_hl_t *hl, char *out, size_t cap)
{
    char age[16], label[sizeof(hl->label)];
    age_text(hl->ts, hl->rx_ms, age, sizeof(age));
    strlcpy(label, hl->label, sizeof(label));
    if (label[0] >= 'a' && label[0] <= 'z') {
        label[0] = (char)(label[0] - 'a' + 'A');
    }
    bc_hl_pill_text(hl->kind, label, hl->title, age, out, cap);
    bc_utf8_trunc(out, cap - 1);
}

static void pill_update(hl_ui_t *h, const alerts_hl_t *hl)
{
    char text[sizeof(h->text)];
    pill_compose(hl, text, sizeof(text));
    if (text[0] == '\0') {
        pill_hide(h);
        return;
    }
    if (strcmp(text, h->text) != 0) {
        strlcpy(h->text, text, sizeof(h->text));
        lv_point_t sz;
        lv_text_get_size(&sz, text, &app_font_20, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        int w = sz.x > PILL_MAX_W - 2 * PILL_PAD ? PILL_MAX_W - 2 * PILL_PAD : sz.x + 2;
        lv_label_set_text(h->pill_text, text);
        lv_obj_set_width(h->pill_text, w);
        lv_obj_set_size(h->pill, w + 2 * PILL_PAD, lv_font_get_line_height(&app_font_20) + 10);
    }
    if (lv_obj_has_flag(h->pill, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_remove_flag(h->pill, LV_OBJ_FLAG_HIDDEN);
    }
}

/* One tile: restyle only when the highlight starts, changes kind, restarts or ends. */
static void tile_update(unsigned i, const stills_tile_t *st)
{
    hl_ui_t *h = &s_hl[i];
    if (h->frame == NULL) {
        return;
    }
    alerts_hl_t hl;
    if (st->used && st->id[0] != '\0') {
        alerts_get_highlight(st->id, &hl);
    } else {
        memset(&hl, 0, sizeof(hl));
    }
    if (hl.kind != h->kind || hl.gen != h->gen) {
        const bool doorbell_start = hl.kind == BC_HL_DOORBELL;
        h->kind = hl.kind;
        h->gen = hl.gen;
        if (hl.kind == BC_HL_NONE) {
            lv_anim_delete(h->bell, pulse_cb);
            lv_obj_add_flag(h->frame, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(h->bell, LV_OBJ_FLAG_HIDDEN);
            pill_hide(h);
            return;
        }
        lv_obj_set_style_border_color(h->frame, lv_color_hex(hl.kind == BC_HL_CLIP ? COL_CLIP : COL_OK), 0);
        lv_obj_remove_flag(h->frame, LV_OBJ_FLAG_HIDDEN);
        if (doorbell_start) {
            pill_hide(h);
            lv_obj_remove_flag(h->bell, LV_OBJ_FLAG_HIDDEN);
            bell_pulse(h->bell);
        } else {
            lv_anim_delete(h->bell, pulse_cb);
            lv_obj_add_flag(h->bell, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (h->kind == BC_HL_CLIP || h->kind == BC_HL_MOTION) {
        pill_update(h, &hl);                      /* the words change at most once a minute */
    }
}

/* ---------- banner ---------- */

void ui_alerts_banner_hide(void)
{
    if (s_card != NULL) {
        lv_obj_add_flag(s_card, LV_OBJ_FLAG_HIDDEN);
    }
    s_visible = false;
}

static void banner_tapped(lv_event_t *e)
{
    (void)e;
    alerts_banner_dismiss();
    ui_alerts_banner_hide();
    ui_alerts_tick();                             /* its tile's border goes too */
    lv_obj_t *summary = ui_summary_screen();
    if (summary != NULL) {
        lv_screen_load(summary);
    }
}

void ui_alerts_build_banner(void)
{
    s_card = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_card);
    lv_obj_set_size(s_card, CARD_W, CARD_H);
    lv_obj_align(s_card, LV_ALIGN_TOP_MID, 0, 12);
    lv_obj_remove_flag(s_card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(s_card, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(s_card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_card, 14, 0);
    lv_obj_set_style_border_width(s_card, CARD_BORDER, 0);
    lv_obj_set_style_border_color(s_card, lv_color_hex(COL_OK), 0);
    lv_obj_add_event_cb(s_card, banner_tapped, LV_EVENT_CLICKED, NULL);

    lv_obj_t *ph = plain(s_card);                 /* the picture's place until it has arrived */
    lv_obj_set_pos(ph, IMG_X, IMG_Y);
    lv_obj_set_size(ph, ALERT_IMG_W, ALERT_IMG_H);
    lv_obj_set_style_bg_color(ph, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(ph, LV_OPA_COVER, 0);
    s_img = lv_image_create(s_card);
    lv_obj_remove_flag(s_img, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(s_img, IMG_X, IMG_Y);
    lv_obj_add_flag(s_img, LV_OBJ_FLAG_HIDDEN);

    s_title = fixed_label(s_card, &app_font_28, COL_TEXT, TEXT_X, 18, TEXT_W, 3);
    int cam_y = 18 + 3 * lv_font_get_line_height(&app_font_28) + 10;
    s_cam = fixed_label(s_card, &app_font_20, COL_DIM, TEXT_X, cam_y, TEXT_W, 1);
    lv_obj_t *hint = fixed_label(s_card, &lv_font_montserrat_16, COL_DIM, TEXT_X, IMG_Y + ALERT_IMG_H - 20, TEXT_W, 1);
    lv_label_set_text(hint, "Tap to dismiss and open the summary");
    lv_obj_add_flag(s_card, LV_OBJ_FLAG_HIDDEN);
}

static void banner_update(bool live)
{
    if (s_card == NULL) {
        return;
    }
    alerts_banner_t b;
    alerts_banner_poll(live, &b);
    if (!b.show) {
        if (s_visible) {
            ui_alerts_banner_hide();
        }
        return;
    }
    if (b.seq != s_seq_shown) {
        s_seq_shown = b.seq;
        lv_label_set_text(s_title, b.text);
        s_cam_text[0] = '\0';
        if (s_have_img) {
            lv_obj_add_flag(s_img, LV_OBJ_FLAG_HIDDEN);
            s_have_img = false;
        }
    }
    if (b.pixels != NULL && (!s_have_img || b.img_ver != s_img_ver_shown)) {
        lv_image_cache_drop(&s_dsc);
        memset(&s_dsc, 0, sizeof(s_dsc));
        s_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
        s_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
        s_dsc.header.w = b.w;
        s_dsc.header.h = b.h;
        s_dsc.header.stride = b.stride_bytes;
        s_dsc.data_size = b.stride_bytes * b.h;
        s_dsc.data = b.pixels;
        lv_image_set_src(s_img, &s_dsc);
        lv_obj_remove_flag(s_img, LV_OBJ_FLAG_HIDDEN);
        lv_obj_invalidate(s_img);
        s_have_img = true;
        s_img_ver_shown = b.img_ver;
    }
    char age[16], line[sizeof(s_cam_text)];
    age_text(b.ts, b.rx_ms, age, sizeof(age));
    if (strcmp(age, "now") == 0) {
        snprintf(line, sizeof(line), "%s - just now", b.camera_name);
    } else {
        snprintf(line, sizeof(line), "%s - %s ago", b.camera_name, age);
    }
    if (strcmp(line, s_cam_text) != 0) {
        strlcpy(s_cam_text, line, sizeof(s_cam_text));
        lv_label_set_text(s_cam, line);
    }
    if (!s_visible) {
        lv_obj_remove_flag(s_card, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_card);
        s_visible = true;
    }
}

/* ---------- entry points ---------- */

void ui_alerts_tick(void)
{
    /* Live view: nothing here may draw (the top layer and the summary are the decoder's band). */
    const bool live = live_active() || ui_live_showing();
    banner_update(live);
    if (live) {
        return;
    }
    stills_tile_t st[BC_TILES_MAX];
    stills_get_tiles(st, NULL);
    for (unsigned i = 0; i < BC_TILES_MAX; i++) {
        tile_update(i, &st[i]);
    }
}

void ui_alerts_changed(void)
{
    ui_alerts_tick();
}

void ui_alerts_tile_tapped(const char *camera)
{
    alerts_clear_highlight(camera);
    ui_alerts_tick();
}
