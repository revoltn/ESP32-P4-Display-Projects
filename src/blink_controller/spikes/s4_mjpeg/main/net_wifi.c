/* SPDX-License-Identifier: MIT
 *
 * Spike S4: Wi-Fi station through esp_wifi_remote -> esp_hosted (SDIO) -> ESP32-C6.
 *
 * Written for the spike, following the pattern of src/bedside_clock/main/wifi_mgr.c:
 * every esp_wifi_* call is a blocking RPC to the C6, and esp_hosted 2.12's RPC layer
 * keeps its pending-response table without a lock, so one mutex serialises them all.
 * Connecting is asynchronous here: the result arrives as APP_EV_WIFI_UP / _DOWN and
 * the control task retries.
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_event.h"
#include "esp_hosted.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"

#include "app.h"

static const char *TAG = "net_wifi";

static SemaphoreHandle_t s_rpc;
static bool s_inited;
static volatile bool s_up;
static volatile int s_rssi;
static char s_ip[16] = "-";
static portMUX_TYPE s_ip_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_ps_on;   /* modem power save; off by default for a live stream */

static bool rpc_lock(uint32_t ms)
{
    return xSemaphoreTakeRecursive(s_rpc, pdMS_TO_TICKS(ms)) == pdTRUE;
}

static void rpc_unlock(void)
{
    xSemaphoreGiveRecursive(s_rpc);
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *d = data;
        int reason = d != NULL ? d->reason : -1;
        s_up = false;
        taskENTER_CRITICAL(&s_ip_mux);
        strlcpy(s_ip, "-", sizeof(s_ip));
        taskEXIT_CRITICAL(&s_ip_mux);
        ESP_LOGW(TAG, "disconnected, reason %d", reason);
        app_post(APP_EV_WIFI_DOWN, reason, 0);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = data;
        char ip[16];
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&ev->ip_info.ip));
        taskENTER_CRITICAL(&s_ip_mux);
        strlcpy(s_ip, ip, sizeof(s_ip));
        taskEXIT_CRITICAL(&s_ip_mux);
        s_up = true;
        ESP_LOGI(TAG, "connected, IP %s", ip);
        app_post(APP_EV_WIFI_UP, 0, 0);
    }
}

esp_err_t net_wifi_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }
    if (s_rpc == NULL) {
        s_rpc = xSemaphoreCreateRecursiveMutex();
        if (s_rpc == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    static esp_netif_t *netif;
    if (netif == NULL) {
        netif = esp_netif_create_default_wifi_sta();
        if (netif == NULL) {
            return ESP_FAIL;
        }
    }
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&cfg);   /* brings up the SDIO link to the C6 */
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_init failed (%s): the C6 co-processor is not answering",
                 esp_err_to_name(err));
        return err;
    }
    static bool handlers;
    if (!handlers) {
        err = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL, NULL);
        if (err == ESP_OK) {
            err = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL, NULL);
        }
        if (err != ESP_OK) {
            return err;
        }
        handlers = true;
    }
    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) {
        err = esp_wifi_start();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi start failed: %s", esp_err_to_name(err));
        return err;
    }

    esp_hosted_coprocessor_fwver_t fw;
    if (esp_hosted_get_coprocessor_fwversion(&fw) == ESP_OK) {
        ESP_LOGI(TAG, "C6 co-processor: esp_hosted %lu.%lu.%lu (host %d.%d.%d)",
                 (unsigned long)fw.major1, (unsigned long)fw.minor1, (unsigned long)fw.patch1,
                 ESP_HOSTED_VERSION_MAJOR_1, ESP_HOSTED_VERSION_MINOR_1, ESP_HOSTED_VERSION_PATCH_1);
        if (fw.major1 != ESP_HOSTED_VERSION_MAJOR_1 || fw.minor1 != ESP_HOSTED_VERSION_MINOR_1) {
            ESP_LOGW(TAG, "host and C6 versions differ: reflash the C6 with src/tool_c6_ota");
        }
    }
    s_inited = true;
    /* Modem power save delays downlink packets by up to a beacon interval; a live
     * stream wants it off. "ps on" on the console restores the IDF default. */
    net_wifi_power_save(false);
    return ESP_OK;
}

esp_err_t net_wifi_power_save(bool on)
{
    if (!s_inited || !rpc_lock(5000)) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = esp_wifi_set_ps(on ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE);
    rpc_unlock();
    if (err == ESP_OK) {
        s_ps_on = on;
        ESP_LOGI(TAG, "modem power save %s", on ? "on (WIFI_PS_MIN_MODEM)" : "off (WIFI_PS_NONE)");
    } else {
        ESP_LOGW(TAG, "esp_wifi_set_ps failed: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t net_wifi_connect(const char *ssid, const char *pass)
{
    esp_err_t err = net_wifi_init();
    if (err != ESP_OK) {
        return err;
    }
    if (ssid == NULL || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (!rpc_lock(10000)) {
        return ESP_ERR_TIMEOUT;
    }
    if (s_up) {
        esp_wifi_disconnect();   /* the DISCONNECTED event makes the control task retry */
    }
    wifi_config_t wc = { 0 };
    strlcpy((char *)wc.sta.ssid, ssid, sizeof(wc.sta.ssid));
    strlcpy((char *)wc.sta.password, pass, sizeof(wc.sta.password));
    wc.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    err = esp_wifi_set_config(WIFI_IF_STA, &wc);
    if (err == ESP_OK) {
        err = esp_wifi_connect();
    }
    rpc_unlock();
    ESP_LOGI(TAG, "connecting to \"%s\": %s", ssid, esp_err_to_name(err));
    return err;
}

void net_wifi_retry(void)
{
    if (!s_inited || s_up) {
        return;
    }
    if (rpc_lock(2000)) {
        esp_wifi_connect();
        rpc_unlock();
    }
}

bool net_wifi_is_up(void)
{
    return s_up;
}

void net_wifi_ip(char *out, size_t cap)
{
    taskENTER_CRITICAL(&s_ip_mux);
    strlcpy(out, s_ip, cap);
    taskEXIT_CRITICAL(&s_ip_mux);
}

int net_wifi_rssi(bool refresh)
{
    if (!s_up) {
        return 0;
    }
    if (refresh && rpc_lock(500)) {
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            s_rssi = ap.rssi;
        }
        rpc_unlock();
    }
    return s_rssi;
}
