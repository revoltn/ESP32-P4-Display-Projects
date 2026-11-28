/* Wi-Fi via esp_wifi_remote -> esp_hosted SDIO (slot 1) -> ESP32-C6.
 *
 * Provenance: adapted from src/bedside_clock/main/wifi_mgr.c in this repository (MIT, same
 * author). Kept: the recursive lock around every esp_wifi_* RPC, the one-shot resources
 * that survive a failed init, the retry-on-disconnect logic and the coprocessor version
 * check. Dropped: the UI hooks, the settings module, the background reconnect timer and
 * the worker queue. Added: credentials in this spike's own NVS namespace, timing of the
 * link bring-up, counters, and the option to keep the SD card off the shared SDMMC
 * controller while the coprocessor link starts.
 */
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "esp_event.h"
#include "esp_hosted.h"
#include "esp_hosted_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "nvs.h"

#include "common.h"
#include "evt.h"
#include "sd_trace.h"
#include "wifi_link.h"

static const char *TAG = "wifi_link";

#define MAX_RETRY          3
#define CONNECT_TIMEOUT_MS 20000

#define BIT_GOT_IP BIT0
#define BIT_FAIL   BIT1

#define NVS_KEY_SSID "wifi_ssid"
#define NVS_KEY_PASS "wifi_pass"

static EventGroupHandle_t s_ev;
static bool s_inited;
static volatile bool s_connected;
static volatile bool s_joined_once;       /* keep reconnecting after a drop */
static volatile bool s_manual_disconnect; /* suppress the handler on our own disconnect */
static int s_retry;
static int s_last_reason;
static uint32_t s_drops;
static uint32_t s_hosted_failures;
static int64_t s_link_up_us; /* how long esp_wifi_init + start took */
static char s_ip[16] = "-";
static portMUX_TYPE s_ip_mux = portMUX_INITIALIZER_UNLOCKED;
static char s_ssid[33];
static char s_pass[65];
static esp_hosted_coprocessor_fwver_t s_fwver;
static bool s_fwver_ok;

/* ---------- RPC serialization ----------
 * Every esp_wifi_* call here is a blocking RPC to the C6 over esp_hosted. esp_hosted
 * 2.12's rpc_core keeps its pending-response table without a lock, so two tasks issuing
 * RPCs at once can corrupt a slot (bedside_clock's core dump of 2026-09-06 was
 * hosted_destroy_semaphore(NULL)). One recursive mutex around every RPC closes that. It is
 * not held across the 20 s connect wait, so the event task's retry can still get in. */
static SemaphoreHandle_t s_rpc_mtx;

static bool rpc_lock(uint32_t timeout_ms)
{
    if (s_rpc_mtx == NULL) {
        return false;
    }
    TickType_t ticks = (timeout_ms == portMAX_DELAY) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    return xSemaphoreTakeRecursive(s_rpc_mtx, ticks) == pdTRUE;
}

static void rpc_unlock(void)
{
    xSemaphoreGiveRecursive(s_rpc_mtx);
}

void wifi_link_ip(char *out, size_t cap)
{
    taskENTER_CRITICAL(&s_ip_mux);
    strlcpy(out, s_ip, cap);
    taskEXIT_CRITICAL(&s_ip_mux);
}

/* ---------------------------------------------------------------- credentials */

