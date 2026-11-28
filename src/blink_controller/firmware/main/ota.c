/* OTA readiness. See ota.h.
 * SPDX-License-Identifier: MIT */
#include <stdio.h>
#include "esp_log.h"
#include "esp_ota_ops.h"

#include "app.h"
#include "evlog.h"
#include "ota.h"

static const char *TAG = "ota";

static char s_running[40] = "?";
static bool s_pending;

static const char *state_str(esp_ota_img_states_t st)
{
    switch (st) {
    case ESP_OTA_IMG_NEW:            return "new";
    case ESP_OTA_IMG_PENDING_VERIFY: return "pending verify";
    case ESP_OTA_IMG_VALID:          return "valid";
    case ESP_OTA_IMG_INVALID:        return "invalid";
    case ESP_OTA_IMG_ABORTED:        return "aborted";
    default:                         return "undefined";
    }
}

void ota_boot_check(void)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
    if (run == NULL) {
        return;
    }
    if (esp_ota_get_state_partition(run, &st) != ESP_OK) {
        st = ESP_OTA_IMG_UNDEFINED;     /* a serial flash leaves no otadata entry */
    }
    s_pending = (st == ESP_OTA_IMG_PENDING_VERIFY);
    snprintf(s_running, sizeof(s_running), "%s (%s)", run->label, state_str(st));
    ESP_LOGI(TAG, "running %s", s_running);
    if (s_pending) {
        evlog(EV_BOOT, "new image on %s: proving itself", run->label);
    }
}

static void mark_job(void *arg)
{
    (void)arg;
    if (!s_pending) {
        return;
    }
    if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
        s_pending = false;
        evlog(EV_BOOT, "image marked good (USB up, hub heartbeat sent)");
    }
}

void ota_mark_good_async(void)
{
    if (s_pending) {
        app_run_async(mark_job, NULL);
    }
}

const char *ota_running_str(void)
{
    return s_running;
}
