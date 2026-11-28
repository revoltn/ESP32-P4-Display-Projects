/* SPDX-License-Identifier: MIT
 *
 * Spike S4: the few values that survive a reboot. Wi-Fi credentials and the PC
 * address are typed on the serial console and live only in NVS.
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "nvs.h"

#include "app.h"

static const char *TAG = "settings";
#define NS "s4"

static s4_settings_t s_cfg = {
    .port = 8765,
    .key = "s4-spike",
    .quality = 60,
    .fps = 15,
};
static SemaphoreHandle_t s_mtx;

static void lock(void)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s_mtx);
}

static void get_str(nvs_handle_t h, const char *key, char *out, size_t cap)
{
    size_t len = cap;
    if (nvs_get_str(h, key, out, &len) != ESP_OK) {
        /* keep the compiled-in default */
    }
}

void settings_load(void)
{
    s_mtx = xSemaphoreCreateMutex();
    configASSERT(s_mtx);
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGI(TAG, "no stored settings yet");
        return;
    }
    get_str(h, "ssid", s_cfg.ssid, sizeof(s_cfg.ssid));
    get_str(h, "pass", s_cfg.pass, sizeof(s_cfg.pass));
    get_str(h, "host", s_cfg.host, sizeof(s_cfg.host));
    get_str(h, "key", s_cfg.key, sizeof(s_cfg.key));
    uint16_t port;
    if (nvs_get_u16(h, "port", &port) == ESP_OK && port != 0) {
        s_cfg.port = port;
    }
    uint8_t v;
    if (nvs_get_u8(h, "q", &v) == ESP_OK && v >= 50 && v <= 70) {
        s_cfg.quality = v;
    }
    if (nvs_get_u8(h, "fps", &v) == ESP_OK && v >= 10 && v <= 25) {
        s_cfg.fps = v;
    }
    nvs_close(h);
    /* the password is never logged */
    ESP_LOGI(TAG, "ssid \"%s\" (%s), PC %s:%u, quality %u, %u fps", s_cfg.ssid,
             s_cfg.pass[0] ? "password stored" : "no password",
             s_cfg.host[0] ? s_cfg.host : "<not set>", s_cfg.port, s_cfg.quality, s_cfg.fps);
}

void settings_get(s4_settings_t *out)
{
    lock();
    *out = s_cfg;
    unlock();
}

static esp_err_t commit(nvs_handle_t h, esp_err_t err)
{
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS write failed: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t settings_set_wifi(const char *ssid, const char *pass)
{
    if (strlen(ssid) >= sizeof(s_cfg.ssid) || strlen(pass) >= sizeof(s_cfg.pass)) {
        return ESP_ERR_INVALID_SIZE;
    }
    lock();
    strlcpy(s_cfg.ssid, ssid, sizeof(s_cfg.ssid));
    strlcpy(s_cfg.pass, pass, sizeof(s_cfg.pass));
    unlock();
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(h, "ssid", ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(h, "pass", pass);
    }
    return commit(h, err);
}

esp_err_t settings_set_host(const char *host, uint16_t port)
{
    if (strlen(host) >= sizeof(s_cfg.host) || port == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    strlcpy(s_cfg.host, host, sizeof(s_cfg.host));
    s_cfg.port = port;
    unlock();
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(h, "host", host);
    if (err == ESP_OK) {
        err = nvs_set_u16(h, "port", port);
    }
    return commit(h, err);
}

esp_err_t settings_set_key(const char *key)
{
    if (strlen(key) >= sizeof(s_cfg.key)) {
        return ESP_ERR_INVALID_SIZE;
    }
    lock();
    strlcpy(s_cfg.key, key, sizeof(s_cfg.key));
    unlock();
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    return commit(h, nvs_set_str(h, "key", key));
}

esp_err_t settings_set_stream(uint8_t quality, uint8_t fps)
{
    lock();
    s_cfg.quality = quality;
    s_cfg.fps = fps;
    unlock();
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u8(h, "q", quality);
    if (err == ESP_OK) {
        err = nvs_set_u8(h, "fps", fps);
    }
    return commit(h, err);
}
