/* WiFi via esp_wifi_remote -> esp_hosted SDIO -> ESP32-C6.
 *
 * Provenance: adapted from src/bedside_clock/main/wifi_mgr.c (MIT, same author), with two
 * additions from spikes/s1_usb_sd/main/wifi_link.c (same origin): Wi-Fi storage in RAM so the
 * C6's stored network is never overwritten, and esp_hosted's transport events. Kept verbatim
 * in spirit: the recursive lock around every esp_wifi_* RPC (esp_hosted 2.12's RPC table has
 * no lock of its own), the one-shot resources that survive a failed init, the bounded retry
 * on disconnect and the 30 s background reconnect run on the worker. Changed: settings come
 * from settings.c; ui_log/ui_set_status became the journal and a status string; an
 * esp_hosted transport failure asks for a planned restart (the product builds with
 * CONFIG_ESP_HOSTED_TRANSPORT_RESTART_ON_FAILURE=n so the USB drive is not dropped at once). */
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "esp_attr.h"
#include "esp_event.h"
#include "esp_hosted.h"
#include "esp_hosted_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "sdkconfig.h"

#include "app.h"
#include "clip_scan.h"
#include "clip_upload.h"
#include "clock_sync.h"
#include "evlog.h"
#include "live_audio.h"
#include "live_session.h"
#include "settings.h"
#include "ui.h"
#include "wifi_mgr.h"

static const char *TAG = "wifi_mgr";

#define MAX_RETRY           3
#define CONNECT_TIMEOUT_MS  20000
#define BIT_GOT_IP          BIT0
#define BIT_FAIL            BIT1
/* 15 s (was 30 s): on this weak link the outages were 1-6 minutes, mostly waiting here. */
#define RECONNECT_PERIOD_US (15 * 1000000ULL)
#define SAMPLE_PERIOD_US    (10 * 1000000ULL)
#define HIST_MINUTES        1440
#define RECENT_SAMPLES      6      /* the last 60 s, for "min in 60 s" in a drop record */

/* ---------- link diagnostics (2026-11-22) ---------- */

enum { WF_AMP = 1, WF_LIVE = 2, WF_PS = 4, WF_UPLOAD = 8, WF_HOSTW = 16, WF_DARK = 32 };

typedef struct {
    uint32_t minute;   /* uptime minute + 1; 0 = empty */
    int8_t   rmin, rmax;
    int16_t  rsum;
    uint8_t  n;        /* RSSI samples */
    uint8_t  drops;
    uint8_t  down_s;
    uint8_t  flags;    /* WF_* seen during the minute */
    uint8_t  ch;       /* the channel of the last sample, 0 none */
} wbucket_t;

/* Outage progress: a journal line with a scan at these times down, then hourly. */
static const uint32_t REPORT_AT_S[] = { 120, 600, 1800, 3600 };
#define REPORT_EVERY_S 3600

static EXT_RAM_BSS_ATTR wbucket_t s_hist[HIST_MINUTES];
static portMUX_TYPE s_diag_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_drops, s_down_total_s, s_attempts, s_tries_down;
static int s_last_reason = -1, s_last_fail_reason = -1;
static volatile int s_channel;
static uint8_t s_bssid_tail[3];
static int64_t s_up_since_us, s_down_since_us;
static bool s_ever_connected;
static void sample_timer_cb(void *arg);
static volatile uint8_t s_ctx_flags;              /* computed by the sampler (worker) */
static bool s_win_have;
static int s_win_min, s_win_max;
static int8_t s_recent[RECENT_SAMPLES];
static unsigned s_recent_n, s_recent_i;
static volatile bool s_ps_pref = true;            /* console "wifi ps" */
static volatile bool s_ps_live_off;               /* live view asked for it off */
static volatile bool s_ps_applied = true;         /* WIFI_PS_MIN_MODEM is the driver default */
static esp_timer_handle_t s_sample_timer;
static uint32_t s_fail_noap;                      /* "no AP found" failures in this outage */
static unsigned s_report_i;                       /* next REPORT_AT_S entry for this outage */
static uint32_t s_report_next_s;
static char s_country[4] = "01";
static int s_tx_qdbm = -1;                         /* max TX power, 0.25 dBm units */
static int s_beacon_to_s = 6;

static EventGroupHandle_t s_ev;
static bool s_inited;
static volatile bool s_connected;
static volatile bool s_connecting;
static volatile bool s_manual_disconnect;
static int s_retry;
static char s_ip[16] = "-";
static portMUX_TYPE s_ip_mux = portMUX_INITIALIZER_UNLOCKED;
static esp_timer_handle_t s_reconnect_timer;
static volatile int s_rssi;
static volatile bool s_have_rssi;
static volatile uint32_t s_hosted_failures;
static SemaphoreHandle_t s_rpc_mtx;

/* ---------- RPC serialization (see the file comment) ---------- */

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

void wifi_mgr_ip(char *out, size_t cap)
{
    taskENTER_CRITICAL(&s_ip_mux);
    strlcpy(out, s_ip, cap);
    taskEXIT_CRITICAL(&s_ip_mux);
}

