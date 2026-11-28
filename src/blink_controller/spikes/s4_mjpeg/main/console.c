/* SPDX-License-Identifier: MIT
 *
 * Spike S4: serial console.
 *
 * The board has two serial paths and the notes disagree about which socket carries
 * which (devices/guition-jc8012p4a1c/docs/bring-up-notes.md 1, research findings 11):
 * the CH340 on UART0 and the chip's USB-Serial/JTAG. Logs go to both (UART0 is the
 * primary console, USB-Serial/JTAG the secondary). So that typing works on whichever
 * socket the cable is in, this reads both: UART0 through its driver and the
 * USB-Serial/JTAG receive FIFO by polling, with no REPL library in between. Commands
 * are dispatched with esp_console_run().
 *
 * Wi-Fi credentials are typed here and stored in NVS only. They are echoed while
 * typed: clear the terminal afterwards if that matters.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/uart.h"
#include "esp_console.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "bsp/display.h"
#include "sdkconfig.h"
#include "soc/soc_caps.h"
#if SOC_USB_SERIAL_JTAG_SUPPORTED
#include "hal/usb_serial_jtag_ll.h"
#endif

#include "app.h"
#include "board_display.h"
#include "stats.h"
#include "stream_client.h"
#include "video_sink.h"

static const char *TAG = "console";

#define LINE_MAX_LEN 160

static bool on_off(const char *s, bool *out)
{
    if (strcmp(s, "on") == 0 || strcmp(s, "1") == 0) {
        *out = true;
        return true;
    }
    if (strcmp(s, "off") == 0 || strcmp(s, "0") == 0) {
        *out = false;
        return true;
    }
    return false;
}

static int cmd_wifi(int argc, char **argv)
{
    if (argc < 2 || argc > 3) {
        printf("usage: wifi <ssid> [password]   (quote a name with spaces: wifi \"My Net\" secret)\n");
        return 1;
    }
    esp_err_t err = settings_set_wifi(argv[1], argc == 3 ? argv[2] : "");
    if (err != ESP_OK) {
        printf("not stored: %s\n", esp_err_to_name(err));
        return 1;
    }
    printf("stored in NVS; connecting to \"%s\"\n", argv[1]);
    app_post(APP_EV_WIFI_CHANGED, 0, 0);
    return 0;
}

static int cmd_host(int argc, char **argv)
{
    if (argc != 2) {
        printf("usage: host <pc-ip-or-name>[:port]   (the port send_mjpeg.py prints, default 8765)\n");
        return 1;
    }
    char host[64];
    strlcpy(host, argv[1], sizeof(host));
    int port = 8765;
    char *colon = strrchr(host, ':');
    if (colon != NULL) {
        *colon = '\0';
        port = atoi(colon + 1);
    }
    if (host[0] == '\0' || port <= 0 || port > 65535) {
        printf("bad address\n");
        return 1;
    }
    if (settings_set_host(host, (uint16_t)port) != ESP_OK) {
        printf("not stored\n");
        return 1;
    }
    printf("PC address %s:%d stored\n", host, port);
    return 0;
}

static int cmd_key(int argc, char **argv)
{
    if (argc != 2) {
        printf("usage: key <value sent as X-Api-Key>\n");
        return 1;
    }
    return settings_set_key(argv[1]) == ESP_OK ? 0 : 1;
}

static int cmd_start(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    app_post(APP_EV_START, 0, 0);
    return 0;
}

static int cmd_stop(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    app_post(APP_EV_STOP, 0, 0);
    return 0;
}

static int cmd_q(int argc, char **argv)
{
    int q = argc == 2 ? atoi(argv[1]) : 0;
    if (q != 50 && q != 55 && q != 60 && q != 65 && q != 70) {
        printf("usage: q <50|55|60|65|70>\n");
        return 1;
    }
    app_post(APP_EV_SET_Q, q, 0);
    return 0;
}

static int cmd_fps(int argc, char **argv)
{
    int f = argc == 2 ? atoi(argv[1]) : 0;
    if (f < 10 || f > 25) {
        printf("usage: fps <10..25>\n");
        return 1;
    }
    app_post(APP_EV_SET_FPS, f, 0);
    return 0;
}

static int cmd_auto(int argc, char **argv)
{
    bool on;
    if (argc != 2 || !on_off(argv[1], &on)) {
        printf("usage: auto <on|off>   start again 5 s after a session ends by itself (soak test)\n");
        return 1;
    }
    app_post(APP_EV_AUTO, on, 0);
    return 0;
}

static int cmd_sink(int argc, char **argv)
{
    if (argc == 2) {
        for (int m = 0; m < SINK_MODE_COUNT; m++) {
            if (strcmp(argv[1], video_sink_mode_name(m)) == 0) {
                app_post(APP_EV_SINK, m, 0);
                return 0;
            }
        }
    }
    printf("usage: sink <inplace|blit|flip>   (now: %s; only while stopped)\n",
           video_sink_mode_name(video_sink_mode()));
    return 1;
}

static int cmd_arb(int argc, char **argv)
{
    bool on;
    if (argc != 2 || !on_off(argv[1], &on)) {
        printf("usage: arb <on|off>   serialise JPEG decode against LVGL's flush (now: %s)\n",
               video_sink_arbiter() ? "on" : "off");
        return 1;
    }
    app_post(APP_EV_ARBITER, on, 0);
    return 0;
}

static int cmd_vsync(int argc, char **argv)
{
    bool on;
    if (argc != 2 || !on_off(argv[1], &on)) {
        printf("usage: vsync <on|off>   in-place sink: start each decode right after a panel"
               " scan-out (now: %s)\n", video_sink_vsync() ? "on" : "off");
        return 1;
    }
    /* a flag the video task reads once per frame: safe to change while streaming */
    return video_sink_set_vsync(on) == ESP_OK ? 0 : 1;
}

