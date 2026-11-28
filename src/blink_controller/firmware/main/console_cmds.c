/* Console commands. See console_cmds.h.
 * SPDX-License-Identifier: MIT
 *
 * One esp_console command per subsystem with sub-commands, as spikes/s1_usb_sd/main/cmds.c;
 * type a command alone to see its usage. Secrets are never printed back. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_console.h"
#include "esp_system.h"

#include "alerts.h"
#include "app.h"
#include "clip_scan.h"
#include "clip_upload.h"
#include "console_cmds.h"
#include "diag.h"
#include "evlog.h"
#include "hub_events.h"
#include "live_audio.h"
#include "live_session.h"
#include "ota.h"
#include "sd_card.h"
#include "sd_gate.h"
#include "settings.h"
#include "ui.h"
#include "usb_drive.h"
#include "usb_host_port.h"
#include "wifi_mgr.h"

static bool is(const char *a, const char *b)
{
    return strcmp(a, b) == 0;
}

static int done(esp_err_t err, const char *what)
{
    if (err == ESP_OK) {
        printf("%s\n", what);
        return 0;
    }
    printf("not stored: %s\n", err == ESP_ERR_INVALID_ARG ? "that value cannot be right (see the usage)"
                                                         : esp_err_to_name(err));
    return 1;
}

/* ---------------------------------------------------------------- status / prov */

static int cmd_status(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    const app_boot_info_t *bi = app_boot_info();
    printf("blink_controller %s, reset %s, crashes in a row %lu%s, running %s\n", app_version(),
           bc_reset_name(bi->reset), (unsigned long)bi->crash_count, bi->safe_mode ? " (SAFE MODE)" : "",
           ota_running_str());
    printf("USB drive exported at %lld ms after reset (target 1500)\n", (long long)bi->usb_ready_ms);
    clip_scan_print_status();
    usb_drive_status_t us;
    usb_drive_get_status(&us);
    printf("usb: %s, %s, attaches %lu, tripwire %lu\n", us.started ? "exported" : "NOT exported",
           us.configured ? (us.high_speed ? "configured at high speed" : "configured, NOT high speed") : "no host",
           (unsigned long)us.attaches, (unsigned long)us.tripwire);
    wifi_mgr_print_status();
    hub_events_print_status();
    clip_upload_status_t up;
    clip_upload_get_status(&up);
    printf("uploads: %lu stored, %lu held, %lu failed tries, %lu refused, %llu bytes, %lu queries%s%s%s%s\n",
           (unsigned long)up.stored, (unsigned long)up.held, (unsigned long)up.failed, (unsigned long)up.refused,
           (unsigned long long)up.bytes, (unsigned long)up.queries, up.busy ? ", sending [" : "",
           up.busy ? bc_sm2_root_tag((bc_root_t)up.cur_root) : "", up.busy ? "] " : "", up.busy ? up.cur_path : "");
    if (up.last_outcome[0] != '\0') {
        printf("  last: %s [%s] %s\n", up.last_outcome, bc_sm2_root_tag((bc_root_t)up.last_root), up.last_path);
    }
    sd_gate_stats_t gs;
    sd_gate_get_stats(&gs);
    printf("write gate: refused %lu, device writes %lu (both must be 0)\n", (unsigned long)gs.gate.denied,
           (unsigned long)gs.gate.device_writes);
    if (app_restart_pending()) {
        printf("RESTART PENDING (waits for the Sync Module to be write-idle)\n");
    }
    return 0;
}

static int cmd_prov(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    settings_t s;
    settings_get(&s);
    printf("Wi-Fi network : %s%s%s\n", s.wifi_ssid[0] ? "\"" : "", s.wifi_ssid[0] ? s.wifi_ssid : "NOT SET",
           s.wifi_ssid[0] ? "\"" : "");
    printf("Wi-Fi password: %s\n", s.wifi_pass[0] ? "set" : "none (open network)");
    printf("hub address   : %s\n", s.hub_url[0] ? s.hub_url : "NOT SET");
    printf("device id     : %s\n", s.dev_id[0] ? s.dev_id : "NOT SET");
    printf("device key    : %s\n", s.dev_key[0] ? "set" : "NOT SET");
    printf("provisioned   : %s\n", settings_provisioned() ? "yes" : "no");
    memset(&s, 0, sizeof(s));
    return 0;
}