const char *wifi_mgr_reason_str(int reason)
{
    switch (reason) {
    case 1:   return "unspecified";
    case 2:   return "auth expired";
    case 3:   return "AP sent deauth";
    case 4:   return "inactivity";
    case 5:   return "AP too busy";
    case 6:   return "not authenticated (AP forgot us)";
    case 7:   return "not associated (AP forgot us)";
    case 8:   return "we left";
    case 15:  return "4-way handshake timeout";
    case 16:  return "group key timeout";
    case 34:  return "too many missed ACKs";
    case 200: return "beacon timeout";
    case 201: return "no AP found";
    case 202: return "auth failed";
    case 203: return "assoc failed";
    case 204: return "handshake timeout";
    case 205: return "connection failed";
    case 206: return "AP TSF reset";
    case 207: return "roaming";
    case 209: return "SA query timeout";
    default:  return "other";
    }
}

static void fmt_dur(char *out, size_t cap, int64_t s)
{
    if (s < 0) {
        s = 0;
    }
    if (s < 60) {
        snprintf(out, cap, "%llds", (long long)s);
    } else if (s < 3600) {
        snprintf(out, cap, "%lldm%02llds", (long long)(s / 60), (long long)(s % 60));
    } else {
        snprintf(out, cap, "%lldh%02lldm", (long long)(s / 3600), (long long)((s % 3600) / 60));
    }
}

static size_t fmt_ctx(char *out, size_t cap, uint8_t f)
{
    size_t n = 0;
    out[0] = '\0';
    static const struct { uint8_t bit; const char *word; } words[] = {
        { WF_AMP, "amp on" }, { WF_LIVE, "live" }, { WF_UPLOAD, "uploading" },
        { WF_HOSTW, "SM2 writing" }, { WF_PS, "ps" }, { WF_DARK, "screen dark" },
    };
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        if ((f & words[i].bit) && n < cap) {
            n += (size_t)snprintf(out + n, cap - n, "%s%s", n ? ", " : "", words[i].word);
        }
    }
    if (n == 0 && cap > 5) {
        strlcpy(out, "idle", cap);
        n = 4;
    }
    return n;
}

/* the bucket for "now"; caller holds s_diag_mux */
static wbucket_t *bucket_now(void)
{
    uint32_t minute = (uint32_t)(esp_timer_get_time() / 60000000LL);
    wbucket_t *b = &s_hist[minute % HIST_MINUTES];
    if (b->minute != minute + 1) {
        memset(b, 0, sizeof(*b));
        b->minute = minute + 1;
        b->rmin = 0;
        b->rmax = -128;
    }
    return b;
}

static int recent_min(void)
{
    int m = 0;
    for (unsigned i = 0; i < s_recent_n; i++) {
        if (i == 0 || s_recent[i] < m) {
            m = s_recent[i];
        }
    }
    return m;
}

static uint8_t compute_ctx(void)
{
    uint8_t f = 0;
    if (live_audio_amp_on()) {
        f |= WF_AMP;
    }
    if (live_active()) {
        f |= WF_LIVE;
    }
    if (s_ps_applied) {
        f |= WF_PS;
    }
    int bo = ui_brightness_override();
    if (bo >= 0 && bo <= 10) {
        f |= WF_DARK;
    }
    clip_upload_status_t up;
    clip_upload_get_status(&up);
    if (up.busy) {
        f |= WF_UPLOAD;
    }
    clip_scan_status_t cs;
    clip_scan_get_status(&cs);
    if (cs.state == BC_DRV_HOST_WRITING) {
        f |= WF_HOSTW;
    }
    return f;
}

/* caller holds the RPC lock */
static void apply_ps_locked(void)
{
    bool on = s_ps_pref && !s_ps_live_off;
    if (esp_wifi_set_ps(on ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE) == ESP_OK) {
        s_ps_applied = on;
    } else {
        ESP_LOGW(TAG, "modem power save %s not applied", on ? "on" : "off");
    }
}

/* caller holds the RPC lock */
static bool apply_sta_config(const char *ssid, const char *pass)
{
    wifi_config_t wc = { 0 };
    strlcpy((char *)wc.sta.ssid, ssid, sizeof(wc.sta.ssid));
    strlcpy((char *)wc.sta.password, pass, sizeof(wc.sta.password));
    wc.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    bool ok = esp_wifi_set_config(WIFI_IF_STA, &wc) == ESP_OK;
    memset(&wc, 0, sizeof(wc));
    return ok;
}

static bool wifi_mgr_init(void);

static void note_attempt(void)
{
    taskENTER_CRITICAL(&s_diag_mux);
    s_attempts++;
    s_tries_down++;
    taskEXIT_CRITICAL(&s_diag_mux);
}

/* Background reconnect once the quick retry budget is spent; also retries a C6 that was not
 * ready at boot (every 4th period). Runs on the worker. */
