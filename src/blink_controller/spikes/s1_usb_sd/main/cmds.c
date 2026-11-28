/* Console commands. One esp_console command per subsystem, each with sub-commands; type a
 * command alone to see its usage. */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_console.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "nvs.h"

#include "cmds.h"
#include "common.h"
#include "console_io.h"
#include "diag.h"
#include "evt.h"
#include "net_test.h"
#include "sd_card.h"
#include "sd_test.h"
#include "sd_trace.h"
#include "usb_drive.h"
#include "wifi_link.h"

#define NVS_KEY_AUTORUN "autorun"
#define AUTORUN_MAX     200

static volatile bool s_live;

static bool is(const char *a, const char *b)
{
    return strcmp(a, b) == 0;
}

static uint32_t arg_u32(int argc, char **argv, int idx, uint32_t dflt)
{
    if (idx >= argc) {
        return dflt;
    }
    char *end = NULL;
    const unsigned long v = strtoul(argv[idx], &end, 0);
    return (end == argv[idx]) ? dflt : (uint32_t)v;
}

static int ret_of(esp_err_t err)
{
    return err == ESP_OK ? 0 : 1;
}

/* ---------------------------------------------------------------- sd */

static const char SD_USAGE[] =
    "sd init [khz] [width] [phase] [nopull]   bring the card up: 20000|40000 kHz, 4|1 bit (default 20000 4)\n"
    "sd deinit                                release the card and switch its supply off\n"
    "sd power on|off                          LDO channel 4 only, for measuring at the socket\n"
    "sd info                                  card identity, speed, bus width\n"
    "sd layout                                partition table and filesystem (read-only)\n"
    "sd read <lba> [count]                    hex dump of sectors\n"
    "sd readtest <mb> [start_mb] [chunk_kb]   sequential read, counts errors (changes nothing)\n"
    "sd verifytest <mb> [start_mb] [chunk_kb] compare with the pattern of an earlier writetest\n"
    "sd writetest " SD_TEST_CONFIRM_WORD " <mb> [start_mb] [chunk_kb]\n"
    "                                         DESTRUCTIVE write + verify on a scratch card\n"
    "sd stop                                  stop a running test\n";

static int cmd_sd(int argc, char **argv)
{
    if (argc < 2) {
        printf("%s", SD_USAGE);
        return 0;
    }
    const char *sub = argv[1];

    if (is(sub, "init")) {
        if (usb_drive_started()) {
            printf("USB is started: \"usb stop\" first\n");
            return 1;
        }
        sd_card_cfg_t cfg = SD_CARD_CFG_DEFAULT();
        cfg.freq_khz = arg_u32(argc, argv, 2, cfg.freq_khz);
        cfg.width = (int)arg_u32(argc, argv, 3, (uint32_t)cfg.width);
        cfg.delay_phase = (int)arg_u32(argc, argv, 4, 0);
        for (int i = 2; i < argc; i++) {
            if (is(argv[i], "nopull")) {
                cfg.internal_pullup = false;
            }
        }
        if (cfg.freq_khz == 20 || cfg.freq_khz == 40) {
            cfg.freq_khz *= 1000; /* "sd init 40" means 40 MHz */
        }
        return ret_of(sd_card_init(&cfg));
    }
    if (is(sub, "deinit")) {
        if (usb_drive_started()) {
            printf("USB is started: \"usb stop\" first\n");
            return 1;
        }
        if (sd_test_running()) {
            printf("a card test is running: \"sd stop\" first\n");
            return 1;
        }
        return ret_of(sd_card_deinit());
    }
    if (is(sub, "power") && argc >= 3) {
        const bool on = is(argv[2], "on");
        const esp_err_t err = sd_card_power(on);
        if (err == ESP_OK) {
            printf("LDO channel 4 is %s\n", sd_card_power_is_on() ? "ON at 3300 mV" : "off");
        }
        return ret_of(err);
    }
    if (is(sub, "info")) {
        sd_card_print_info();
        return 0;
    }
    if (is(sub, "layout")) {
        return ret_of(sd_card_print_layout());
    }
    if (is(sub, "read") && argc >= 3) {
        return ret_of(sd_card_dump_sectors(arg_u32(argc, argv, 2, 0), arg_u32(argc, argv, 3, 1)));
    }
    if (is(sub, "readtest") || is(sub, "verifytest")) {
        if (argc < 3) {
            printf("%s", SD_USAGE);
            return 1;
        }
        const sd_test_args_t a = {
            .mode = is(sub, "readtest") ? SD_TEST_READ : SD_TEST_VERIFY,
            .megabytes = arg_u32(argc, argv, 2, 0),
            .start_mb = arg_u32(argc, argv, 3, 0),
            .chunk_kb = arg_u32(argc, argv, 4, 8),
        };
        return ret_of(sd_test_start(&a));
    }
    if (is(sub, "writetest")) {
        if (argc < 4 || !is(argv[2], SD_TEST_CONFIRM_WORD)) {
            printf("This test OVERWRITES the card. To run it, the first argument must be the exact\n"
                   "word %s, for example:\n    sd writetest %s 10240\n",
                   SD_TEST_CONFIRM_WORD, SD_TEST_CONFIRM_WORD);
            return 1;
        }
        const sd_test_args_t a = {
            .mode = SD_TEST_WRITE_VERIFY,
            .megabytes = arg_u32(argc, argv, 3, 0),
            .start_mb = arg_u32(argc, argv, 4, 0),
            .chunk_kb = arg_u32(argc, argv, 5, 8),
        };
        return ret_of(sd_test_start(&a));
    }
    if (is(sub, "stop")) {
        sd_test_stop();
        return 0;
    }
    printf("%s", SD_USAGE);
    return 1;
}