static void creds_load(void)
{
    nvs_handle_t h;
    s_ssid[0] = '\0';
    s_pass[0] = '\0';
    if (nvs_open(S1_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t len = sizeof(s_ssid);
    if (nvs_get_str(h, NVS_KEY_SSID, s_ssid, &len) != ESP_OK) {
        s_ssid[0] = '\0';
    }
    len = sizeof(s_pass);
    if (nvs_get_str(h, NVS_KEY_PASS, s_pass, &len) != ESP_OK) {
        s_pass[0] = '\0';
    }
    nvs_close(h);
}

esp_err_t wifi_link_set_credentials(const char *ssid, const char *pass)
{
    if (ssid == NULL || ssid[0] == '\0' || strlen(ssid) > 32 || (pass != NULL && strlen(pass) > 64)) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(S1_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(h, NVS_KEY_SSID, ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(h, NVS_KEY_PASS, pass != NULL ? pass : "");
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err == ESP_OK) {
        strlcpy(s_ssid, ssid, sizeof(s_ssid));
        strlcpy(s_pass, pass != NULL ? pass : "", sizeof(s_pass));
    }
    return err;
}

esp_err_t wifi_link_forget(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(S1_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    nvs_erase_key(h, NVS_KEY_SSID);
    nvs_erase_key(h, NVS_KEY_PASS);
    err = nvs_commit(h);
    nvs_close(h);
    s_ssid[0] = '\0';
    memset(s_pass, 0, sizeof(s_pass));
    return err;
}

bool wifi_link_have_credentials(void)
{
    return s_ssid[0] != '\0';
}

/* ---------------------------------------------------------------- events */

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const bool was_up = s_connected;
        s_connected = false;
        /* the reason code separates wrong-password (AUTH_FAIL / HANDSHAKE_TIMEOUT) from
         * AP-not-found / AP-rebooted */
        const wifi_event_sta_disconnected_t *d = data;
        s_last_reason = d != NULL ? d->reason : -1;
        ESP_LOGI(TAG, "disconnected, reason %d%s", s_last_reason, s_manual_disconnect ? " (ours)" : "");
        if (was_up && !s_manual_disconnect) {
            s_drops++;
            evt_log("WIFI", "DROPPED reason %d", s_last_reason);
        }
        if (s_manual_disconnect) {
            s_manual_disconnect = false;
            return;
        }
        if (s_joined_once || s_retry < MAX_RETRY) {
            s_retry++;
            /* system event task: never park it behind a long RPC elsewhere */
            if (rpc_lock(2000)) {
                esp_wifi_connect();
                rpc_unlock();
            } else {
                ESP_LOGW(TAG, "retry skipped: RPC busy");
            }
        } else {
            xEventGroupSetBits(s_ev, BIT_FAIL);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = data;
        char ip[16];
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&ev->ip_info.ip));
        taskENTER_CRITICAL(&s_ip_mux);
        strlcpy(s_ip, ip, sizeof(s_ip));
        taskEXIT_CRITICAL(&s_ip_mux);
        s_connected = true;
        s_joined_once = true;
        s_retry = 0;
        evt_log("WIFI", "connected ip %s", ip);
        xEventGroupSetBits(s_ev, BIT_GOT_IP);
    }
}

/* What esp_hosted itself reports about the SDIO link to the coprocessor. A transport
 * failure is the "esp_hosted error" spike S1 must not see; with the default
 * CONFIG_ESP_HOSTED_TRANSPORT_RESTART_ON_FAILURE=y the library restarts the whole chip
 * right after posting it, so the boot journal (diag.c) is the reliable witness. */
static void hosted_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)data;
    switch (id) {
    case ESP_HOSTED_EVENT_CP_INIT:
        evt_log("WIFI", "hosted: coprocessor init event");
        break;
    case ESP_HOSTED_EVENT_TRANSPORT_FAILURE:
        s_hosted_failures++;
        evt_log("WIFI", "hosted: TRANSPORT FAILURE");
        ESP_LOGE(TAG, "esp_hosted TRANSPORT FAILURE (count %lu)", (unsigned long)s_hosted_failures);
        break;
    case ESP_HOSTED_EVENT_TRANSPORT_UP:
        evt_log("WIFI", "hosted: transport up");
        break;
    case ESP_HOSTED_EVENT_TRANSPORT_DOWN:
        evt_log("WIFI", "hosted: transport down");
        break;
    default:
        break;
    }
}

void wifi_link_boot(void)
{
    if (s_rpc_mtx == NULL) {
        s_rpc_mtx = xSemaphoreCreateRecursiveMutex();
    }
    if (s_ev == NULL) {
        s_ev = xEventGroupCreate();
    }
    creds_load();
    esp_event_handler_instance_register(ESP_HOSTED_EVENT, ESP_EVENT_ANY_ID, hosted_event_handler, NULL, NULL);
}

/* ---------------------------------------------------------------- bring-up */

/* One-shot resources that must survive a failed init: a retry must not create a second
 * default netif (that aborts) or double-register the handlers. */
static esp_netif_t *s_netif;
static bool s_handlers_registered;