static int cmd_ps(int argc, char **argv)
{
    bool on;
    if (argc != 2 || !on_off(argv[1], &on)) {
        printf("usage: ps <on|off>   Wi-Fi modem power save (off at boot)\n");
        return 1;
    }
    return net_wifi_power_save(on) == ESP_OK ? 0 : 1;
}

static int cmd_card(int argc, char **argv)
{
    int count = argc >= 2 ? atoi(argv[1]) : 1;
    int fps = argc >= 3 ? atoi(argv[2]) : 0;
    if (count < 1 || count > 1000000 || fps < 0 || fps > 60) {
        printf("usage: card [count] [fps]   decode the built-in test card; fps 0 = back to back\n");
        return 1;
    }
    app_post(APP_EV_CARD, count, fps);
    return 0;
}

static int cmd_fill(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    app_post(APP_EV_FILL, 0, 0);
    return 0;
}

static int cmd_stats(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    stats_print_full();
    return 0;
}

static int cmd_reset(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    app_post(APP_EV_RESET_STATS, 0, 0);
    return 0;
}

static int cmd_bright(int argc, char **argv)
{
    int v = argc == 2 ? atoi(argv[1]) : -1;
    if (v < 0 || v > 100) {
        printf("usage: bright <0..100>\n");
        return 1;
    }
    return bsp_display_brightness_set(v) == ESP_OK ? 0 : 1;
}

static int cmd_reboot(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    esp_restart();
    return 0;
}

static int cmd_status(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    s4_settings_t cfg;
    settings_get(&cfg);
    char ip[16];
    net_wifi_ip(ip, sizeof(ip));
    const board_display_t *bd = board_display();
    printf("state        %s\n", app_state_name());
    printf("wifi         \"%s\" %s, IP %s, RSSI %d dBm\n", cfg.ssid, net_wifi_is_up() ? "up" : "DOWN", ip,
           net_wifi_rssi(false));
    printf("pc           %s:%u  (ws://%s:%u" WS_PATH ")\n", cfg.host[0] ? cfg.host : "<not set>", cfg.port,
           cfg.host, cfg.port);
    printf("request      quality %u, %u fps\n", cfg.quality, cfg.fps);
    printf("sink         %s, arbiter %s, vsync %s, decoder timeout %d ms\n",
           video_sink_mode_name(video_sink_mode()), video_sink_arbiter() ? "on" : "off",
           video_sink_vsync() ? "on" : "off", CONFIG_S4_DECODE_TIMEOUT_MS);
    printf("display      rotation %d, fb0 %p fb1 %p, band offset %u, touch %s, scan-outs %u\n",
           bd->rotation, bd->fb[0], bd->fb[1], (unsigned)bd->band_off, bd->has_touch ? "yes" : "no",
           (unsigned)board_display_frame_count());
    printf("heap         internal free %u (min %u), PSRAM free %u (min %u)\n",
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM));
    return 0;
}

