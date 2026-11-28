/* The summary screen's four camera tiles and their stills (technical approach 3.7).
 * SPDX-License-Identifier: MIT
 *
 * The hub serves 640x360 baseline JPEGs (GET /cameras/{id}/still, with ETag). Each is decoded by
 * the hardware decoder (media_jpeg.c) into one of five PSRAM buffers of 640x368 RGB565: four
 * shown and one spare, so a tile swaps to a new picture atomically under the display lock and
 * the old buffer becomes the spare. Stills are fetched only when the hub says one changed
 * (GET /cameras still_etag, or a "still" event); nothing on the display wakes a camera (B13).
 *
 * Which cameras get tiles: bc_tiles_select() (device.summary_cameras, else visible by order).
 * All calls except stills_get_tiles() are made by the hub task. */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#include "bc_hubmsg.h"

#ifdef __cplusplus
extern "C" {
#endif

#define STILL_W 640
#define STILL_H 360

typedef struct {
    bool           used;
    char           id[BC_ID_MAX];
    char           name[BC_LABEL_MAX];
    bool           doorbell;
    int8_t         online;          /* -1 unknown */
    int8_t         battery_low;     /* -1 unknown */
    uint64_t       last_motion;     /* epoch s, 0 = none */
    bool           have_still;      /* the hub has a still for it */
    const uint8_t *pixels;          /* RGB565, NULL = none decoded yet */
    uint32_t       w, h, stride_bytes;
} stills_tile_t;

esp_err_t stills_init(void);

/* A fresh camera list (GET /cameras) and, if known, the configuration's summary_cameras. */
void stills_set_cameras(const bc_camera_t *cams, unsigned n, const bc_devcfg_t *cfg);
/* The configuration changed (summary_cameras): reselect from the last camera list. */
void stills_set_config(const bc_devcfg_t *cfg);
/* Events channel. */
void stills_on_still_event(const char *camera, const char *etag);
void stills_on_motion(const char *camera, uint64_t ts);

/* Hub task: the camera's tile-highlight settings from the last camera list (have = false when the camera is
 * unknown or the hub did not send any: the caller falls back to device.alerts). */
void stills_get_camera_hl(const char *camera, bc_camera_hl_t *out);
/* GET the stills that changed. Blocking (HTTP + decode); the hub task only. */
void stills_fetch_pending(void);
/* The compressed-input buffer of that fetch, for another hub-task fetch that decodes with the same
 * decoder (alerts.c): valid between calls of stills_fetch_pending(), NULL before stills_init(). */
uint8_t *stills_scratch(size_t *cap);

/* A copy of the tiles for the UI (lock-free for the caller: a spinlock copy). Returns the
 * number of tiles in use; *layout bumps whenever the set of cameras changes. */
unsigned stills_get_tiles(stills_tile_t out[BC_TILES_MAX], uint32_t *layout);

#ifdef __cplusplus
}
#endif