/* ---------------------------------------------------------------- ram */

static int cmd_ram(int argc, char **argv)
{
    if (argc >= 2 && is(argv[1], "on")) {
        if (usb_drive_started()) {
            printf("USB is started: \"usb stop\" first\n");
            return 1;
        }
        return ret_of(ramdisk_create(arg_u32(argc, argv, 2, 16)));
    }
    if (argc >= 2 && is(argv[1], "off")) {
        if (usb_drive_started()) {
            printf("USB is started: \"usb stop\" first\n");
            return 1;
        }
        if (sd_test_running()) {
            printf("a card test is running: \"sd stop\" first\n");
            return 1;
        }
        return ret_of(ramdisk_destroy());
    }
    printf("ram on [mb]   use a PSRAM RAM disk (1..24 MB, default 16) instead of the card\n"
           "ram off       free it\n");
    return 0;
}

/* ---------------------------------------------------------------- usb */

static const char USB_USAGE[] =
    "usb start                 expose the backing store (card or RAM disk) on the high-speed port\n"
    "usb stop                  soft-disconnect and remove the USB stack\n"
    "usb status                bus state, speed, attach timing, storage owner\n"
    "usb disconnect            tud_disconnect(): leave the bus\n"
    "usb connect               tud_connect(): rejoin the bus\n"
    "usb cycle <seconds>       disconnect, wait, connect, report the re-attach time\n"
    "usb medium off            answer \"medium not present\" (card untouched)\n"
    "usb medium on [ua]        medium back; \"ua\" adds one \"medium may have changed\" unit attention\n"
    "usb id [default|sandisk|stock]   identity for the next \"usb start\" (stored)\n"
    "usb debug on|off          verbose esp_tinyusb logging, every TEST UNIT READY journalled\n"
    "usb scsi                  SCSI command counters, unsupported commands\n";

