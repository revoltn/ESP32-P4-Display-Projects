/*
 * blink_core: the crash counter behind safe mode.
 * SPDX-License-Identifier: MIT
 *
 * Design 3.5: after three crashes in a row the display starts in safe mode
 * (SD card, USB drive, display, Wi-Fi and the diagnostics page only). A crash
 * is a reset by panic, watchdog or brownout. Any other reset (power-on, an
 * ordered restart, the flashing tool) starts the count again, and so does a run
 * that stays up for BC_BOOT_STABLE_MS.
 *
 * The application maps ESP-IDF's esp_reset_reason_t onto bc_reset_t (same
 * order of meaning), keeps the count in NVS, and calls these pure functions.
 */
#ifndef BC_BOOT_H
#define BC_BOOT_H

#include "bc_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Crashes in a row that switch safe mode on. */
#define BC_SAFE_MODE_CRASHES 3u

/* Uptime after which the run counts as stable and the counter is cleared. Long
 * enough that a crash in the hub link (registration, first upload) is still
 * "in a row"; bedside_clock uses 30 s, which a crash after Wi-Fi comes up
 * would outlive. */
#define BC_BOOT_STABLE_MS 120000u

typedef enum {
    BC_RST_UNKNOWN = 0,
    BC_RST_POWERON,
    BC_RST_EXT,
    BC_RST_SW,              /* esp_restart(): ordered restarts, esp_hosted's own restart */
    BC_RST_PANIC,
    BC_RST_INT_WDT,
    BC_RST_TASK_WDT,
    BC_RST_WDT,
    BC_RST_DEEPSLEEP,
    BC_RST_BROWNOUT,
    BC_RST_SDIO,
    BC_RST_USB,             /* USB-Serial/JTAG reset: a flashing tool or monitor */
    BC_RST_JTAG,
    BC_RST_EFUSE,
    BC_RST_PWR_GLITCH,
    BC_RST_CPU_LOCKUP
} bc_reset_t;

/* A crash for the purposes of the counter. */
bool bc_boot_abnormal(bc_reset_t r);

/* The count to store for this boot. */
uint32_t bc_boot_next_crash_count(uint32_t prev, bc_reset_t r);

bool bc_boot_safe_mode(uint32_t crash_count);

/* True once a run with a non-zero count has been up long enough to clear it. */
bool bc_boot_should_clear(uint32_t crash_count, bc_ms_t uptime_ms);

/* Short name for POST /device/register's reset_reason: "power_on", "panic", ... */
const char *bc_reset_name(bc_reset_t r);

#ifdef __cplusplus
}
#endif

#endif /* BC_BOOT_H */