static void reconnect_job(void *arg)
{
    (void)arg;
    if (s_connected) {
        return;
    }
    if (!rpc_lock(portMAX_DELAY)) {
        return;
    }
    if (!s_inited) {
        static unsigned init_tries;
        if (init_tries++ % 4 != 0 || !wifi_mgr_init()) {
            rpc_unlock();
            return;
        }
        settings_t set;
        settings_get(&set);
        bool ok = set.wifi_ssid[0] != '\0' && apply_sta_config(set.wifi_ssid, set.wifi_pass);
        memset(&set, 0, sizeof(set));
        if (!ok) {
            rpc_unlock();
            return;
        }
    }
    note_attempt();
    esp_wifi_connect(); /* async; the result arrives as an event */
    rpc_unlock();
}

static void reconnect_timer_cb(void *arg)
{
    (void)arg;
    if (!s_connected) {
        app_run_async(reconnect_job, NULL);
    }
}

static void reconnect_timer_set(bool on)
{
    if (s_reconnect_timer == NULL) {
        const esp_timer_create_args_t args = {
            .callback = reconnect_timer_cb,
            .name = "wifi_reconn",
        };
        if (esp_timer_create(&args, &s_reconnect_timer) != ESP_OK) {
            return;
        }
    }
    if (on && !esp_timer_is_active(s_reconnect_timer)) {
        esp_timer_start_periodic(s_reconnect_timer, RECONNECT_PERIOD_US);
    } else if (!on && esp_timer_is_active(s_reconnect_timer)) {
        esp_timer_stop(s_reconnect_timer);
    }
}

/* Worker, after GOT_IP: what the link looks like now (RPCs), the power-save preference, and
 * the reconnect record. */
static void connected_job(void *arg)
{
    (void)arg;
    if (!s_connected || !rpc_lock(2000)) {
        return;
    }
    wifi_ap_record_t ap;
    bool have_ap = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
    apply_ps_locked();
    rpc_unlock();
    if (have_ap) {
        s_rssi = ap.rssi;
        s_have_rssi = true;
        s_channel = ap.primary;
        memcpy(s_bssid_tail, &ap.bssid[3], 3);
    }
    char ip[16];
    wifi_mgr_ip(ip, sizeof(ip));
    taskENTER_CRITICAL(&s_diag_mux);
    int64_t down_since = s_down_since_us;
    uint32_t tries = s_tries_down;
    int fail = s_last_fail_reason;
    uint32_t noap = s_fail_noap;
    bool first = !s_ever_connected;
    s_ever_connected = true;
    s_down_since_us = 0;
    s_tries_down = 0;
    s_last_fail_reason = -1;
    s_fail_noap = 0;
    s_report_i = 0;
    s_report_next_s = REPORT_AT_S[0];
    s_up_since_us = esp_timer_get_time();
    taskEXIT_CRITICAL(&s_diag_mux);
    char rs[24] = "?";
    if (have_ap) {
        snprintf(rs, sizeof(rs), "%d dBm, ch %d", ap.rssi, ap.primary);
    }
    char ap_tail[16] = "";
    if (have_ap) {
        snprintf(ap_tail, sizeof(ap_tail), "..%02x%02x%02x", s_bssid_tail[0], s_bssid_tail[1], s_bssid_tail[2]);
    }
    int64_t down_s = down_since != 0 ? (esp_timer_get_time() - down_since) / 1000000 : 0;
    if (down_since == 0 || (first && down_s < 60)) {
        evlog(EV_WIFI, "connected, %s, AP %s, IP %s, ps %s", rs, ap_tail, ip, s_ps_applied ? "on" : "off");
    } else {
        char d[16];
        fmt_dur(d, sizeof(d), down_s);
        char why[40] = "";
        if (fail >= 0) {
            snprintf(why, sizeof(why), ", %lu not found, last %d", (unsigned long)noap, fail);
        }
        evlog(EV_WIFI, "%s after %s (%lu tries%s), %s, AP %s", first ? "connected" : "back", d, (unsigned long)tries,
              why, rs, ap_tail);
    }
}

/* Worker, during an outage (sample_job): one scan, so the journal says whether the radio hears
 * nothing at all, hears other networks but not ours, or hears ours but cannot join it. A scan
 * is refused while a connect attempt runs (ESP_ERR_WIFI_STATE); it is tried again 3 s later. */