/* ---------------------------------------------------------------- wifi */

static const char WIFI_USAGE[] =
    "wifi set \"<network>\" [\"<password>\"]   store in NVS (8..63 character password, or none)\n"
    "wifi join                              join the stored network now\n"
    "wifi leave | status | scan\n"
    "wifi history [minutes]                 per-minute RSSI, drops, seconds down (default 60, max 1440)\n"
    "wifi ps on|off                         modem power save outside live view (until restart)\n";

static int cmd_wifi(int argc, char **argv)
{
    if (argc < 2) {
        printf("%s", WIFI_USAGE);
        return 0;
    }
    if (is(argv[1], "set") && argc >= 3) {
        int rc = done(settings_set_wifi(argv[2], argc >= 4 ? argv[3] : ""), "stored; \"wifi join\" or reboot");
        if (argc >= 4) {
            memset(argv[3], 0, strlen(argv[3]));
        }
        return rc;
    }
    if (is(argv[1], "join")) {
        bool ok = wifi_mgr_autoconnect();
        printf("%s\n", ok ? "connected" : "not connected (retrying in the background if a network is stored)");
        if (ok) {
            clip_upload_kick();
        }
        return ok ? 0 : 1;
    }
    if (is(argv[1], "leave")) {
        wifi_mgr_leave();
        return 0;
    }
    if (is(argv[1], "status")) {
        wifi_mgr_print_status();
        return 0;
    }
    if (is(argv[1], "scan")) {
        wifi_mgr_scan_print();
        return 0;
    }
    if (is(argv[1], "history")) {
        wifi_mgr_history_print(argc >= 3 ? atoi(argv[2]) : 60);
        return 0;
    }
    if (is(argv[1], "ps") && argc >= 3 && (is(argv[2], "on") || is(argv[2], "off"))) {
        wifi_mgr_set_ps_pref(is(argv[2], "on"));
        printf("modem power save %s outside live view (until restart)\n", is(argv[2], "on") ? "on" : "off");
        return 0;
    }
    printf("%s", WIFI_USAGE);
    return 1;
}

/* ---------------------------------------------------------------- screen */

static int cmd_screen(int argc, char **argv)
{
    if (argc < 2) {
        int o = ui_brightness_override();
        if (o < 0) {
            printf("backlight automatic (day/night)\nscreen <0-100> | auto\n");
        } else {
            printf("backlight held at %d %%\nscreen <0-100> | auto\n", o);
        }
        return 0;
    }
    if (is(argv[1], "auto")) {
        ui_set_brightness_override(-1);
        evlog(EV_UI, "backlight automatic (console)");
        return 0;
    }
    char *end = NULL;
    long v = strtol(argv[1], &end, 10);
    if (end == argv[1] || *end != '\0' || v < 0 || v > 100) {
        printf("screen <0-100> | auto\n");
        return 1;
    }
    ui_set_brightness_override((int)v);
    evlog(EV_UI, "backlight held at %ld %% (console)", v);
    return 0;
}

/* ---------------------------------------------------------------- hub */

static const char HUB_USAGE[] =
    "hub url http://<host>:<port>   the hub's device listener\n"
    "hub id <device-id>             X-Device-Id, as in the hub's esp_devices ([a-z0-9][a-z0-9_-]*)\n"
    "hub key <device-key>           X-Api-Key (never printed)\n"
    "hub status\n";

