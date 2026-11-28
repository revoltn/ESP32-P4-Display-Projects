/* SPDX-License-Identifier: MIT
 *
 * Spike S4: JPEG into the rotated panel (technical_approach_v01.md 7.1).
 *
 * Boot: NVS, settings, display + LVGL as bedside_clock starts them on the
 * JC8012P4A1C, the control strip, the decoder, statistics, the video task, the
 * console, then the control task, which brings Wi-Fi up and runs the session state
 * machine. Throwaway code: it measures, it is not the product firmware.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_attr.h"
#include "esp_event.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "app.h"
#include "board_display.h"
#include "stats.h"
#include "stream_client.h"
#include "ui_strip.h"
#include "video_sink.h"

static const char *TAG = "s4";

typedef enum {
    ST_IDLE,
    ST_CONNECTING,   /* WebSocket opening */
    ST_WAIT_FIRST,   /* connected, hello sent, no frame yet */
    ST_STREAMING,
    ST_LOCAL,        /* a local test picture owns the video area */
} state_t;

typedef struct {
    app_ev_t ev;
    int a;
    int b;
    uint32_t tag;
} app_msg_t;

static QueueHandle_t s_evq;
static volatile state_t s_state = ST_IDLE;
static bool s_auto;
static int64_t s_deadline_us;
static int64_t s_restart_at_us;
static int64_t s_wifi_retry_us;
static int64_t s_session_start_us;
static int s_quality = 60;
static int s_fps = 15;
static bool s_display_ok;

/* survives a reset, not a power cycle: tells a soak test that the board rebooted */
static RTC_NOINIT_ATTR uint32_t s_boot_magic;
static RTC_NOINIT_ATTR uint32_t s_boot_count;
#define BOOT_MAGIC 0x53344d4a

bool app_post_tagged(app_ev_t ev, int a, int b, uint32_t tag)
{
    if (s_evq == NULL) {
        return false;
    }
    const app_msg_t m = { .ev = ev, .a = a, .b = b, .tag = tag };
    return xQueueSend(s_evq, &m, 0) == pdTRUE;
}

bool app_post(app_ev_t ev, int a, int b)
{
    return app_post_tagged(ev, a, b, 0);
}

const char *app_state_name(void)
{
    switch (s_state) {
    case ST_CONNECTING: return "CONNECTING";
    case ST_WAIT_FIRST: return "CONNECTED";
    case ST_STREAMING:  return "STREAMING";
    case ST_LOCAL:      return "TEST PICTURE";
    default:            return "IDLE";
    }
}

static int64_t now_us(void)
{
    return esp_timer_get_time();
}

static bool session_running(void)
{
    return s_state == ST_CONNECTING || s_state == ST_WAIT_FIRST || s_state == ST_STREAMING;
}

static void show_controls(void)
{
    if (s_display_ok) {
        ui_strip_update_controls(s_quality, s_fps, s_state != ST_IDLE);
    }
}

/* ---------- sessions ---------- */

static void end_session(const char *why, bool restart)
{
    stream_local_abort();
    stream_close();
    ui_video_end();
    ESP_LOGW(TAG, "session ended: %s", why);
    s_state = ST_IDLE;
    s_restart_at_us = (restart && s_auto) ? now_us() + 5 * 1000000LL : 0;
    if (s_restart_at_us != 0) {
        ESP_LOGI(TAG, "auto: starting again in 5 s");
    }
    show_controls();
}

static void start_session(void)
{
    if (session_running()) {
        return;
    }
    s4_settings_t cfg;
    settings_get(&cfg);
    if (!net_wifi_is_up()) {
        ESP_LOGW(TAG, "cannot start: Wi-Fi is not connected (wifi <ssid> <password>)");
        return;
    }
    if (cfg.host[0] == '\0') {
        ESP_LOGW(TAG, "cannot start: no PC address (host <ip>[:port])");
        return;
    }
    if (s_state == ST_LOCAL) {
        stream_local_abort();
    }
    ui_video_begin();   /* from here on LVGL draws only the strip */
    esp_err_t err = stream_open(cfg.host, cfg.port, cfg.key);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "cannot open the WebSocket client: %s", esp_err_to_name(err));
        ui_video_end();
        s_state = ST_IDLE;
        show_controls();
        return;
    }
    stats_count(ST_SESSION, 1);
    s_state = ST_CONNECTING;
    s_session_start_us = now_us();
    s_deadline_us = s_session_start_us + FIRST_MSG_TIMEOUT_MS * 1000LL;
    s_restart_at_us = 0;
    show_controls();
}

static void apply_stream_request(int quality, int fps)
{
    s_quality = quality;
    s_fps = fps;
    settings_set_stream((uint8_t)quality, (uint8_t)fps);
    if (stream_is_connected()) {
        stream_send_set(quality, fps);
    }
    ESP_LOGI(TAG, "request: quality %d, %d fps%s", quality, fps,
             stream_is_connected() ? " (sent to the sender)" : " (used at the next start)");
    show_controls();
}