static void outage_report(int64_t down_s)
{
    static EXT_RAM_BSS_ATTR wifi_ap_record_t recs[20];
    settings_t set;
    settings_get(&set);
    char ssid[33];
    strlcpy(ssid, set.wifi_ssid, sizeof(ssid));
    memset(&set, 0, sizeof(set));

    esp_err_t err = ESP_FAIL;
    uint16_t n = 0, total = 0;
    for (int attempt = 0; attempt < 3; attempt++) {
        if (attempt > 0) {
            vTaskDelay(pdMS_TO_TICKS(3000));
        }
        if (s_connected || !rpc_lock(2000)) {
            return;
        }
        wifi_scan_config_t sc = { 0 };
        sc.scan_time.active.min = 120;
        sc.scan_time.active.max = 300;    /* longer than the default: the network is faint */
        err = esp_wifi_scan_start(&sc, true);
        if (err == ESP_OK) {
            esp_wifi_scan_get_ap_num(&total);
            n = total > 20 ? 20 : total;
            if (n > 0) {
                err = esp_wifi_scan_get_ap_records(&n, recs);
            } else {
                esp_wifi_clear_ap_list();
            }
        }
        rpc_unlock();
        if (err != ESP_ERR_WIFI_STATE) {
            break;
        }
    }
    char d[16];
    fmt_dur(d, sizeof(d), down_s);
    taskENTER_CRITICAL(&s_diag_mux);
    uint32_t tries = s_tries_down, noap = s_fail_noap;
    int fail = s_last_fail_reason;
    taskEXIT_CRITICAL(&s_diag_mux);
    /* the journal keeps 95 characters: "down 1h00m: 240 tries (230 not found, last 201); ours -97 ch12, 6 nets, best other -71" */
    char head[64];
    snprintf(head, sizeof(head), "down %s: %lu tries (%lu not found, last %d)", d, (unsigned long)tries,
             (unsigned long)noap, fail);
    if (err != ESP_OK) {
        evlog_warn(EV_WIFI, "%s; scan failed 0x%x", head, err);
        return;
    }
    if (total == 0) {
        evlog_warn(EV_WIFI, "%s; scan: NO networks at all", head);
        return;
    }
    int best = -128, ours = -128, ours_ch = 0;
    for (int i = 0; i < n; i++) {
        if (strncmp((const char *)recs[i].ssid, ssid, sizeof(recs[i].ssid)) == 0) {
            if (recs[i].rssi > ours) {
                ours = recs[i].rssi;
                ours_ch = recs[i].primary;
            }
        } else if (recs[i].rssi > best) {
            best = recs[i].rssi;
        }
    }
    char others[24] = "no others";
    if (best > -128) {
        snprintf(others, sizeof(others), "best other %d", best);
    }
    if (ours > -128) {
        evlog_warn(EV_WIFI, "%s; ours %d ch%d, %u nets, %s", head, ours, ours_ch, total, others);
    } else {
        evlog_warn(EV_WIFI, "%s; ours NOT seen, %u nets, %s", head, total, others);
    }
}

/* At boot, before the first connect: the radio's country, beacon timeout and TX limit. Caller
 * holds the RPC lock. Each call may be missing from the C6's RPC table: then logged, not fatal. */
static void apply_radio_locked(void)
{
    const char *cc = CONFIG_BLINK_WIFI_COUNTRY;
    if (cc[0] != '\0') {
        esp_err_t e = esp_wifi_set_country_code(cc, true);
        if (e == ESP_OK) {
            strlcpy(s_country, cc, sizeof(s_country));
        } else {
            ESP_LOGW(TAG, "country %s not applied: 0x%x", cc, e);
        }
    }
    if (esp_wifi_set_inactive_time(WIFI_IF_STA, CONFIG_BLINK_WIFI_BEACON_TIMEOUT_S) == ESP_OK) {
        s_beacon_to_s = CONFIG_BLINK_WIFI_BEACON_TIMEOUT_S;
    } else {
        ESP_LOGW(TAG, "beacon timeout not applied");
    }
    int8_t q = 0;
    if (esp_wifi_get_max_tx_power(&q) == ESP_OK) {
        s_tx_qdbm = q;
    }
    char tx[16] = "?";
    if (s_tx_qdbm >= 0) {
        snprintf(tx, sizeof(tx), "%d.%02d", s_tx_qdbm / 4, (s_tx_qdbm % 4) * 25);
    }
    evlog(EV_WIFI, "radio: country %s, beacon timeout %d s, max TX %s dBm", s_country, s_beacon_to_s, tx);
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        bool was_up = s_connected;
        s_connected = false;
        const wifi_event_sta_disconnected_t *d = data;
        int reason = d != NULL ? d->reason : -1;
        int64_t now = esp_timer_get_time();
        if (was_up && !s_manual_disconnect) {
            /* the drop record: everything needed to tell a weak link from interference */
            taskENTER_CRITICAL(&s_diag_mux);
            s_drops++;
            s_last_reason = reason;
            s_down_since_us = now;
            s_tries_down = 0;
            int64_t up_s = s_up_since_us ? (now - s_up_since_us) / 1000000 : 0;
            int rmin = recent_min();
            unsigned have_recent = s_recent_n;
            s_recent_n = 0;                /* the next link starts its own 60 s */
            s_recent_i = 0;
            wbucket_t *b = bucket_now();
            if (b->drops < 255) {
                b->drops++;
            }
            b->flags |= s_ctx_flags;
            taskEXIT_CRITICAL(&s_diag_mux);
            char upd[16], ctx[64];
            fmt_dur(upd, sizeof(upd), up_s);
            fmt_ctx(ctx, sizeof(ctx), s_ctx_flags);
            if (have_recent > 0) {
                evlog_warn(EV_WIFI, "dropped: %s (%d), %d dBm (min %d/60s), up %s; %s",
                           wifi_mgr_reason_str(reason), reason, s_rssi, rmin, upd, ctx);
            } else {
                evlog_warn(EV_WIFI, "dropped: %s (%d), up %s; %s", wifi_mgr_reason_str(reason), reason, upd, ctx);
            }
        } else if (!s_manual_disconnect) {
            taskENTER_CRITICAL(&s_diag_mux);
            s_last_fail_reason = reason;
            if (reason == WIFI_REASON_NO_AP_FOUND) {
                s_fail_noap++;
            }
            taskEXIT_CRITICAL(&s_diag_mux);
        }
        if (s_manual_disconnect) {
            s_manual_disconnect = false;
            return;
        }
        if (s_retry < MAX_RETRY) {
            s_retry++;
            /* system event task: never park it behind a long RPC elsewhere */
            if (rpc_lock(2000)) {
                note_attempt();
                esp_wifi_connect();
                rpc_unlock();
            }
        } else {
            xEventGroupSetBits(s_ev, BIT_FAIL);
            if (settings_have_wifi()) {
                reconnect_timer_set(true);
            }
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = data;
        char ip[16];
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&ev->ip_info.ip));
        taskENTER_CRITICAL(&s_ip_mux);
        strlcpy(s_ip, ip, sizeof(s_ip));
        taskEXIT_CRITICAL(&s_ip_mux);
        s_connected = true;
        s_retry = 0;
        reconnect_timer_set(false);
        if (!app_run_async(connected_job, NULL)) {
            evlog(EV_WIFI, "connected, IP %s", ip);   /* worker busy: the short record */
        }
        xEventGroupSetBits(s_ev, BIT_GOT_IP);
        clip_upload_kick();
    }
}

