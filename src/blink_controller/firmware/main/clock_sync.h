/* Wall clock and time zone.
 *
 * Provenance: adapted from src/bedside_clock/main/clock_sync.h (MIT, same author). The zone
 * comes from the hub (register answer and configuration: tz_posix) instead of a local
 * setting, and the hub's server_time seeds the clock before SNTP. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Create the TZ lock and apply tz_posix (NULL or "" = UTC); call once from app_main. */
void clock_sync_early_init(const char *tz_posix);

/* localtime_r guarded against a concurrent tzset(). */
void clock_sync_localtime(const time_t *t, struct tm *out);

/* Apply a POSIX TZ rule (the hub's tz_posix). No-op when unchanged. */
void clock_sync_set_tz(const char *tz_posix);
void clock_sync_get_tz(char *out, size_t cap);

/* The hub's clock (register answer, hello): set the wall clock when it is not valid yet or
 * more than 2 s away and SNTP has not synced it. */
void clock_sync_from_hub(uint64_t epoch_s);

/* Start SNTP (CONFIG_BLINK_SNTP_SERVER; nothing when empty). Idempotent. */
void clock_sync_start(void);

/* True when the wall clock is usable (RTC across a reset, the hub, or SNTP). */
bool clock_sync_time_valid(void);
bool clock_sync_is_synced(void);

#ifdef __cplusplus
}
#endif
