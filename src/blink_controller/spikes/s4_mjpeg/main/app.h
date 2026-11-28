/* SPDX-License-Identifier: MIT
 *
 * Spike S4 (JPEG into the rotated panel): shared declarations.
 * Design: src/blink_controller/docs/technical_approach_v01.md 3.8, 3.11, 4 and 7.1.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- geometry (technical approach 3.8) ---- */
#define PANEL_W        800   /* native portrait panel */
#define PANEL_H        1280
#define STRIP_ROWS     160   /* panel rows owned by LVGL = 160 px control strip in landscape */
#define BAND_ROWS      1120  /* panel rows owned by the decoder */
#define VIDEO_W        800   /* what must arrive on the wire */
#define VIDEO_H        1120
#define LAND_W         1280  /* the landscape screen a person sees */
#define LAND_H         800
#define LAND_VIDEO_W   1120  /* video area, left */
#define LAND_STRIP_W   160   /* control strip, right */
#define BYTES_PER_PX   2     /* RGB565 */
#define BAND_BYTES     ((size_t)PANEL_W * BAND_ROWS * BYTES_PER_PX)   /* 1,792,000 */
#define STRIP_BYTES    ((size_t)PANEL_W * STRIP_ROWS * BYTES_PER_PX)  /*   256,000 */

/* ---- contract (technical approach 4.3, prior-art rules C2, C3, C5) ---- */
#define FRAME_HDR_LEN  16
#define JPEG_MAX_BYTES (256 * 1024)
#define CREDIT_FRAMES  2
#define WS_PATH        "/api/v1/live/s4/video"
#define FIRST_MSG_TIMEOUT_MS 10000  /* 4.4: 10 s to receive the session's first message */
#define FRAME_SILENCE_MS     10000  /* spike: end the session after 10 s without a frame */

/* ---- control task events ---- */
typedef enum {
    APP_EV_START,
    APP_EV_STOP,
    APP_EV_TOGGLE,
    APP_EV_WS_CONNECTED,
    APP_EV_WS_DOWN,        /* a = reason code (stream_down_t) */
    APP_EV_FIRST_FRAME,
    APP_EV_SET_Q,          /* a = quality */
    APP_EV_SET_FPS,        /* a = rate */
    APP_EV_CYCLE_Q,
    APP_EV_CYCLE_FPS,
    APP_EV_WIFI_CHANGED,   /* credentials were stored: reconnect */
    APP_EV_WIFI_UP,
    APP_EV_WIFI_DOWN,      /* a = reason */
    APP_EV_CARD,           /* a = count, b = fps (0 = back to back) */
    APP_EV_FILL,
    APP_EV_SINK,           /* a = sink_mode_t */
    APP_EV_ARBITER,        /* a = 0/1 */
    APP_EV_AUTO,           /* a = 0/1 */
    APP_EV_RESET_STATS,
    APP_EV_STATS_PAGE,
} app_ev_t;

bool app_post(app_ev_t ev, int a, int b);
/* tag = stream_generation() of the session the event belongs to */
bool app_post_tagged(app_ev_t ev, int a, int b, uint32_t tag);
const char *app_state_name(void);

/* ---- settings (NVS namespace "s4"; nothing here is ever written to a file) ---- */
typedef struct {
    char ssid[33];
    char pass[65];
    char host[64];
    uint16_t port;
    char key[33];
    uint8_t quality;   /* 50..70 */
    uint8_t fps;       /* 10..25 */
} s4_settings_t;

void settings_load(void);
void settings_get(s4_settings_t *out);
esp_err_t settings_set_wifi(const char *ssid, const char *pass);
esp_err_t settings_set_host(const char *host, uint16_t port);
esp_err_t settings_set_key(const char *key);
esp_err_t settings_set_stream(uint8_t quality, uint8_t fps);

/* ---- Wi-Fi through the ESP32-C6 (esp_hosted) ---- */
esp_err_t net_wifi_init(void);
esp_err_t net_wifi_connect(const char *ssid, const char *pass);
void net_wifi_retry(void);
bool net_wifi_is_up(void);
void net_wifi_ip(char *out, size_t cap);
int net_wifi_rssi(bool refresh);   /* dBm, 0 when unknown */
esp_err_t net_wifi_power_save(bool on);

/* ---- console ---- */
void console_start(void);

#ifdef __cplusplus
}
#endif