static void handle(const app_msg_t *m)
{
    if ((m->ev == APP_EV_WS_CONNECTED || m->ev == APP_EV_WS_DOWN || m->ev == APP_EV_FIRST_FRAME) &&
        m->tag != stream_generation()) {
        return;   /* left over from a session that has already been closed */
    }
    switch (m->ev) {
    case APP_EV_TOGGLE:
        if (s_state == ST_IDLE) {
            start_session();
        } else {
            end_session("stopped by the user", false);
        }
        break;
    case APP_EV_START:
        start_session();
        break;
    case APP_EV_STOP:
        if (s_state != ST_IDLE) {
            end_session("stopped by the user", false);
        }
        s_restart_at_us = 0;
        break;
    case APP_EV_WS_CONNECTED:
        if (s_state == ST_CONNECTING) {
            stream_send_hello(s_quality, s_fps);
            s_state = ST_WAIT_FIRST;
            s_deadline_us = now_us() + FIRST_MSG_TIMEOUT_MS * 1000LL;
            ESP_LOGI(TAG, "WebSocket open after %lld ms; hello sent",
                     (long long)((now_us() - s_session_start_us) / 1000));
            show_controls();
        }
        break;
    case APP_EV_FIRST_FRAME:
        if (s_state == ST_WAIT_FIRST || s_state == ST_CONNECTING) {
            s_state = ST_STREAMING;
            ESP_LOGI(TAG, "first frame %lld ms after start", (long long)((now_us() - s_session_start_us) / 1000));
            show_controls();
        }
        break;
    case APP_EV_WS_DOWN:
        if (session_running()) {
            char why[80];
            snprintf(why, sizeof(why), "%s (code %d)",
                     m->a == STREAM_DOWN_CLOSED ? "the sender closed the WebSocket"
                     : m->a == STREAM_DOWN_REJECTED ? "the sender refused the connection, HTTP status"
                     : "connection lost or not reachable", m->b);
            stats_count(ST_WS_DOWN, 1);
            end_session(why, true);   /* 4.4: no reconnect loop; "auto on" is a bench aid only */
        }
        break;
    case APP_EV_SET_Q:
        apply_stream_request(m->a, s_fps);
        break;
    case APP_EV_SET_FPS:
        apply_stream_request(s_quality, m->a);
        break;
    case APP_EV_CYCLE_Q:   /* 50 -> 60 -> 70 -> 50 */
        apply_stream_request(s_quality < 60 ? 60 : s_quality < 70 ? 70 : 50, s_fps);
        break;
    case APP_EV_CYCLE_FPS: {   /* 10 -> 15 -> 20 -> 25 -> 10 */
        int next = (s_fps / 5 + 1) * 5;
        apply_stream_request(s_quality, next > 25 ? 10 : next);
        break;
    }
    case APP_EV_WIFI_CHANGED: {
        s4_settings_t cfg;
        settings_get(&cfg);
        esp_err_t err = net_wifi_connect(cfg.ssid, cfg.pass);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Wi-Fi connect: %s", esp_err_to_name(err));
        }
        s_wifi_retry_us = now_us() + 15 * 1000000LL;
        break;
    }
    case APP_EV_WIFI_UP:
        show_controls();
        break;
    case APP_EV_WIFI_DOWN:
        s_wifi_retry_us = now_us() + 3 * 1000000LL;
        show_controls();
        break;
    case APP_EV_CARD:
    case APP_EV_FILL:
        if (session_running()) {
            ESP_LOGW(TAG, "stop the stream first");
            break;
        }
        ui_video_begin();
        s_state = ST_LOCAL;
        if (m->ev == APP_EV_CARD) {
            stream_local_card(m->a, m->b);
        } else {
            video_sink_fill_bars();
        }
        show_controls();
        ESP_LOGI(TAG, "the picture stays until \"stop\" (or the Stop button)");
        break;
    case APP_EV_SINK:
        if (session_running()) {
            ESP_LOGW(TAG, "stop the stream first");
        } else if (video_sink_set_mode((sink_mode_t)m->a) != ESP_OK) {
            ESP_LOGE(TAG, "sink not changed");
        }
        show_controls();
        break;
    case APP_EV_ARBITER:
        video_sink_set_arbiter(m->a != 0);
        show_controls();
        break;
    case APP_EV_AUTO:
        s_auto = m->a != 0;
        ESP_LOGI(TAG, "auto restart %s", s_auto ? "on" : "off");
        break;
    case APP_EV_RESET_STATS:
        stats_reset();
        break;
    case APP_EV_STATS_PAGE:
        if (s_display_ok) {
            ui_strip_next_page();
        }
        stats_print_full();
        break;
    default:
        break;
    }
}

