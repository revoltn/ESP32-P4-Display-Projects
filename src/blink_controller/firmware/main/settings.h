/* Device-local settings in NVS (technical approach 3.10): what the display needs before it can
 * reach the hub at all, plus the spike S2 switches. Everything else is hub configuration.
 * SPDX-License-Identifier: MIT
 *
 * Nothing here has a default value that is a real credential: an unprovisioned display shows
 * how to provision it over the serial console. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SET_SSID_MAX   33
#define SET_PASS_MAX   65
#define SET_URL_MAX    96
#define SET_ID_MAX     65
#define SET_KEY_MAX    129

typedef struct {
    char     wifi_ssid[SET_SSID_MAX];
    char     wifi_pass[SET_PASS_MAX];
    char     hub_url[SET_URL_MAX];      /* "http://host:port", no trailing slash */
    char     dev_id[SET_ID_MAX];        /* X-Device-Id */
    char     dev_key[SET_KEY_MAX];      /* X-Api-Key */
    int8_t   usb_identity;              /* -1 = the Kconfig default, else usb_identity_t */
    int8_t   usb_ua_on_attach;          /* -1 = the Kconfig default, 0, 1 */
    int8_t   live_volume;               /* live view speaker volume 0..100, -1 = SET_VOLUME_DEFAULT */
    uint32_t generation;                /* bumped by every change (the hub task re-registers) */
} settings_t;

#define SET_VOLUME_DEFAULT 60

/* Load from NVS. Call from app_main (internal stack). */
void settings_init(void);

/* A consistent copy. Safe from any task (no flash access). */
void settings_get(settings_t *out);
uint32_t settings_generation(void);

/* Wi-Fi, hub address, device id and key are all set. */
bool settings_provisioned(void);
/* The Wi-Fi part only. */
bool settings_have_wifi(void);

/* Setters validate, write NVS and bump the generation. Internal-stack tasks only (console,
 * worker). ESP_ERR_INVALID_ARG for a value that cannot be right. */
esp_err_t settings_set_wifi(const char *ssid, const char *pass);
esp_err_t settings_set_hub_url(const char *url);
esp_err_t settings_set_device_id(const char *id);
esp_err_t settings_set_device_key(const char *key);
esp_err_t settings_set_usb_identity(int8_t id);
esp_err_t settings_set_usb_ua(int8_t on);
/* Live view volume, 0..100. Does not bump the generation (nothing has to reconnect). */
esp_err_t settings_set_live_volume(int8_t volume);
/* The stored volume, or SET_VOLUME_DEFAULT. Safe from any task. */
int settings_live_volume(void);
/* Erase Wi-Fi and hub settings (not the journal, cursor or crash counter). */
esp_err_t settings_forget_all(void);

/* Split "http://host[:port]" into host and port. False if it is not that shape. */
bool settings_parse_hub_url(const char *url, char *host, size_t host_cap, int *port);

#ifdef __cplusplus
}
#endif