/* What esp_hosted reports about the SDIO link to the coprocessor. */
static void hosted_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)data;
    if (id == ESP_HOSTED_EVENT_TRANSPORT_FAILURE) {
        s_hosted_failures++;
        evlog_err(EV_WIFI, "esp_hosted transport failure");
        /* The SDIO host is shared with the card (technical approach 2.4); a clean start is the
         * only proven recovery. It waits for the Sync Module to be write-idle. */
        app_request_restart("esp_hosted transport failure", CONFIG_BLINK_HOSTED_FAIL_RESTART_WAIT_S * 1000u);
    }
}

void wifi_mgr_boot(void)
{
    if (s_rpc_mtx == NULL) {
        s_rpc_mtx = xSemaphoreCreateRecursiveMutex();
    }
    if (s_ev == NULL) {
        s_ev = xEventGroupCreate();
    }
    esp_event_handler_instance_register(ESP_HOSTED_EVENT, ESP_EVENT_ANY_ID, hosted_event_handler, NULL, NULL);
    if (s_sample_timer == NULL) {
        const esp_timer_create_args_t args = {
            .callback = sample_timer_cb,
            .name = "wifi_sample",
        };
        if (esp_timer_create(&args, &s_sample_timer) == ESP_OK) {
            esp_timer_start_periodic(s_sample_timer, SAMPLE_PERIOD_US);
        }
    }
}

/* One-shot resources that must survive a failed init. */
static esp_netif_t *s_netif;
static bool s_handlers_registered;

static bool wifi_mgr_init_locked(void)
{
    if (s_inited) {
        return true;
    }
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        evlog_err(EV_WIFI, "esp_netif_init: 0x%x", err);
        return false;
    }
    if (s_netif == NULL) {
        s_netif = esp_netif_create_default_wifi_sta();
        if (s_netif == NULL) {
            evlog_err(EV_WIFI, "netif create failed");
            return false;
        }
    }
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    /* Brings up the esp_hosted SDIO link to the C6. */
    err = esp_wifi_init(&cfg);
    if (err != ESP_OK) {
        evlog_err(EV_WIFI, "Wi-Fi init failed 0x%x: C6 not responding", err);
        return false;
    }
    if (!s_handlers_registered) {
        err = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, NULL);
        if (err == ESP_OK) {
            err = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL, NULL);
        }
        if (err != ESP_OK) {
            evlog_err(EV_WIFI, "event handler register: 0x%x", err);
            return false;
        }
        s_handlers_registered = true;
    }
    /* Do not overwrite whatever network the coprocessor has stored (spike S1). */
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) {
        err = esp_wifi_start();
    }
    if (err != ESP_OK) {
        evlog_err(EV_WIFI, "Wi-Fi start: 0x%x", err);
        return false;
    }
    apply_radio_locked();
    esp_hosted_coprocessor_fwver_t fwver;
    if (esp_hosted_get_coprocessor_fwversion(&fwver) == ESP_OK) {
        ESP_LOGI(TAG, "C6 co-processor: esp_hosted %lu.%lu.%lu", (unsigned long)fwver.major1,
                 (unsigned long)fwver.minor1, (unsigned long)fwver.patch1);
        if (fwver.major1 != ESP_HOSTED_VERSION_MAJOR_1 || fwver.minor1 != ESP_HOSTED_VERSION_MINOR_1) {
            evlog_warn(EV_WIFI, "C6 esp_hosted %lu.%lu != host: reflash C6", (unsigned long)fwver.major1,
                       (unsigned long)fwver.minor1);
        }
    }
    s_inited = true;
    return true;
}

