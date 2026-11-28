/* Boot steps 5-7. See boot_seq.h.
 * SPDX-License-Identifier: MIT
 *
 *   Step 1  NVS, crash counter, event journal                 app_main
 *   Step 2  LDO channel 4, SD card init, transaction wrapper   app_main (clip_scan_boot_drive)
 *   Step 3  USB drive started, safe flags asserted             app_main, target 1.5 s after reset
 *   Step 4  display, LVGL, status screen                       app_main
 *   Step 5  Wi-Fi through the C6                               here
 *   Step 6  hub registration, configuration, events channel    here (the hub task does the work)
 *   Step 7  clip scan and upload                               here
 *   Step 8  live view: buffers, tasks, the codec opened once  here (live_init)
 *
 * Safe mode (three crashes in a row) runs steps 1-5 and the diagnostics page only. The drive
 * task (card retries, USB) runs in every mode. */
#include "freertos/FreeRTOS.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"

#include "alerts.h"
#include "app.h"
#include "boot_seq.h"
#include "clip_scan.h"
#include "clip_upload.h"
#include "clock_sync.h"
#include "evlog.h"
#include "hub_events.h"
#include "live_session.h"
#include "settings.h"
#include "stills.h"
#include "usb_host_port.h"
#include "wifi_mgr.h"

static const char *TAG = "boot_seq";

static void sntp_job(void *arg)
{
    (void)arg;
    clock_sync_start();
}

/* Event task: keep it short, the work goes to the worker. */
static void got_ip(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)id;
    (void)data;
    app_run_async(sntp_job, NULL);
}

static void boot_job(void *arg)
{
    const bool safe_mode = arg != NULL;

    /* --- step 5: Wi-Fi --- */
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, got_ip, NULL, NULL);
    if (settings_have_wifi()) {
        if (wifi_mgr_autoconnect()) {
            clock_sync_start();
        }
    } else {
        evlog_warn(EV_WIFI, "not provisioned: see the status screen");
    }

    if (safe_mode) {
        evlog_warn(EV_BOOT, "safe mode: no hub link, no scan, no upload");
        return;
    }

    /* --- step 6: the hub link (registration, configuration, events) --- */
    hub_events_load_cached_config();
    if (stills_init() != ESP_OK) {
        ESP_LOGW(TAG, "stills unavailable; the tiles show names only");
    }
    if (alerts_init() != ESP_OK) {
        ESP_LOGW(TAG, "banner picture buffers unavailable; alerts show without a picture");
    }
    if (hub_events_start() != ESP_OK) {
        evlog_err(EV_HUB, "hub link task not started");
    }

    /* --- step 7: clip scan and upload --- */
    clip_scan_enable();
    if (clip_upload_init() != ESP_OK || clip_upload_start() != ESP_OK) {
        evlog_err(EV_CLIP, "uploader not started");
    }

    /* --- step 8: live view. The codec is opened here, once, after the drive, the UI and the hub
     * link are up (3.5, 3.9); a failure leaves live view off or silent, nothing else. --- */
    if (live_init() != ESP_OK) {
        ESP_LOGW(TAG, "live view unavailable");
    }

    /* --- step 9: USB host on the spare socket (a dongle there is surveyed and journaled) --- */
#if CONFIG_BLINK_USB_HOST_PORT
    usb_host_port_start();
#endif
    evlog(EV_BOOT, "running (%s)", app_version());
}

void boot_seq_start(bool safe_mode)
{
    if (!app_run_async(boot_job, safe_mode ? (void *)1 : NULL)) {
        boot_job(safe_mode ? (void *)1 : NULL);
    }
}