static int cmd_hub(int argc, char **argv)
{
    if (argc < 2) {
        printf("%s", HUB_USAGE);
        return 0;
    }
    if (is(argv[1], "url") && argc >= 3) {
        return done(settings_set_hub_url(argv[2]), "stored");
    }
    if (is(argv[1], "id") && argc >= 3) {
        return done(settings_set_device_id(argv[2]), "stored");
    }
    if (is(argv[1], "key") && argc >= 3) {
        int rc = done(settings_set_device_key(argv[2]), "stored");
        memset(argv[2], 0, strlen(argv[2]));
        return rc;
    }
    if (is(argv[1], "status")) {
        hub_events_print_status();
        return 0;
    }
    printf("%s", HUB_USAGE);
    return 1;
}

static int cmd_forget(int argc, char **argv)
{
    if (argc < 2 || !is(argv[1], "ERASE")) {
        printf("forget ERASE   erases the Wi-Fi network, the hub address, the device id and key\n");
        return 1;
    }
    return done(settings_forget_all(), "erased; reboot to apply");
}

/* ---------------------------------------------------------------- usb / sd / drive */

static const char USB_USAGE[] =
    "usb status | scsi\n"
    "usb host                                 what is plugged into the spare socket (USB host)\n"
    "usb id [default|sandisk|stock|kconfig]   identity at the next boot (NVS)   [S2 switch]\n"
    "usb ua on|off|kconfig                    \"medium may have changed\" after each attach [S2 switch]\n"
    "usb medium off | medium on [ua]          test hook: answer \"medium not present\"\n"
    "usb reconnect                            soft disconnect, 5 s, connect (refused while the host writes)\n"
    "usb debug on|off\n";

static int cmd_usb(int argc, char **argv)
{
    if (argc < 2) {
        printf("%s", USB_USAGE);
        return 0;
    }
    if (is(argv[1], "status")) {
        usb_drive_print_status();
        return 0;
    }
    if (is(argv[1], "scsi")) {
        usb_drive_print_scsi();
        return 0;
    }
    if (is(argv[1], "host")) {
        usb_host_port_print();
        return 0;
    }
    if (is(argv[1], "id")) {
        if (argc < 3) {
            usb_drive_status_t s;
            usb_drive_get_status(&s);
            printf("identity now: %s\n", usb_drive_identity_name(s.identity));
            return 0;
        }
        int8_t v = is(argv[2], "default") ? USB_ID_DEFAULT
                   : is(argv[2], "sandisk") ? USB_ID_SANDISK
                   : is(argv[2], "stock") ? USB_ID_STOCK
                   : is(argv[2], "kconfig") ? -1 : -2;
        if (v == -2) {
            printf("%s", USB_USAGE);
            return 1;
        }
        return done(settings_set_usb_identity(v), "stored; takes effect at the next boot");
    }
    if (is(argv[1], "ua") && argc >= 3) {
        int8_t v = is(argv[2], "on") ? 1 : is(argv[2], "off") ? 0 : is(argv[2], "kconfig") ? -1 : -2;
        if (v == -2) {
            printf("%s", USB_USAGE);
            return 1;
        }
        return done(settings_set_usb_ua(v), "stored; takes effect at the next boot");
    }
    if (is(argv[1], "medium") && argc >= 3) {
        usb_drive_set_medium(is(argv[2], "on"), argc >= 4 && is(argv[3], "ua"));
        return 0;
    }
    if (is(argv[1], "reconnect")) {
        bool ok = clip_scan_request_usb_reconnect();
        printf("%s\n", ok ? "reconnecting" : "refused: the Sync Module is writing, or USB is not up");
        return ok ? 0 : 1;
    }
    if (is(argv[1], "debug") && argc >= 3) {
        usb_drive_set_debug(is(argv[2], "on"));
        return 0;
    }
    printf("%s", USB_USAGE);
    return 1;
}

static int cmd_sd(int argc, char **argv)
{
    if (argc >= 2 && is(argv[1], "layout")) {
        sd_card_print_layout();
        return 0;
    }
    sd_card_print_info();
    return 0;
}

static int cmd_drive(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    clip_scan_print_status();
    return 0;
}