static bool wifi_mgr_init(void)
{
    if (s_inited) {
        return true;
    }
    if (!rpc_lock(portMAX_DELAY)) {
        return false;
    }
    bool ok = wifi_mgr_init_locked();
    rpc_unlock();
    return ok;
}

/* Blocking connect. stored_creds: a failure means "not there yet", keep retrying. */
static bool connect_impl(const char *ssid, const char *pass, bool stored_creds)
{
    if (!wifi_mgr_init()) {
        if (stored_creds) {
            reconnect_timer_set(true);
        }
        return false;
    }
    reconnect_timer_set(false);
    if (s_connected) {
        s_manual_disconnect = true;
        if (rpc_lock(portMAX_DELAY)) {
            esp_wifi_disconnect();
            rpc_unlock();
        }
        s_connected = false;
        vTaskDelay(pdMS_TO_TICKS(500));
        s_manual_disconnect = false;
    }
    s_retry = 0;
    s_connecting = true;
    xEventGroupClearBits(s_ev, BIT_GOT_IP | BIT_FAIL);
    esp_err_t err = ESP_FAIL;
    if (rpc_lock(portMAX_DELAY)) {
        err = apply_sta_config(ssid, pass) ? ESP_OK : ESP_FAIL;
        if (err == ESP_OK) {
            note_attempt();
            err = esp_wifi_connect();
        }
        rpc_unlock(); /* not held across the wait: the event task retries */
    }
    if (err != ESP_OK) {
        s_connecting = false;
        evlog_warn(EV_WIFI, "connect request failed 0x%x", err);
        if (stored_creds) {
            reconnect_timer_set(true);
        }
        return false;
    }
    EventBits_t bits = xEventGroupWaitBits(s_ev, BIT_GOT_IP | BIT_FAIL, pdTRUE, pdFALSE,
                                           pdMS_TO_TICKS(CONNECT_TIMEOUT_MS));
    s_connecting = false;
    if (bits & BIT_GOT_IP) {
        s_connected = true;
        return true;
    }
    if (stored_creds) {
        evlog_warn(EV_WIFI, "\"%.20s\" not reachable; retrying", ssid);
        reconnect_timer_set(true);
        return false;
    }
    evlog_warn(EV_WIFI, "could not join \"%.20s\"", ssid);
    s_manual_disconnect = true;
    if (rpc_lock(portMAX_DELAY)) {
        esp_wifi_disconnect();
        rpc_unlock();
    }
    reconnect_timer_set(false);
    vTaskDelay(pdMS_TO_TICKS(500));
    s_manual_disconnect = false;
    return false;
}

bool wifi_mgr_autoconnect(void)
{
    settings_t set;
    settings_get(&set);
    if (set.wifi_ssid[0] == '\0') {
        return false;
    }
    if (s_connected) {
        memset(&set, 0, sizeof(set));
        return true;
    }
    bool ok = connect_impl(set.wifi_ssid, set.wifi_pass, true);
    memset(&set, 0, sizeof(set));
    return ok;
}

bool wifi_mgr_connect(const char *ssid, const char *pass)
{
    return connect_impl(ssid, pass != NULL ? pass : "", false);
}

void wifi_mgr_leave(void)
{
    if (!s_inited) {
        return;
    }
    reconnect_timer_set(false);
    s_manual_disconnect = true;
    if (rpc_lock(portMAX_DELAY)) {
        esp_wifi_disconnect();
        rpc_unlock();
    }
    s_connected = false;
    vTaskDelay(pdMS_TO_TICKS(500));
    s_manual_disconnect = false;
    evlog(EV_WIFI, "left on request");
}

bool wifi_mgr_is_connected(void)
{
    return s_connected;
}

bool wifi_mgr_rssi(int *out)
{
    if (!s_have_rssi || !s_connected) {
        return false;
    }
    *out = s_rssi;
    return true;
}

void wifi_mgr_set_power_save(bool on)
{
    s_ps_live_off = !on;
    if (!s_connected || !rpc_lock(1000)) {
        return;                            /* applied at the next connect */
    }
    apply_ps_locked();
    rpc_unlock();
}

void wifi_mgr_set_ps_pref(bool on)
{
    s_ps_pref = on;
    evlog(EV_WIFI, "modem power save preference %s (console)", on ? "on" : "off");
    if (!s_connected || !rpc_lock(1000)) {
        return;
    }
    apply_ps_locked();
    rpc_unlock();
}

void wifi_mgr_refresh_rssi(void)
{
    if (!s_connected || !rpc_lock(1000)) {
        return;
    }
    wifi_ap_record_t ap;
    esp_err_t err = esp_wifi_sta_get_ap_info(&ap);
    rpc_unlock();
    if (err == ESP_OK) {
        s_rssi = ap.rssi;
        s_have_rssi = true;
        s_channel = ap.primary;
    }
}