static const esp_console_cmd_t s_cmds[] = {
    { .command = "status", .help = "state, addresses, sink, memory", .func = cmd_status },
    { .command = "wifi", .help = "wifi <ssid> [password]: store in NVS and connect", .func = cmd_wifi },
    { .command = "host", .help = "host <pc-ip>[:port]: where send_mjpeg.py runs", .func = cmd_host },
    { .command = "key", .help = "key <value>: sent as X-Api-Key (default s4-spike)", .func = cmd_key },
    { .command = "start", .help = "open the video WebSocket", .func = cmd_start },
    { .command = "stop", .help = "end the session, or leave the test picture", .func = cmd_stop },
    { .command = "q", .help = "q <50|55|60|65|70>: ask the sender for this JPEG quality", .func = cmd_q },
    { .command = "fps", .help = "fps <10..25>: ask the sender for this rate", .func = cmd_fps },
    { .command = "auto", .help = "auto <on|off>: restart 5 s after a session ends by itself", .func = cmd_auto },
    { .command = "sink", .help = "sink <inplace|blit|flip>: where the decoder writes", .func = cmd_sink },
    { .command = "arb", .help = "arb <on|off>: keep JPEG decode and LVGL flush apart", .func = cmd_arb },
    { .command = "vsync", .help = "vsync <on|off>: start in-place decodes right after a scan-out", .func = cmd_vsync },
    { .command = "ps", .help = "ps <on|off>: Wi-Fi modem power save", .func = cmd_ps },
    { .command = "card", .help = "card [count] [fps]: decode the built-in test card (no network)", .func = cmd_card },
    { .command = "fill", .help = "CPU-drawn colour bars in the video band (no decoder)", .func = cmd_fill },
    { .command = "stats", .help = "full report with the per-task CPU table", .func = cmd_stats },
    { .command = "reset", .help = "zero the counters", .func = cmd_reset },
    { .command = "bright", .help = "bright <0..100>: backlight", .func = cmd_bright },
    { .command = "reboot", .help = "restart the board", .func = cmd_reboot },
};

static void run_line(const char *line)
{
    int ret = 0;
    esp_err_t err = esp_console_run(line, &ret);
    if (err == ESP_ERR_NOT_FOUND) {
        printf("unknown command; type help\n");
    } else if (err != ESP_OK && err != ESP_ERR_INVALID_ARG) {
        printf("error: %s\n", esp_err_to_name(err));
    }
    printf("s4> ");
    fflush(stdout);
}

typedef struct {
    char buf[LINE_MAX_LEN];
    size_t len;
    char last;
} line_t;

static void feed(line_t *l, char c)
{
    if (c == '\n' && l->last == '\r') {   /* CR LF counts once */
        l->last = c;
        return;
    }
    l->last = c;
    if (c == '\r' || c == '\n') {
        putchar('\n');
        l->buf[l->len] = '\0';
        l->len = 0;
        if (l->buf[0] != '\0') {
            run_line(l->buf);
        } else {
            printf("s4> ");
            fflush(stdout);
        }
        return;
    }
    if (c == 0x08 || c == 0x7f) {
        if (l->len > 0) {
            l->len--;
            fputs("\b \b", stdout);
            fflush(stdout);
        }
        return;
    }
    if (c >= 0x20 && c < 0x7f && l->len < sizeof(l->buf) - 1) {
        l->buf[l->len++] = c;
        putchar(c);
        fflush(stdout);
    }
}

static void console_task(void *arg)
{
    (void)arg;
    static line_t uart_line, usb_line;
    uint8_t buf[32];
    bool uart_ok = uart_is_driver_installed(UART_NUM_0) ||
                   uart_driver_install(UART_NUM_0, 512, 0, 0, NULL, 0) == ESP_OK;
    if (!uart_ok) {
        ESP_LOGW(TAG, "UART0 driver not available: console input only on USB-Serial/JTAG");
    }
    printf("\nS4 console ready on UART0 and USB-Serial/JTAG. Type help.\ns4> ");
    fflush(stdout);
    for (;;) {
        if (uart_ok) {
            int n = uart_read_bytes(UART_NUM_0, buf, sizeof(buf), pdMS_TO_TICKS(20));
            for (int i = 0; i < n; i++) {
                feed(&uart_line, (char)buf[i]);
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
#if SOC_USB_SERIAL_JTAG_SUPPORTED
        while (usb_serial_jtag_ll_rxfifo_data_available()) {
            int n = usb_serial_jtag_ll_read_rxfifo(buf, sizeof(buf));
            if (n <= 0) {
                break;
            }
            for (int i = 0; i < n; i++) {
                feed(&usb_line, (char)buf[i]);
            }
        }
#endif
    }
}

void console_start(void)
{
    esp_console_config_t cfg = ESP_CONSOLE_CONFIG_DEFAULT();
    cfg.max_cmdline_length = LINE_MAX_LEN;
    cfg.max_cmdline_args = 8;
    if (esp_console_init(&cfg) != ESP_OK) {
        ESP_LOGE(TAG, "esp_console_init failed");
        return;
    }
    esp_console_register_help_command();
    for (size_t i = 0; i < sizeof(s_cmds) / sizeof(s_cmds[0]); i++) {
        esp_console_cmd_register(&s_cmds[i]);
    }
    /* internal stack: the wifi/host/key commands write NVS from this task */
    xTaskCreate(console_task, "s4_console", 5120, NULL, 3, NULL);
}