static int cmd_clips(int argc, char **argv)
{
    clip_scan_print_table(argc >= 2 ? atoi(argv[1]) : 40);
    return 0;
}

static int cmd_scan(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    clip_scan_request();
    printf("scan requested (it waits for the Sync Module to be write-idle and the 15 s gap)\n");
    return 0;
}

static int cmd_journal(int argc, char **argv)
{
    evlog_dump(argc >= 2 ? atoi(argv[1]) : 0);
    return 0;
}

static int cmd_heap(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    diag_print_heap();
    return 0;
}

static int cmd_tasks(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    diag_print_tasks();
    return 0;
}

/* Bench aid: three of these in a row (each one a panic reset) must bring up safe mode. It drops
 * the USB drive like any reset, hence the confirmation word. */
static int cmd_crash(int argc, char **argv)
{
    if (argc < 2 || !is(argv[1], "CRASH-NOW")) {
        printf("crash CRASH-NOW   panics on purpose (a USB unplug for the Sync Module). Three in a row\n"
               "                  start safe mode; the counter clears after %u s of uptime.\n",
               (unsigned)(BC_BOOT_STABLE_MS / 1000));
        return 1;
    }
    evlog_warn(EV_BOOT, "crash requested on the console");
    esp_system_abort("crash requested on the console");
    return 0;
}

static int cmd_reboot(int argc, char **argv)
{
    bool now = argc >= 2 && is(argv[1], "now");
    app_request_restart("console", now ? 1 : 60000);
    printf("%s\n", now ? "restarting" : "restarting when the Sync Module is write-idle (at most 60 s)");
    return 0;
}

/* ---------------------------------------------------------------- live view */

static int cmd_live(int argc, char **argv)
{
    if (argc < 2 || is(argv[1], "status")) {
        live_print_status();
        return 0;
    }
    if (is(argv[1], "open") && argc >= 3) {
        const char *why = NULL;
        if (!live_open(argv[2], argv[2], &why)) {
            printf("not opened: %s\n", why != NULL ? why : "?");
            return 1;
        }
        printf("opening live view of %s (\"live stop\" or the Stop button ends it)\n", argv[2]);
        return 0;
    }
    if (is(argv[1], "stop")) {
        live_stop();
        return 0;
    }
    if (is(argv[1], "vol") && argc >= 3) {
        int v = atoi(argv[2]);
        if (v < 0 || v > 100) {
            printf("volume 0..100\n");
            return 1;
        }
        live_audio_set_volume(v);
        printf("volume %d (stored)\n", v);
        return 0;
    }
    if (is(argv[1], "mute") && argc >= 3 && (is(argv[2], "on") || is(argv[2], "off"))) {
        live_audio_set_muted(is(argv[2], "on"));
        return 0;
    }
    if (is(argv[1], "amp") && argc >= 4 && is(argv[2], "hold") && (is(argv[3], "on") || is(argv[3], "off"))) {
        bool on = is(argv[3], "on");
        live_audio_set_amp_hold(on);
        evlog(EV_UI, "live: amplifier hold %s (console)", on ? "on" : "off");
        printf("amplifier %s (until restart)\n", on ? "held on" : "on only during live view");
        return 0;
    }
    printf("live [status] | open <camera-id> | stop | vol <0..100> | mute on|off | amp hold on|off\n");
    return 1;
}

/* ---------------------------------------------------------------- alerts */

/* A synthetic message through the same path as the hub's: the first-boot check of the banner,
 * the tile highlight, the chime and the wake without waiting for a clip. */