static int cmd_usb(int argc, char **argv)
{
    if (argc < 2) {
        printf("%s", USB_USAGE);
        return 0;
    }
    const char *sub = argv[1];

    if (is(sub, "start")) {
        return ret_of(usb_drive_start());
    }
    if (is(sub, "stop")) {
        return ret_of(usb_drive_stop());
    }
    if (is(sub, "status")) {
        usb_drive_print_status();
        return 0;
    }
    if (is(sub, "disconnect")) {
        return ret_of(usb_drive_soft_disconnect());
    }
    if (is(sub, "connect")) {
        return ret_of(usb_drive_soft_connect());
    }
    if (is(sub, "cycle")) {
        const uint32_t secs = arg_u32(argc, argv, 2, 10);
        if (secs == 0 || secs > 600) {
            printf("seconds must be 1..600\n");
            return 1;
        }
        if (usb_drive_soft_disconnect() != ESP_OK) {
            return 1;
        }
        printf("staying off the bus for %lu s ...\n", (unsigned long)secs);
        vTaskDelay(pdMS_TO_TICKS(secs * 1000));
        const int64_t t_connect = s1_now_us();
        if (usb_drive_soft_connect() != ESP_OK) {
            return 1;
        }
        /* wait for the host to configure the drive again */
        for (int i = 0; i < 600; i++) {
            if (usb_drive_last_attach_us() > t_connect) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        const int64_t t_attach = usb_drive_last_attach_us();
        if (t_attach > t_connect) {
            printf("host re-attached %lld ms after tud_connect()\n", (long long)((t_attach - t_connect) / 1000));
            /* give it a moment, then show whether it started reading and writing again */
            vTaskDelay(pdMS_TO_TICKS(3000));
            usb_drive_print_status();
        } else {
            printf("NO re-attach within 60 s of tud_connect(). The host needs a physical replug,\n"
                   "or an action in its app. Write that down: it is the S2 result.\n");
        }
        return 0;
    }
    if (is(sub, "medium") && argc >= 3) {
        if (is(argv[2], "off")) {
            usb_drive_set_medium(false, false);
            printf("answering \"not ready, medium not present\" from now on\n");
        } else {
            const bool ua = (argc >= 4 && is(argv[3], "ua"));
            usb_drive_set_medium(true, ua);
            printf("medium present again%s\n", ua ? ", one unit attention queued" : " (no media-changed signal)");
        }
        return 0;
    }
    if (is(sub, "id")) {
        if (argc >= 3) {
            usb_identity_t id;
            if (is(argv[2], "default")) {
                id = USB_ID_DEFAULT;
            } else if (is(argv[2], "sandisk")) {
                id = USB_ID_SANDISK;
            } else if (is(argv[2], "stock")) {
                id = USB_ID_STOCK;
            } else {
                printf("usb id default|sandisk|stock\n");
                return 1;
            }
            const esp_err_t err = usb_drive_set_identity(id);
            if (err != ESP_OK) {
                printf("storing the identity failed: %s\n", esp_err_to_name(err));
                return 1;
            }
            if (usb_drive_started()) {
                printf("stored; it takes effect at the next \"usb start\"\n");
            }
        }
        printf("USB identity: %s\n", usb_drive_identity_name(usb_drive_get_identity()));
        printf("  default = Espressif VID 303A, self-powered, INQUIRY \"ESP32-P4 / USB SD Drive\"\n"
               "  sandisk = 0781:5571 \"SanDisk Cruzer Fit\", bus-powered 200 mA (S2 fallback)\n"
               "  stock   = esp_tinyusb's untouched defaults\n");
        return 0;
    }
    if (is(sub, "debug") && argc >= 3) {
        usb_drive_set_debug(is(argv[2], "on"));
        return 0;
    }
    if (is(sub, "scsi")) {
        usb_drive_print_scsi();
        return 0;
    }
    printf("%s", USB_USAGE);
    return 1;
}

/* ---------------------------------------------------------------- trace, stats, events */

static int cmd_trace(int argc, char **argv)
{
    if (argc >= 2 && is(argv[1], "dump")) {
        sd_trace_dump((int)arg_u32(argc, argv, 2, 40), false);
        return 0;
    }
    if (argc >= 2 && is(argv[1], "csv")) {
        /* events first, so the analyser has the marks and USB events of the same period */
        evt_dump(0);
        const int n = (argc >= 3 && is(argv[2], "all")) ? 0 : (int)arg_u32(argc, argv, 2, 0);
        sd_trace_dump(n, true);
        return 0;
    }
    if (argc >= 3 && is(argv[1], "live")) {
        s_live = is(argv[2], "on");
        printf("live trace %s\n", s_live ? "on: new T, and E, lines are printed as they happen" : "off");
        return 0;
    }
    if (argc >= 3 && is(argv[1], "all")) {
        sd_trace_set_record_all(is(argv[2], "on"));
        printf("recording %s\n", sd_trace_get_record_all() ? "every card command"
               : "data, erase, refused and failed commands");
        return 0;
    }
    if (argc >= 2 && is(argv[1], "clear")) {
        sd_trace_clear();
        printf("trace ring cleared\n");
        return 0;
    }
    printf("trace dump [n]      newest n card commands, readable (default 40)\n"
           "trace csv [n|all]   events, then card commands as CSV for tools/trace_analyze.py\n"
           "trace live on|off   print each new record as it happens\n"
           "trace all on|off    also record status polls and other non-data commands\n"
           "trace clear         empty the ring\n");
    return 0;
}

static int cmd_stats(int argc, char **argv)
{
    if (argc >= 2 && is(argv[1], "reset")) {
        sd_trace_reset_stats();
        printf("card statistics reset\n");
        return 0;
    }
    sd_trace_print_stats();
    return 0;
}

static int cmd_gate(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    sd_trace_gate_print();
    return 0;
}

static int cmd_events(int argc, char **argv)
{
    evt_dump((int)arg_u32(argc, argv, 1, 40));
    return 0;
}

static int cmd_mark(int argc, char **argv)
{
    char text[EVT_TEXT_LEN] = "";
    for (int i = 1; i < argc; i++) {
        if (i > 1) {
            strlcat(text, " ", sizeof(text));
        }
        strlcat(text, argv[i], sizeof(text));
    }
    evt_log("MARK", "%s", text);
    printf("mark at %lld ms: %s\n", (long long)(s1_now_us() / 1000), text);
    return 0;
}

/* ---------------------------------------------------------------- wifi, net */

static int cmd_wifi(int argc, char **argv)
{
    if (argc >= 3 && is(argv[1], "set")) {
        const esp_err_t err = wifi_link_set_credentials(argv[2], argc >= 4 ? argv[3] : "");
        if (err != ESP_OK) {
            printf("storing the credentials failed: %s\n", esp_err_to_name(err));
            return 1;
        }
        printf("stored in NVS (namespace \"%s\"). Put quotes around a name or password with spaces.\n",
               S1_NVS_NAMESPACE);
        return 0;
    }
    if (argc >= 2 && is(argv[1], "up")) {
        return wifi_link_up(argc >= 3 && is(argv[2], "hold")) ? 0 : 1;
    }
    if (argc >= 2 && is(argv[1], "join")) {
        return wifi_link_join() ? 0 : 1;
    }
    if (argc >= 2 && is(argv[1], "leave")) {
        wifi_link_leave();
        return 0;
    }
    if (argc >= 2 && is(argv[1], "status")) {
        wifi_link_print_status();
        return 0;
    }
    if (argc >= 2 && is(argv[1], "scan")) {
        wifi_link_scan_print();
        return 0;
    }
    if (argc >= 2 && is(argv[1], "forget")) {
        return ret_of(wifi_link_forget());
    }
    printf("wifi set <ssid> [password]   store credentials in NVS\n"
           "wifi up [hold]               start the C6 coprocessor link only; \"hold\" keeps the card\n"
           "                             off the shared SDMMC controller while it starts\n"
           "wifi join                    link up if needed, then connect\n"
           "wifi leave | status | scan | forget\n");
    return 0;
}

static int cmd_net(int argc, char **argv)
{
    if (argc >= 3 && (is(argv[1], "tx") || is(argv[1], "rx"))) {
        return ret_of(net_test_start(is(argv[1], "tx"), argv[2],
                                     (uint16_t)arg_u32(argc, argv, 3, NET_TEST_DEFAULT_PORT),
                                     arg_u32(argc, argv, 4, 30)));
    }
    if (argc >= 2 && is(argv[1], "stop")) {
        net_test_stop();
        return 0;
    }
    printf("net tx <pc-ip> [port] [seconds]   send to tools/net_peer.py (default port %d, 30 s)\n"
           "net rx <pc-ip> [port] [seconds]   receive from it\n"
           "net stop\n", NET_TEST_DEFAULT_PORT);
    return 0;
}

/* ---------------------------------------------------------------- system */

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

static int cmd_boot(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    diag_print_boot();
    return 0;
}

static int cmd_status(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    sdt_stats_t st;
    sd_trace_get_stats(&st);
    printf("uptime %lld s, unexpected restarts since power-on: %lu\n", (long long)(s1_now_us() / 1000000),
           (unsigned long)diag_unexpected_restarts());
    printf("backing: %s", backing_name());
    if (backing_card() != NULL) {
        printf(", %llu MB", (unsigned long long)(backing_sectors() / 2048));
    }
    printf("; card supply (LDO 4) %s\n", sd_card_power_is_on() ? "on" : "off");
    usb_drive_print_brief();
    wifi_link_print_brief();
    printf("card: host reads %llu, host writes %llu, I/O errors %llu, gate refusals %llu, host write idle %lld ms\n",
           (unsigned long long)st.host_reads, (unsigned long long)st.host_writes,
           (unsigned long long)(st.io_err_timeout + st.io_err_crc + st.io_err_other),
           (unsigned long long)st.gate_rejects, (long long)sd_trace_ms_since_host_write());
    printf("jobs: card test %s, network test %s, live trace %s\n", sd_test_running() ? "RUNNING" : "idle",
           net_test_running() ? "RUNNING" : "idle", s_live ? "on" : "off");
    printf("internal RAM free %u bytes (minimum ever %u)\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    return 0;
}

/* For autorun lists: "sd init; wait 3000; usb start" keeps the drive away for a known time
 * after a reboot (spike S2, "reaction to a 3 s reboot"). */
static int cmd_wait(int argc, char **argv)
{
    const uint32_t ms = arg_u32(argc, argv, 1, 0);
    if (argc < 2 || ms > 600000) {
        printf("wait <milliseconds>   0..600000\n");
        return 1;
    }
    vTaskDelay(pdMS_TO_TICKS(ms));
    printf("waited %lu ms (now %lld ms after boot)\n", (unsigned long)ms, (long long)(s1_now_us() / 1000));
    return 0;
}

static int cmd_reboot(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    const int64_t idle = sd_trace_ms_since_host_write();
    if (usb_drive_started() && idle >= 0 && idle < 5000) {
        printf("note: the host wrote %lld ms ago; rebooting now is like pulling a USB stick mid-write\n",
               (long long)idle);
    }
    printf("rebooting at %lld ms\n", (long long)(s1_now_us() / 1000));
    diag_reboot();
}

/* ---------------------------------------------------------------- autorun */

static bool autorun_load(char *out, size_t cap)
{
    nvs_handle_t h;
    out[0] = '\0';
    if (nvs_open(S1_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = cap;
    const esp_err_t err = nvs_get_str(h, NVS_KEY_AUTORUN, out, &len);
    nvs_close(h);
    if (err != ESP_OK) {
        out[0] = '\0';
    }
    return out[0] != '\0';
}

static int cmd_autorun(int argc, char **argv)
{
    char buf[AUTORUN_MAX];
    if (argc >= 3 && is(argv[1], "set")) {
        buf[0] = '\0';
        for (int i = 2; i < argc; i++) {
            if (i > 2) {
                strlcat(buf, " ", sizeof(buf));
            }
            if (strlcat(buf, argv[i], sizeof(buf)) >= sizeof(buf)) {
                printf("too long (max %d characters)\n", AUTORUN_MAX - 1);
                return 1;
            }
        }
        if (strstr(buf, "writetest") != NULL) {
            printf("refused: the destructive test is never run automatically\n");
            return 1;
        }
        nvs_handle_t h;
        esp_err_t err = nvs_open(S1_NVS_NAMESPACE, NVS_READWRITE, &h);
        if (err == ESP_OK) {
            err = nvs_set_str(h, NVS_KEY_AUTORUN, buf);
            if (err == ESP_OK) {
                err = nvs_commit(h);
            }
            nvs_close(h);
        }
        printf("%s: %s\n", err == ESP_OK ? "stored, runs at every boot" : "storing failed", buf);
        return ret_of(err);
    }
    if (argc >= 2 && is(argv[1], "clear")) {
        nvs_handle_t h;
        if (nvs_open(S1_NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
            nvs_erase_key(h, NVS_KEY_AUTORUN);
            nvs_commit(h);
            nvs_close(h);
        }
        printf("autorun cleared\n");
        return 0;
    }
    if (autorun_load(buf, sizeof(buf))) {
        printf("autorun: %s\n", buf);
    } else {
        printf("autorun: (none)\n");
    }
    printf("autorun set \"<command>; <command>; ...\"   run at every boot, e.g. \"sd init; usb start\"\n"
           "autorun clear\n");
    return 0;
}

void cmds_autorun(void)
{
    char buf[AUTORUN_MAX];
    if (!autorun_load(buf, sizeof(buf))) {
        return;
    }
    if (diag_last_boot_crashed()) {
        printf("\n*** autorun SKIPPED: the previous run ended in a crash or a watchdog reset.\n"
               "*** Stored commands: %s\n\n", buf);
        return;
    }
    printf("\nautorun (stored earlier with \"autorun set\"; \"autorun clear\" removes it): %s\n", buf);
    if (strstr(buf, "usb start") != NULL) {
        printf("*** this list starts the USB drive: the host will see it within seconds ***\n");
    }
    char *save = NULL;
    for (char *cmd = strtok_r(buf, ";", &save); cmd != NULL; cmd = strtok_r(NULL, ";", &save)) {
        while (*cmd == ' ') {
            cmd++;
        }
        if (*cmd == '\0') {
            continue;
        }
        printf("[autorun +%lld ms] %s\n", (long long)(s1_now_us() / 1000), cmd);
        if (console_io_run(cmd) != 0) {
            printf("[autorun] \"%s\" failed; the remaining commands are skipped\n", cmd);
            break;
        }
    }
    printf("[autorun +%lld ms] done\n\n", (long long)(s1_now_us() / 1000));
}

/* ---------------------------------------------------------------- live printer */

static void live_task(void *arg)
{
    (void)arg;
    uint32_t t_seq = 0;
    uint32_t e_seq = 0;
    sdt_rec_t batch[16];

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(50));
        if (!s_live) {
            t_seq = sd_trace_next_seq();
            e_seq = evt_next_seq();
            continue;
        }
        while (e_seq != evt_next_seq()) {
            evt_rec_t e;
            if (evt_get(e_seq, &e)) {
                evt_print(&e);
            }
            e_seq++;
        }
        if ((int32_t)(sd_trace_next_seq() - t_seq) < 0) {
            t_seq = sd_trace_next_seq(); /* the ring was cleared */
        }
        for (;;) {
            uint32_t lost = 0;
            const uint32_t n = sd_trace_copy(t_seq, batch, 16, &lost);
            if (lost != 0) {
                printf("# %lu trace records lost (the console is slower than the card)\n", (unsigned long)lost);
                t_seq += lost;
            }
            if (n == 0) {
                break;
            }
            for (uint32_t i = 0; i < n; i++) {
                sd_trace_print_rec(&batch[i], true);
            }
            t_seq += n;
        }
    }
}

/* ---------------------------------------------------------------- registration */

void cmds_register(void)
{
    const esp_console_cmd_t cmds[] = {
        { .command = "status", .help = "one-screen summary of everything", .func = cmd_status },
        { .command = "sd", .help = "SD card: init, info, layout, read, tests (type \"sd\" for the list)", .func = cmd_sd },
        { .command = "ram", .help = "PSRAM RAM disk as the backing store: ram on [mb] | ram off", .func = cmd_ram },
        { .command = "usb", .help = "USB drive: start, stop, status, disconnect, connect, cycle, medium, id, debug, scsi", .func = cmd_usb },
        { .command = "trace", .help = "card command trace: dump, csv, live, all, clear", .func = cmd_trace },
        { .command = "stats", .help = "card counters, latency, host write gaps; \"stats reset\"", .func = cmd_stats },
        { .command = "gate", .help = "write gate state", .func = cmd_gate },
        { .command = "events", .help = "event journal (USB, SCSI, sense, Wi-Fi, marks): events [n]", .func = cmd_events },
        { .command = "mark", .help = "put a note in the event journal: mark <text>", .func = cmd_mark },
        { .command = "wifi", .help = "Wi-Fi: set, up, join, leave, status, scan, forget", .func = cmd_wifi },
        { .command = "net", .help = "TCP throughput to tools/net_peer.py: net tx|rx <pc-ip> [port] [s]", .func = cmd_net },
        { .command = "heap", .help = "free memory", .func = cmd_heap },
        { .command = "tasks", .help = "task list with stack head-room and CPU share", .func = cmd_tasks },
        { .command = "boot", .help = "reset reason and what ended the previous run", .func = cmd_boot },
        { .command = "autorun", .help = "commands to run at boot: autorun set \"...\" | clear", .func = cmd_autorun },
        { .command = "wait", .help = "pause the console (for autorun lists): wait <ms>", .func = cmd_wait },
        { .command = "reboot", .help = "restart the board", .func = cmd_reboot },
    };
    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
        ESP_ERROR_CHECK(esp_console_cmd_register(&cmds[i]));
    }
    esp_console_register_help_command();

    xTaskCreate(live_task, "trace_live", 4096, NULL, 2, NULL);
}