/* Worker, every 10 s: one RSSI sample, what else is running, and the minute's bucket. */
static void sample_job(void *arg)
{
    (void)arg;
    uint8_t f = compute_ctx();
    s_ctx_flags = f;
    int rssi = 0;
    bool have = false;
    bool want_link = settings_have_wifi();
    if (s_connected && rpc_lock(1000)) {
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            rssi = ap.rssi;
            have = true;
            s_channel = ap.primary;
        }
        rpc_unlock();
    }
    if (have) {
        s_rssi = rssi;
        s_have_rssi = true;
    }
    int64_t now = esp_timer_get_time();
    bool report = false;
    int64_t down_s = 0;
    taskENTER_CRITICAL(&s_diag_mux);
    wbucket_t *b = bucket_now();
    b->flags |= f;
    if (have) {
        b->ch = (uint8_t)s_channel;
        if (b->n == 0) {
            b->rmin = b->rmax = (int8_t)rssi;
        } else {
            if (rssi < b->rmin) {
                b->rmin = (int8_t)rssi;
            }
            if (rssi > b->rmax) {
                b->rmax = (int8_t)rssi;
            }
        }
        b->rsum = (int16_t)(b->rsum + rssi);
        b->n++;
        s_recent[s_recent_i] = (int8_t)rssi;
        s_recent_i = (s_recent_i + 1) % RECENT_SAMPLES;
        if (s_recent_n < RECENT_SAMPLES) {
            s_recent_n++;
        }
        if (!s_win_have) {
            s_win_min = s_win_max = rssi;
            s_win_have = true;
        } else {
            s_win_min = rssi < s_win_min ? rssi : s_win_min;
            s_win_max = rssi > s_win_max ? rssi : s_win_max;
        }
    }
    /* Down = a network is stored and there is no link, from boot on (the first connect counts:
     * the 13:08 boot went 4 h 18 min without one and the history showed "0 s down"). */
    if (!s_connected && want_link) {
        b->down_s = (uint8_t)(b->down_s + 10 > 60 ? 60 : b->down_s + 10);
        s_down_total_s += 10;
        if (s_down_since_us == 0) {
            s_down_since_us = now - (int64_t)SAMPLE_PERIOD_US;
            s_report_i = 0;
            s_report_next_s = REPORT_AT_S[0];
        }
        down_s = (now - s_down_since_us) / 1000000;
        if (s_report_next_s != 0 && down_s >= (int64_t)s_report_next_s) {
            report = true;
            s_report_i++;
            const unsigned nat = sizeof(REPORT_AT_S) / sizeof(REPORT_AT_S[0]);
            s_report_next_s = s_report_i < nat ? REPORT_AT_S[s_report_i] : s_report_next_s + REPORT_EVERY_S;
        }
    }
    taskEXIT_CRITICAL(&s_diag_mux);
    if (report && s_inited) {
        outage_report(down_s);
    }
}

static void sample_timer_cb(void *arg)
{
    (void)arg;
    app_run_async(sample_job, NULL);       /* queue full: this sample is skipped */
}

void wifi_mgr_get_diag(wifi_diag_t *out)
{
    taskENTER_CRITICAL(&s_diag_mux);
    out->drops = s_drops;
    out->down_total_s = s_down_total_s;
    out->attempts = s_attempts;
    out->last_reason = s_last_reason;
    taskEXIT_CRITICAL(&s_diag_mux);
    out->channel = s_channel;
    out->power_save = s_ps_applied;
}

bool wifi_mgr_take_rssi_window(int *min, int *max)
{
    bool have;
    taskENTER_CRITICAL(&s_diag_mux);
    have = s_win_have;
    *min = s_win_min;
    *max = s_win_max;
    s_win_have = false;
    taskEXIT_CRITICAL(&s_diag_mux);
    return have;
}

void wifi_mgr_history_print(int minutes)
{
    if (minutes <= 0) {
        minutes = 60;
    } else if (minutes > HIST_MINUTES) {
        minutes = HIST_MINUTES;
    }
    uint32_t now_min = (uint32_t)(esp_timer_get_time() / 60000000LL);
    time_t now = time(NULL);
    bool wall = now > 1735689600;
    printf("Wi-Fi per minute, oldest first (flags: A amp on, L live, U uploading, W SM2 writing, P power save,"
           " D screen dark)\n");
    printf("  time   rssi min/avg/max  ch  drops  down  flags\n");
    uint32_t drops = 0, down = 0, shown = 0;
    for (int back = minutes - 1; back >= 0; back--) {
        if ((uint32_t)back > now_min) {
            continue;
        }
        uint32_t m = now_min - (uint32_t)back;
        wbucket_t b;
        taskENTER_CRITICAL(&s_diag_mux);
        b = s_hist[m % HIST_MINUTES];
        taskEXIT_CRITICAL(&s_diag_mux);
        if (b.minute != m + 1) {
            continue;
        }
        char when[8];
        if (wall) {
            time_t t = now - (time_t)back * 60;
            struct tm tm;
            clock_sync_localtime(&t, &tm);
            snprintf(when, sizeof(when), "%02d:%02d", tm.tm_hour, tm.tm_min);
        } else {
            snprintf(when, sizeof(when), "-%dm", back);
        }
        char r[24] = "      -       ";
        if (b.n > 0) {
            snprintf(r, sizeof(r), "%4d/%4d/%4d", b.rmin, b.rsum / b.n, b.rmax);
        }
        char ch[4] = " -";
        if (b.ch != 0) {
            snprintf(ch, sizeof(ch), "%2u", b.ch);
        }
        printf("  %-6s %-16s %s %5u %4us  %c%c%c%c%c%c\n", when, r, ch, b.drops, b.down_s,
               (b.flags & WF_AMP) ? 'A' : '.', (b.flags & WF_LIVE) ? 'L' : '.', (b.flags & WF_UPLOAD) ? 'U' : '.',
               (b.flags & WF_HOSTW) ? 'W' : '.', (b.flags & WF_PS) ? 'P' : '.', (b.flags & WF_DARK) ? 'D' : '.');
        drops += b.drops;
        down += b.down_s;
        shown++;
    }
    printf("%lu minutes: %lu drops, %lu s down\n", (unsigned long)shown, (unsigned long)drops, (unsigned long)down);
}

