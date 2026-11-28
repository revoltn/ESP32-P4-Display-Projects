/* Wall clock and time zone (see clock_sync.h).
 *
 * Provenance: adapted from src/bedside_clock/main/clock_sync.c (MIT, same author). Changes:
 * the zone is a POSIX rule from the hub rather than a minute offset from local settings; the
 * hub's server_time can set the clock; SNTP is optional (CONFIG_BLINK_SNTP_SERVER). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_sntp.h"
#include "sdkconfig.h"

#include "clock_sync.h"
#include "evlog.h"

static const char *TAG = "clock_sync";

/* Anything before this is "the RTC was never set" (power-on reset). */
#define RTC_PLAUSIBLE_EPOCH 1735689600 /* 2025-01-01T00:00:00Z */

static bool s_sntp_started;
static volatile bool s_time_valid;
static volatile bool s_synced;     /* SNTP synced at least once this boot */
static volatile bool s_hub_set;    /* the hub's clock was applied this boot */
/* newlib's tzset() mutates global state; localtime_r on other tasks goes through this. */
static SemaphoreHandle_t s_tz_mtx;
static char s_tz[64] = "UTC0";

static void apply_tz_locked(const char *tz)
{
    setenv("TZ", tz, 1);
    tzset();
}

void clock_sync_early_init(const char *tz_posix)
{
    if (s_tz_mtx == NULL) {
        s_tz_mtx = xSemaphoreCreateMutex();
    }
    if (tz_posix != NULL && tz_posix[0] != '\0') {
        strlcpy(s_tz, tz_posix, sizeof(s_tz));
    }
    apply_tz_locked(s_tz);
    /* The RTC keeps wall time across every reset except power-on. */
    time_t now = time(NULL);
    if (now > RTC_PLAUSIBLE_EPOCH) {
        s_time_valid = true;
        evlog(EV_TIME, "time kept by RTC (unsynced)");
    }
    ESP_LOGI(TAG, "TZ %s, clock %s", s_tz, s_time_valid ? "valid (RTC)" : "not set yet");
}

void clock_sync_localtime(const time_t *t, struct tm *out)
{
    if (s_tz_mtx != NULL) {
        xSemaphoreTake(s_tz_mtx, portMAX_DELAY);
    }
    localtime_r(t, out);
    if (s_tz_mtx != NULL) {
        xSemaphoreGive(s_tz_mtx);
    }
}

void clock_sync_set_tz(const char *tz_posix)
{
    if (tz_posix == NULL || tz_posix[0] == '\0') {
        return;
    }
    bool changed = false;
    if (s_tz_mtx != NULL) {
        xSemaphoreTake(s_tz_mtx, portMAX_DELAY);
    }
    if (strcmp(s_tz, tz_posix) != 0) {
        strlcpy(s_tz, tz_posix, sizeof(s_tz));
        apply_tz_locked(s_tz);
        changed = true;
    }
    if (s_tz_mtx != NULL) {
        xSemaphoreGive(s_tz_mtx);
    }
    if (changed) {
        ESP_LOGI(TAG, "TZ set to %s", tz_posix);
    }
}

void clock_sync_get_tz(char *out, size_t cap)
{
    if (s_tz_mtx != NULL) {
        xSemaphoreTake(s_tz_mtx, portMAX_DELAY);
    }
    strlcpy(out, s_tz, cap);
    if (s_tz_mtx != NULL) {
        xSemaphoreGive(s_tz_mtx);
    }
}

void clock_sync_from_hub(uint64_t epoch_s)
{
    if (epoch_s < RTC_PLAUSIBLE_EPOCH || s_synced) {
        return;
    }
    struct timeval tv_now;
    gettimeofday(&tv_now, NULL);
    int64_t diff = (int64_t)epoch_s - (int64_t)tv_now.tv_sec;
    if (s_time_valid && diff >= -2 && diff <= 2) {
        return;
    }
    struct timeval tv = { .tv_sec = (time_t)epoch_s, .tv_usec = 0 };
    settimeofday(&tv, NULL);
    s_time_valid = true;
    if (!s_hub_set) {
        s_hub_set = true;
        evlog(EV_TIME, "clock set from the hub (%+lld s)", (long long)diff);
    }
}

static void on_time_sync(struct timeval *tv)
{
    (void)tv;
    if (!s_synced) {
        evlog(EV_TIME, "SNTP synced");
    }
    s_time_valid = true;
    s_synced = true;
}

void clock_sync_start(void)
{
    if (s_sntp_started || CONFIG_BLINK_SNTP_SERVER[0] == '\0') {
        return;
    }
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG(CONFIG_BLINK_SNTP_SERVER);
    cfg.start = true;
    cfg.sync_cb = on_time_sync;
    esp_err_t err = esp_netif_sntp_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "sntp init failed: %s", esp_err_to_name(err));
        return;
    }
    sntp_set_sync_interval(60 * 60 * 1000);
    s_sntp_started = true;
}

bool clock_sync_time_valid(void)
{
    return s_time_valid;
}

bool clock_sync_is_synced(void)
{
    return s_synced;
}
