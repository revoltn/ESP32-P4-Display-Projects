/* Wi-Fi via esp_wifi_remote -> esp_hosted SDIO (slot 1) -> ESP32-C6.
 *
 * Provenance: adapted from src/bedside_clock/main/wifi_mgr.h (MIT, same author). */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Register for coprocessor events. Call once at boot (does not touch the C6). */
void wifi_mgr_boot(void);

/* Blocking: bring up the C6 link if needed and join the stored network. With stored
 * credentials a failure keeps a background retry every 15 s. False when not configured. */
bool wifi_mgr_autoconnect(void);
/* Blocking: join the given network (console "wifi join"). */
bool wifi_mgr_connect(const char *ssid, const char *pass);
void wifi_mgr_leave(void);

bool wifi_mgr_is_connected(void);
void wifi_mgr_ip(char *out, size_t cap);
/* Cached RSSI (sampled every 10 s by wifi_mgr's own timer, on the worker); false if none yet.
 * Lock-free. */
bool wifi_mgr_rssi(int *out);
/* One esp_hosted RPC (bounded 1 s): never from LVGL. */
void wifi_mgr_refresh_rssi(void);
/* Live view asks for modem power save off (no DTIM sleep between frames, as spike S4 ran) and
 * back on at the end. "On" means the preference below, which is on (WIFI_PS_MIN_MODEM, the
 * default) unless the console turned it off. One RPC, bounded 1 s; never from LVGL. */
void wifi_mgr_set_power_save(bool on);
/* Console "wifi ps on|off": the power-save preference outside live view. Not stored. */
void wifi_mgr_set_ps_pref(bool on);

/* Link diagnostics (2026-11-22). Every drop is journaled with its reason in words, the RSSI
 * before it, how long the link had been up and what else was running; every reconnect with the
 * time down, the attempts, the last failure, channel and AP. */
typedef struct {
    uint32_t drops;          /* link losses since boot (a requested leave is not one) */
    uint32_t down_total_s;   /* seconds without a link since boot (a network stored) */
    uint32_t attempts;       /* connect attempts since boot */
    int      last_reason;    /* the last disconnect reason, -1 none */
    int      channel;        /* 0 unknown */
    bool     power_save;     /* what was last applied */
} wifi_diag_t;
void wifi_mgr_get_diag(wifi_diag_t *out);
/* Lowest and highest RSSI sampled since the previous call (the status heartbeat). */
bool wifi_mgr_take_rssi_window(int *min, int *max);
/* Console: per-minute RSSI, drops and seconds down for the last `minutes` (max 1440). */
void wifi_mgr_history_print(int minutes);
/* Words for a disconnect reason ("beacon timeout"). */
const char *wifi_mgr_reason_str(int reason);
/* Short status for the screens: "connected", "connecting", "no network set", ... */
const char *wifi_mgr_state_str(void);
uint32_t wifi_mgr_transport_failures(void);

void wifi_mgr_scan_print(void);
void wifi_mgr_print_status(void);

#ifdef __cplusplus
}
#endif