const char *wifi_mgr_state_str(void)
{
    if (s_connected) {
        return "connected";
    }
    if (!settings_have_wifi()) {
        return "no network set";
    }
    if (s_connecting) {
        return "connecting";
    }
    return s_inited ? "not connected (retrying)" : "starting";
}

uint32_t wifi_mgr_transport_failures(void)
{
    return s_hosted_failures;
}

void wifi_mgr_scan_print(void)
{
    if (!wifi_mgr_init() || !rpc_lock(portMAX_DELAY)) {
        printf("Wi-Fi not available\n");
        return;
    }
    wifi_scan_config_t sc = { 0 };
    esp_err_t err = esp_wifi_scan_start(&sc, true);
    if (err != ESP_OK) {
        rpc_unlock();
        printf("scan failed: %s\n", esp_err_to_name(err));
        return;
    }
    uint16_t n = 0;
    esp_wifi_scan_get_ap_num(&n);
    enum { MAX_AP = 20 };
    static EXT_RAM_BSS_ATTR wifi_ap_record_t recs[MAX_AP];
    if (n > MAX_AP) {
        n = MAX_AP;
    }
    if (n == 0) {
        esp_wifi_clear_ap_list();
        rpc_unlock();
        printf("no networks found\n");
        return;
    }
    err = esp_wifi_scan_get_ap_records(&n, recs);
    rpc_unlock();
    if (err != ESP_OK) {
        printf("reading the scan failed: %s\n", esp_err_to_name(err));
        return;
    }
    for (int i = 0; i < n; i++) {
        printf("  %4d dBm  ch %2d  %s  \"%s\"\n", recs[i].rssi, recs[i].primary,
               recs[i].authmode == WIFI_AUTH_OPEN ? "open   " : "secured", (const char *)recs[i].ssid);
    }
}

void wifi_mgr_print_status(void)
{
    settings_t set;
    settings_get(&set);
    char ip[16];
    wifi_mgr_ip(ip, sizeof(ip));
    int rssi = 0;
    bool have = wifi_mgr_rssi(&rssi);
    printf("wifi: %s; network %s%s%s; IP %s; RSSI %s%d dBm; esp_hosted transport failures %lu\n",
           wifi_mgr_state_str(), set.wifi_ssid[0] ? "\"" : "", set.wifi_ssid[0] ? set.wifi_ssid : "(none)",
           set.wifi_ssid[0] ? "\"" : "", s_connected ? ip : "-", have ? "" : "? ", have ? rssi : 0,
           (unsigned long)s_hosted_failures);
    memset(&set, 0, sizeof(set));
    wifi_diag_t d;
    wifi_mgr_get_diag(&d);
    char up[16] = "-";
    taskENTER_CRITICAL(&s_diag_mux);
    int64_t since = s_connected ? s_up_since_us : 0;
    taskEXIT_CRITICAL(&s_diag_mux);
    if (since != 0) {
        fmt_dur(up, sizeof(up), (esp_timer_get_time() - since) / 1000000);
    }
    char ctx[64];
    fmt_ctx(ctx, sizeof(ctx), s_ctx_flags);
    printf("  link up %s, ch %d; drops %lu, %lu s down, %lu connect attempts since boot; last reason %d (%s)\n", up,
           d.channel, (unsigned long)d.drops, (unsigned long)d.down_total_s, (unsigned long)d.attempts, d.last_reason,
           d.last_reason >= 0 ? wifi_mgr_reason_str(d.last_reason) : "-");
    printf("  modem power save %s (preference %s%s); now: %s\n", d.power_save ? "on" : "off", s_ps_pref ? "on" : "off",
           s_ps_live_off ? ", live view has it off" : "", ctx);
    printf("  radio: country %s, beacon timeout %d s, max TX %d.%02d dBm\n", s_country, s_beacon_to_s,
           s_tx_qdbm >= 0 ? s_tx_qdbm / 4 : 0, s_tx_qdbm >= 0 ? (s_tx_qdbm % 4) * 25 : 0);
}
