/*
 * blink_core: the crash counter behind safe mode.
 * SPDX-License-Identifier: MIT
 */
#include "bc_boot.h"

bool bc_boot_abnormal(bc_reset_t r)
{
    switch (r) {
    case BC_RST_PANIC:
    case BC_RST_INT_WDT:
    case BC_RST_TASK_WDT:
    case BC_RST_WDT:
    case BC_RST_BROWNOUT:
    case BC_RST_PWR_GLITCH:
    case BC_RST_CPU_LOCKUP:
        return true;
    default:
        return false;
    }
}

uint32_t bc_boot_next_crash_count(uint32_t prev, bc_reset_t r)
{
    if (!bc_boot_abnormal(r)) {
        return 0;
    }
    return prev < 0xFFFFu ? prev + 1u : prev;
}

bool bc_boot_safe_mode(uint32_t crash_count)
{
    return crash_count >= BC_SAFE_MODE_CRASHES;
}

bool bc_boot_should_clear(uint32_t crash_count, bc_ms_t uptime_ms)
{
    return crash_count != 0 && uptime_ms >= BC_BOOT_STABLE_MS;
}

const char *bc_reset_name(bc_reset_t r)
{
    switch (r) {
    case BC_RST_POWERON:    return "power_on";
    case BC_RST_EXT:        return "external";
    case BC_RST_SW:         return "software";
    case BC_RST_PANIC:      return "panic";
    case BC_RST_INT_WDT:    return "int_wdt";
    case BC_RST_TASK_WDT:   return "task_wdt";
    case BC_RST_WDT:        return "wdt";
    case BC_RST_DEEPSLEEP:  return "deep_sleep";
    case BC_RST_BROWNOUT:   return "brownout";
    case BC_RST_SDIO:       return "sdio";
    case BC_RST_USB:        return "usb";
    case BC_RST_JTAG:       return "jtag";
    case BC_RST_EFUSE:      return "efuse";
    case BC_RST_PWR_GLITCH: return "power_glitch";
    case BC_RST_CPU_LOCKUP: return "cpu_lockup";
    default:                return "unknown";
    }
}
