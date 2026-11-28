/* Device-local settings in NVS. See settings.h.
 * SPDX-License-Identifier: MIT */
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "nvs.h"

#include "app.h"
#include "evlog.h"
#include "settings.h"

static const char *TAG = "settings";

#define K_SSID  "wifi_ssid"
#define K_PASS  "wifi_pass"
#define K_URL   "hub_url"
#define K_ID    "dev_id"
#define K_KEY   "dev_key"
#define K_USBID "usb_id"
#define K_USBUA "usb_ua"
#define K_VOL   "live_vol"

static settings_t s_set;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static void load_str(nvs_handle_t h, const char *key, char *out, size_t cap)
{
    size_t len = cap;
    if (nvs_get_str(h, key, out, &len) != ESP_OK) {
        out[0] = '\0';
    }
}

void settings_init(void)
{
    settings_t s;
    memset(&s, 0, sizeof(s));
    s.usb_identity = -1;
    s.usb_ua_on_attach = -1;
    s.live_volume = -1;
    nvs_handle_t h;
    if (nvs_open(APP_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        load_str(h, K_SSID, s.wifi_ssid, sizeof(s.wifi_ssid));
        load_str(h, K_PASS, s.wifi_pass, sizeof(s.wifi_pass));
        load_str(h, K_URL, s.hub_url, sizeof(s.hub_url));
        load_str(h, K_ID, s.dev_id, sizeof(s.dev_id));
        load_str(h, K_KEY, s.dev_key, sizeof(s.dev_key));
        int8_t v;
        if (nvs_get_i8(h, K_USBID, &v) == ESP_OK) {
            s.usb_identity = v;
        }
        if (nvs_get_i8(h, K_USBUA, &v) == ESP_OK) {
            s.usb_ua_on_attach = v;
        }
        if (nvs_get_i8(h, K_VOL, &v) == ESP_OK && v >= 0 && v <= 100) {
            s.live_volume = v;
        }
        nvs_close(h);
    }
    s.generation = 1;
    taskENTER_CRITICAL(&s_mux);
    s_set = s;
    taskEXIT_CRITICAL(&s_mux);
    ESP_LOGI(TAG, "Wi-Fi %s, hub %s, device id %s, key %s", s.wifi_ssid[0] ? "set" : "not set",
             s.hub_url[0] ? s.hub_url : "not set", s.dev_id[0] ? s.dev_id : "not set",
             s.dev_key[0] ? "set" : "not set");
}

void settings_get(settings_t *out)
{
    taskENTER_CRITICAL(&s_mux);
    *out = s_set;
    taskEXIT_CRITICAL(&s_mux);
}

uint32_t settings_generation(void)
{
    uint32_t g;
    taskENTER_CRITICAL(&s_mux);
    g = s_set.generation;
    taskEXIT_CRITICAL(&s_mux);
    return g;
}

bool settings_provisioned(void)
{
    bool ok;
    taskENTER_CRITICAL(&s_mux);
    ok = s_set.wifi_ssid[0] != '\0' && s_set.hub_url[0] != '\0' && s_set.dev_id[0] != '\0' &&
         s_set.dev_key[0] != '\0';
    taskEXIT_CRITICAL(&s_mux);
    return ok;
}

bool settings_have_wifi(void)
{
    bool ok;
    taskENTER_CRITICAL(&s_mux);
    ok = s_set.wifi_ssid[0] != '\0';
    taskEXIT_CRITICAL(&s_mux);
    return ok;
}

/* ---------- writing ---------- */

static esp_err_t write_str(const char *key, const char *value)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(APP_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = (value != NULL && value[0] != '\0') ? nvs_set_str(h, key, value) : nvs_erase_key(h, key);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static esp_err_t write_i8(const char *key, int8_t v)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(APP_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = (v < 0) ? nvs_erase_key(h, key) : nvs_set_i8(h, key, v);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static bool printable(const char *s, bool allow_space)
{
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
        if (*p < 0x20 || *p == 0x7F || (!allow_space && *p == ' ')) {
            return false;
        }
    }
    return true;
}

esp_err_t settings_set_wifi(const char *ssid, const char *pass)
{
    if (ssid == NULL || ssid[0] == '\0' || strlen(ssid) >= SET_SSID_MAX ||
        (pass != NULL && (strlen(pass) >= SET_PASS_MAX || (pass[0] != '\0' && strlen(pass) < 8)))) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = write_str(K_SSID, ssid);
    if (err == ESP_OK) {
        err = write_str(K_PASS, pass != NULL ? pass : "");
    }
    if (err == ESP_OK) {
        taskENTER_CRITICAL(&s_mux);
        strlcpy(s_set.wifi_ssid, ssid, sizeof(s_set.wifi_ssid));
        strlcpy(s_set.wifi_pass, pass != NULL ? pass : "", sizeof(s_set.wifi_pass));
        s_set.generation++;
        taskEXIT_CRITICAL(&s_mux);
        evlog(EV_WIFI, "Wi-Fi network set");
    }
    return err;
}

bool settings_parse_hub_url(const char *url, char *host, size_t host_cap, int *port)
{
    if (url == NULL || strncmp(url, "http://", 7) != 0) {
        return false;
    }
    const char *h = url + 7;
    size_t n = strcspn(h, ":/");
    if (n == 0 || n >= host_cap) {
        return false;
    }
    memcpy(host, h, n);
    host[n] = '\0';
    *port = 80;
    if (h[n] == ':') {
        char *end = NULL;
        long p = strtol(h + n + 1, &end, 10);
        if (end == h + n + 1 || p < 1 || p > 65535 || (*end != '\0' && *end != '/')) {
            return false;
        }
        *port = (int)p;
        h = end;
    } else {
        h += n;
    }
    /* nothing but an optional trailing slash after host[:port] */
    return h[0] == '\0' || (h[0] == '/' && h[1] == '\0');
}

esp_err_t settings_set_hub_url(const char *url)
{
    char host[64];
    int port;
    char clean[SET_URL_MAX];
    if (url == NULL || strlen(url) >= SET_URL_MAX || !printable(url, false) ||
        !settings_parse_hub_url(url, host, sizeof(host), &port)) {
        return ESP_ERR_INVALID_ARG;
    }
    strlcpy(clean, url, sizeof(clean));
    size_t len = strlen(clean);
    if (len > 0 && clean[len - 1] == '/') {
        clean[len - 1] = '\0';
    }
    esp_err_t err = write_str(K_URL, clean);
    if (err == ESP_OK) {
        taskENTER_CRITICAL(&s_mux);
        strlcpy(s_set.hub_url, clean, sizeof(s_set.hub_url));
        s_set.generation++;
        taskEXIT_CRITICAL(&s_mux);
        evlog(EV_HUB, "hub address set");
    }
    return err;
}

esp_err_t settings_set_device_id(const char *id)
{
    /* The hub's id rule: ^[a-z0-9][a-z0-9_-]{0,63}$ */
    if (id == NULL || id[0] == '\0' || strlen(id) >= SET_ID_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    for (const char *p = id; *p != '\0'; p++) {
        bool ok = (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') ||
                  (p != id && (*p == '_' || *p == '-'));
        if (!ok) {
            return ESP_ERR_INVALID_ARG;
        }
    }
    esp_err_t err = write_str(K_ID, id);
    if (err == ESP_OK) {
        taskENTER_CRITICAL(&s_mux);
        strlcpy(s_set.dev_id, id, sizeof(s_set.dev_id));
        s_set.generation++;
        taskEXIT_CRITICAL(&s_mux);
        evlog(EV_HUB, "device id set");
    }
    return err;
}

esp_err_t settings_set_device_key(const char *key)
{
    if (key == NULL || key[0] == '\0' || strlen(key) >= SET_KEY_MAX || !printable(key, false)) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = write_str(K_KEY, key);
    if (err == ESP_OK) {
        taskENTER_CRITICAL(&s_mux);
        strlcpy(s_set.dev_key, key, sizeof(s_set.dev_key));
        s_set.generation++;
        taskEXIT_CRITICAL(&s_mux);
        evlog(EV_HUB, "device key set");
    }
    return err;
}

esp_err_t settings_set_usb_identity(int8_t id)
{
    if (id < -1 || id > 2) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = write_i8(K_USBID, id);
    if (err == ESP_OK) {
        taskENTER_CRITICAL(&s_mux);
        s_set.usb_identity = id;
        s_set.generation++;
        taskEXIT_CRITICAL(&s_mux);
    }
    return err;
}

esp_err_t settings_set_usb_ua(int8_t on)
{
    if (on < -1 || on > 1) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = write_i8(K_USBUA, on);
    if (err == ESP_OK) {
        taskENTER_CRITICAL(&s_mux);
        s_set.usb_ua_on_attach = on;
        s_set.generation++;
        taskEXIT_CRITICAL(&s_mux);
    }
    return err;
}

esp_err_t settings_set_live_volume(int8_t volume)
{
    if (volume < 0 || volume > 100) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = write_i8(K_VOL, volume);
    if (err == ESP_OK) {
        taskENTER_CRITICAL(&s_mux);
        s_set.live_volume = volume;
        taskEXIT_CRITICAL(&s_mux);
    }
    return err;
}

int settings_live_volume(void)
{
    int v;
    taskENTER_CRITICAL(&s_mux);
    v = s_set.live_volume;
    taskEXIT_CRITICAL(&s_mux);
    return v >= 0 ? v : SET_VOLUME_DEFAULT;
}

esp_err_t settings_forget_all(void)
{
    static const char *const keys[] = { K_SSID, K_PASS, K_URL, K_ID, K_KEY };
    esp_err_t first = ESP_OK;
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        esp_err_t err = write_str(keys[i], "");
        if (err != ESP_OK && first == ESP_OK) {
            first = err;
        }
    }
    taskENTER_CRITICAL(&s_mux);
    s_set.wifi_ssid[0] = s_set.wifi_pass[0] = s_set.hub_url[0] = s_set.dev_id[0] = '\0';
    memset(s_set.dev_key, 0, sizeof(s_set.dev_key));
    s_set.generation++;
    taskEXIT_CRITICAL(&s_mux);
    evlog(EV_HUB, "provisioning erased");
    return first;
}