/* caller holds the RPC lock */
static bool init_locked(void)
{
    if (s_inited) {
        return true;
    }
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        printf("[wifi] esp_netif_init failed: %s\n", esp_err_to_name(err));
        return false;
    }
    if (s_netif == NULL) {
        s_netif = esp_netif_create_default_wifi_sta();
        if (s_netif == NULL) {
            printf("[wifi] netif create failed\n");
            return false;
        }
    }

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    /* Brings up the esp_hosted SDIO link to the C6: resets the coprocessor, runs the SDIO
     * card init on slot 1 and reprograms the shared SDMMC controller's clock. */
    err = esp_wifi_init(&cfg);
    if (err != ESP_OK) {
        printf("[wifi] esp_wifi_init FAILED (%s): the C6 coprocessor is not responding\n", esp_err_to_name(err));
        return false;
    }
    if (!s_handlers_registered) {
        err = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, NULL);
        if (err == ESP_OK) {
            err = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL,
                                                      NULL);
        }
        if (err != ESP_OK) {
            printf("[wifi] event handler register failed: %s\n", esp_err_to_name(err));
            return false;
        }
        s_handlers_registered = true;
    }
    /* Do not overwrite whatever network the coprocessor has stored for bedside_clock. */
    err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_set_storage(RAM): %s (continuing)", esp_err_to_name(err));
    }
    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK) {
        printf("[wifi] esp_wifi_set_mode failed: %s\n", esp_err_to_name(err));
        return false;
    }
    err = esp_wifi_start();
    if (err != ESP_OK) {
        printf("[wifi] esp_wifi_start failed: %s\n", esp_err_to_name(err));
        return false;
    }

    if (esp_hosted_get_coprocessor_fwversion(&s_fwver) == ESP_OK) {
        s_fwver_ok = true;
        if (s_fwver.major1 != ESP_HOSTED_VERSION_MAJOR_1 || s_fwver.minor1 != ESP_HOSTED_VERSION_MINOR_1) {
            /* A host/slave major.minor mismatch can time out Wi-Fi RPCs; reflash the C6
             * with src/tool_c6_ota. */
            printf("[wifi] WARNING: C6 runs esp_hosted %lu.%lu.%lu, this host is %d.%d.%d: reflash the "
                   "coprocessor (src/tool_c6_ota)\n",
                   (unsigned long)s_fwver.major1, (unsigned long)s_fwver.minor1, (unsigned long)s_fwver.patch1,
                   ESP_HOSTED_VERSION_MAJOR_1, ESP_HOSTED_VERSION_MINOR_1, ESP_HOSTED_VERSION_PATCH_1);
        }
    }
    s_inited = true;
    return true;
}

bool wifi_link_up(bool hold_sd)
{
    if (s_inited) {
        printf("[wifi] coprocessor link is already up\n");
        return true;
    }
    if (!rpc_lock(portMAX_DELAY)) {
        return false;
    }
    if (hold_sd) {
        sd_trace_hold(true);
    }
    const int64_t t0 = s1_now_us();
    const bool ok = init_locked();
    s_link_up_us = s1_now_us() - t0;
    if (hold_sd) {
        sd_trace_hold(false);
    }
    rpc_unlock();

    evt_log("WIFI", "link up %s in %lld ms hold_sd=%d", ok ? "ok" : "FAILED", (long long)(s_link_up_us / 1000),
            hold_sd);
    if (ok) {
        printf("[wifi] coprocessor link up in %lld ms%s", (long long)(s_link_up_us / 1000),
               hold_sd ? " (card transactions were held off meanwhile)" : "");
        if (s_fwver_ok) {
            printf("; C6 firmware esp_hosted %lu.%lu.%lu", (unsigned long)s_fwver.major1,
                   (unsigned long)s_fwver.minor1, (unsigned long)s_fwver.patch1);
        }
        printf("\n");
    }
    return ok;
}

/* caller holds the RPC lock */
static bool apply_sta_config(const char *ssid, const char *pass)
{
    wifi_config_t wc = { 0 };
    strlcpy((char *)wc.sta.ssid, ssid, sizeof(wc.sta.ssid));
    strlcpy((char *)wc.sta.password, pass, sizeof(wc.sta.password));
    wc.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    return esp_wifi_set_config(WIFI_IF_STA, &wc) == ESP_OK;
}

bool wifi_link_join(void)
{
    if (!wifi_link_have_credentials()) {
        printf("[wifi] no credentials stored: wifi set <ssid> [password]\n");
        return false;
    }
    if (!s_inited && !wifi_link_up(false)) {
        return false;
    }
    if (s_connected) {
        char ip[16];
        wifi_link_ip(ip, sizeof(ip));
        printf("[wifi] already connected, IP %s\n", ip);
        return true;
    }

    s_retry = 0;
    s_joined_once = false;
    xEventGroupClearBits(s_ev, BIT_GOT_IP | BIT_FAIL);
    printf("[wifi] connecting to \"%s\" ...\n", s_ssid);
    const int64_t t0 = s1_now_us();

    esp_err_t err = ESP_FAIL;
    if (rpc_lock(portMAX_DELAY)) {
        err = apply_sta_config(s_ssid, s_pass) ? ESP_OK : ESP_FAIL;
        if (err == ESP_OK) {
            err = esp_wifi_connect();
        }
        rpc_unlock(); /* not held across the wait: the event task retries */
    }
    if (err != ESP_OK) {
        printf("[wifi] connect request failed: %s\n", esp_err_to_name(err));
        return false;
    }

    const EventBits_t bits = xEventGroupWaitBits(s_ev, BIT_GOT_IP | BIT_FAIL, pdTRUE, pdFALSE,
                                                 pdMS_TO_TICKS(CONNECT_TIMEOUT_MS));
    if (bits & BIT_GOT_IP) {
        char ip[16];
        wifi_link_ip(ip, sizeof(ip));
        printf("[wifi] connected to \"%s\" in %lld ms, IP %s\n", s_ssid, (long long)((s1_now_us() - t0) / 1000), ip);
        return true;
    }
    printf("[wifi] could not connect to \"%s\" (last disconnect reason %d; 15 or 2 = wrong password, "
           "201 = network not found)\n", s_ssid, s_last_reason);
    /* give up cleanly; the flag must not outlive our own disconnect event */
    s_manual_disconnect = true;
    if (rpc_lock(portMAX_DELAY)) {
        esp_wifi_disconnect();
        rpc_unlock();
    }
    vTaskDelay(pdMS_TO_TICKS(500));
    s_manual_disconnect = false;
    return false;
}