static void periodic(void)
{
    int64_t now = now_us();
    if (s_state == ST_CONNECTING && now > s_deadline_us) {
        end_session("no WebSocket within 10 s", true);
    } else if (s_state == ST_WAIT_FIRST && now > s_deadline_us) {
        end_session("no frame within 10 s of connecting", true);
    } else if (s_state == ST_STREAMING && stream_ms_since_last_frame() > FRAME_SILENCE_MS) {
        end_session("no frame for 10 s", true);
    }
    if (s_restart_at_us != 0 && now > s_restart_at_us && s_state == ST_IDLE) {
        s_restart_at_us = 0;
        if (net_wifi_is_up()) {
            start_session();
        } else {
            s_restart_at_us = now + 5 * 1000000LL;   /* wait for Wi-Fi */
        }
    }
    if (!net_wifi_is_up() && s_wifi_retry_us != 0 && now > s_wifi_retry_us) {
        s_wifi_retry_us = now + 10 * 1000000LL;
        net_wifi_retry();
    }
}

static void ctrl_task(void *arg)
{
    (void)arg;
    s4_settings_t cfg;
    settings_get(&cfg);
    s_quality = cfg.quality;
    s_fps = cfg.fps;
    show_controls();

    esp_err_t err = net_wifi_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi not available: %s", esp_err_to_name(err));
    } else if (cfg.ssid[0] != '\0') {
        net_wifi_connect(cfg.ssid, cfg.pass);
        s_wifi_retry_us = now_us() + 15 * 1000000LL;
    } else {
        ESP_LOGW(TAG, "no Wi-Fi credentials stored: type  wifi <ssid> <password>");
    }

    for (;;) {
        app_msg_t m;
        if (xQueueReceive(s_evq, &m, pdMS_TO_TICKS(200)) == pdTRUE) {
            handle(&m);
        }
        periodic();
    }
}

/* ---------- boot ---------- */

static vprintf_like_t s_prev_vprintf;

static int log_hook(const char *fmt, va_list ap)
{
    stats_log_scan(fmt);
    return s_prev_vprintf(fmt, ap);
}

static const char *reset_reason(void)
{
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON:  return "power-on";
    case ESP_RST_SW:       return "software restart";
    case ESP_RST_PANIC:    return "PANIC";
    case ESP_RST_INT_WDT:  return "INTERRUPT WATCHDOG";
    case ESP_RST_TASK_WDT: return "TASK WATCHDOG";
    case ESP_RST_WDT:      return "WATCHDOG";
    case ESP_RST_BROWNOUT: return "BROWNOUT";
    case ESP_RST_USB:      return "USB";
    case ESP_RST_JTAG:     return "JTAG";
    default:               return "other";
    }
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    if (s_boot_magic != BOOT_MAGIC || esp_reset_reason() == ESP_RST_POWERON) {
        s_boot_magic = BOOT_MAGIC;
        s_boot_count = 0;
    }
    s_boot_count++;
    printf("\nS4 boot #%u since power-on, reset reason: %s, ESP-IDF %s\n", (unsigned)s_boot_count,
           reset_reason(), esp_get_idf_version());
    printf("S4 build: LVGL-port PPA rotation %s, sink default %s, arbiter default %s, vsync default %s,"
           " decoder timeout %d ms\n",
#if CONFIG_LVGL_PORT_ENABLE_PPA
           "ON",
#else
           "off (CPU rotation)",
#endif
#if CONFIG_S4_SINK_DEFAULT_BLIT
           "blit",
#elif CONFIG_S4_SINK_DEFAULT_FLIP
           "flip",
#else
           "inplace",
#endif
#if CONFIG_S4_DMA2D_ARBITER_DEFAULT
           "on",
#else
           "off",
#endif
#if CONFIG_S4_VSYNC_ALIGN_DEFAULT
           "on",
#else
           "off",
#endif
           CONFIG_S4_DECODE_TIMEOUT_MS);
    if (s_boot_count > 1) {
        printf("S4 NOTE: the board has restarted %u time(s) without a power cycle. After a watchdog or"
               " panic, read the core dump: idf.py coredump-info\n", (unsigned)(s_boot_count - 1));
    }

    s_prev_vprintf = esp_log_set_vprintf(log_hook);
    settings_load();
    s_evq = xQueueCreate(24, sizeof(app_msg_t));
    configASSERT(s_evq);
    stats_setup();

    err = board_display_start();
    if (err == ESP_OK) {
        s_display_ok = true;
        ui_strip_create();
        err = video_sink_init();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "display or decoder start FAILED (%s): nothing to measure. The console still"
                 " works; check the panel revision (CONFIG_BSP_JD9365_PANEL_V1/V2).", esp_err_to_name(err));
        console_start();
        return;
    }
    ESP_ERROR_CHECK(stream_init());
    stats_task_start();
    console_start();

    /* "worker" of the resource plan: priority 5, 8192-byte internal stack (it writes NVS) */
    xTaskCreate(ctrl_task, "s4_ctrl", 8192, NULL, 5, NULL);
}