static int cmd_alert(int argc, char **argv)
{
    static EXT_RAM_BSS_ATTR bc_hubmsg_t m;
    if (argc < 2 || is(argv[1], "status")) {
        alerts_print_status();
        return 0;
    }
    if (is(argv[1], "test") && argc >= 3) {
        const bool bell = argc >= 4 && is(argv[3], "doorbell");
        const int event_at = bell ? 4 : 3;
        memset(&m, 0, sizeof(m));
        if (argc >= 4 && (is(argv[3], "motion") || is(argv[3], "clip"))) {
            /* the quiet highlights: immediate movement (green) and a fresh clip from the queue (yellow) */
            strlcpy(m.camera, argv[2], sizeof(m.camera));
            m.ts = (uint64_t)time(NULL);
            if (is(argv[3], "motion")) {
                m.type = BC_HM_MOTION;
                alerts_on_motion(&m);
            } else {
                m.type = BC_HM_EVENT;
                strlcpy(m.kind, "motion", sizeof(m.kind));
                strlcpy(m.src, "clip", sizeof(m.src));
                m.fresh = true;
                alerts_on_event(&m);
            }
            printf("quiet highlight sent through the display's own path\n");
            return 0;
        }
        m.type = bell ? BC_HM_DOORBELL : BC_HM_ALERT;
        strlcpy(m.camera, argv[2], sizeof(m.camera));
        strlcpy(m.kind, bell ? "doorbell" : "motion", sizeof(m.kind));
        m.ts = (uint64_t)time(NULL);
        if (!bell) {
            strlcpy(m.label, "person", sizeof(m.label));
            strlcpy(m.title, "Person at the test camera", sizeof(m.title));
        }
        if (argc > event_at) {
            strlcpy(m.event, argv[event_at], sizeof(m.event));   /* an event id: the banner fetches its still */
        }
        alerts_on_message(&m, argv[2]);
        printf("alert sent through the display's own path (see \"alert status\")\n");
        return 0;
    }
    printf("alert [status] | test <camera-id> [doorbell|motion|clip] [<event-id>]\n");
    return 1;
}

/* ---------------------------------------------------------------- registration */

void console_cmds_register(void)
{
    static const esp_console_cmd_t cmds[] = {
        { .command = "status", .help = "one-screen summary", .func = cmd_status },
        { .command = "prov", .help = "what is provisioned (secrets shown as set / not set)", .func = cmd_prov },
        { .command = "wifi",
          .help = "wifi set \"<network>\" [\"<password>\"] | join | leave | status | scan | history [min] | ps on|off",
          .func = cmd_wifi },
        { .command = "hub", .help = "hub url <http://host:port> | id <device-id> | key <key> | status",
          .func = cmd_hub },
        { .command = "forget", .help = "forget ERASE: erase Wi-Fi and hub settings", .func = cmd_forget },
        { .command = "screen", .help = "screen <0-100> | auto: hold the backlight (Wi-Fi tests)", .func = cmd_screen },
        { .command = "usb", .help = "usb status | scsi | host | id | ua | medium | reconnect | debug", .func = cmd_usb },
        { .command = "sd", .help = "sd [info] | layout", .func = cmd_sd },
        { .command = "drive", .help = "drive state machine and clip counts", .func = cmd_drive },
        { .command = "clips", .help = "clips [n]: the clip table", .func = cmd_clips },
        { .command = "scan", .help = "ask for a scan", .func = cmd_scan },
        { .command = "journal", .help = "journal [n]: the event journal", .func = cmd_journal },
        { .command = "heap", .help = "free memory", .func = cmd_heap },
        { .command = "live",
          .help = "live [status] | open <camera-id> | stop | vol <0..100> | mute on|off | amp hold on|off",
          .func = cmd_live },
        { .command = "alert", .help = "alert [status] | test <camera-id> [doorbell] [<event-id>]", .func = cmd_alert },
        { .command = "tasks", .help = "tasks, stacks, CPU", .func = cmd_tasks },
        { .command = "reboot", .help = "reboot [now]: planned restart (waits for the drive to be idle)",
          .func = cmd_reboot },
        { .command = "crash", .help = "crash CRASH-NOW: panic on purpose (safe-mode test)", .func = cmd_crash },
    };
    esp_console_register_help_command();
    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
        esp_console_cmd_register(&cmds[i]);
    }
}