void wifi_link_leave(void)
{
    if (!s_inited) {
        return;
    }
    s_joined_once = false;
    s_manual_disconnect = true;
    if (rpc_lock(portMAX_DELAY)) {
        esp_wifi_disconnect();
        rpc_unlock();
    }
    s_connected = false;
    vTaskDelay(pdMS_TO_TICKS(500));
    s_manual_disconnect = false;
    evt_log("WIFI", "left on request");
}

bool wifi_link_is_connected(void)
{
    return s_connected;
}

/* ---------------------------------------------------------------- reports */

void wifi_link_scan_print(void)
{
    if (!s_inited && !wifi_link_up(false)) {
        return;
    }
    if (!rpc_lock(portMAX_DELAY)) {
        return;
    }
    wifi_scan_config_t sc = { 0 };
    esp_err_t err = esp_wifi_scan_start(&sc, true /* block */);
    if (err != ESP_OK) {
        rpc_unlock();
        printf("[wifi] scan failed: %s\n", esp_err_to_name(err));
        return;
    }
    uint16_t n = 0;
    esp_wifi_scan_get_ap_num(&n);
    if (n == 0) {
        esp_wifi_clear_ap_list();
        rpc_unlock();
        printf("[wifi] no networks found\n");
        return;
    }
    enum { MAX_AP = 20 };
    static wifi_ap_record_t recs[MAX_AP];
    if (n > MAX_AP) {
        n = MAX_AP;
    }
    err = esp_wifi_scan_get_ap_records(&n, recs);
    rpc_unlock();
    if (err != ESP_OK) {
        printf("[wifi] reading the scan result failed: %s\n", esp_err_to_name(err));
        return;
    }
    for (int i = 0; i < n; i++) {
        printf("  %4d dBm  ch %2d  %s  \"%s\"\n", recs[i].rssi, recs[i].primary,
               recs[i].authmode == WIFI_AUTH_OPEN ? "open" : "secured", (const char *)recs[i].ssid);
    }
}

void wifi_link_print_brief(void)
{
    char ip[16];
    wifi_link_ip(ip, sizeof(ip));
    printf("wifi: link %s, %s%s%s, drops %lu, esp_hosted transport failures %lu\n", s_inited ? "up" : "down",
           s_connected ? "connected, IP " : "not connected", s_connected ? ip : "",
           wifi_link_have_credentials() ? "" : " (no credentials stored)", (unsigned long)s_drops,
           (unsigned long)s_hosted_failures);
}

void wifi_link_print_status(void)
{
    wifi_link_print_brief();
    printf("  stored network: %s%s%s\n", s_ssid[0] ? "\"" : "(none)", s_ssid, s_ssid[0] ? "\"" : "");
    if (s_inited) {
        printf("  coprocessor link came up in %lld ms", (long long)(s_link_up_us / 1000));
        if (s_fwver_ok) {
            printf("; C6 esp_hosted %lu.%lu.%lu, host library %d.%d.%d", (unsigned long)s_fwver.major1,
                   (unsigned long)s_fwver.minor1, (unsigned long)s_fwver.patch1, ESP_HOSTED_VERSION_MAJOR_1,
                   ESP_HOSTED_VERSION_MINOR_1, ESP_HOSTED_VERSION_PATCH_1);
        }
        printf("\n");
    }
    if (s_connected && rpc_lock(1000)) {
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            printf("  access point \"%s\", channel %d, RSSI %d dBm\n", (const char *)ap.ssid, ap.primary, ap.rssi);
        }
        rpc_unlock();
    }
    printf("  last disconnect reason: %d\n", s_last_reason);
}
