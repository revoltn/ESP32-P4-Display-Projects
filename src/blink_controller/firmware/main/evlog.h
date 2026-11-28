/* evlog - persistent event journal.
 *
 * Provenance: copied from src/bedside_clock/main/evlog.h (MIT, same author) and adapted for
 * blink_controller: own NVS namespace and event codes, a level per entry, a console dump,
 * and a hook that forwards warnings and errors to the hub as "journal" messages.
 *
 * A small ring of one-line events that survives reboots. Two copies:
 *   - a __NOINIT_ATTR ring in internal DRAM: survives every reset except power-on, at zero
 *     flash cost, so the entries written seconds before a panic are still there at boot;
 *   - one NVS blob mirror written by the worker ~2 s after a warning or error, ~30 s after an
 *     info line (fewer flash writes; a power cut loses at most 30 s of info lines, and the hub
 *     holds a copy of every line anyway).
 *
 * evlog() never blocks and never touches flash: a portMUX copy into the ring plus a timer
 * kick. Safe from any task. Not ISR-safe. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 64 x 112 B = 7 KB of internal noinit RAM. Lines are long enough for a whole Wi-Fi drop record
 * ("dropped: beacon timeout (200), -97 dBm (min -98 in 60 s), up 3m12s; amp on, uploading").
 * Routine lines (each stored clip) stay out of the journal: the hub has those, and 48 of them
 * once pushed every Wi-Fi drop out of view within an hour. */
#define EVLOG_CAP      64
#define EVLOG_TEXT_LEN 96

enum {
    EV_BOOT = 0,
    EV_TIME,
    EV_WIFI,
    EV_USB,
    EV_SD,
    EV_CLIP,
    EV_HUB,
    EV_UI,
    EV_ERR,
};

enum { EVL_INFO = 0, EVL_WARN = 1, EVL_ERROR = 2 };

typedef struct {
    int64_t  epoch;     /* wall time, 0 = clock not valid yet */
    uint32_t uptime_s;  /* seconds since that boot */
    uint8_t  code;      /* EV_* */
    uint8_t  level;     /* EVL_* */
    char     text[EVLOG_TEXT_LEN];
} evlog_entry_t;

/* app_main, right after NVS init: adopt the noinit ring if intact, else the NVS copy, else
 * start empty; then journal this boot. */
void evlog_init(const char *reset_reason, uint32_t crash_count, bool coredump);

/* Append one event (printf-style, cut to EVLOG_TEXT_LEN-1). Also goes to the serial log. */
void evlog(uint8_t code, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void evlog_warn(uint8_t code, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void evlog_err(uint8_t code, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* Oldest-first access. */
int  evlog_count(void);
bool evlog_get(int idx, evlog_entry_t *out);
const char *evlog_code_str(uint8_t code);
const char *evlog_level_str(uint8_t level);

/* "11-21 06:30:02 usb: attached HIGH" - or "+000012s" when the entry predates a valid clock. */
bool evlog_format(int idx, char *buf, size_t cap);

/* Print the newest last_n entries (0 = all) to the console. */
void evlog_dump(int last_n);

/* Called (outside the journal's lock, in the appending task) for every entry; the hub keeps them
 * all in its per-display log, so the record survives a power cut and a full ring. */
void evlog_set_forward(void (*fn)(const evlog_entry_t *e));

#ifdef __cplusplus
}
#endif
