/* OTA readiness (technical approach 3.11). Downloading an update is not part of milestone M1;
 * the partition table already has two app slots and rollback is enabled, so an image that
 * arrives by OTA later must prove itself: it is marked good once the USB drive is up and one
 * hub heartbeat has gone out, otherwise the bootloader rolls back at the next reset.
 * SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Log the running slot and its state. app_main. */
void ota_boot_check(void);
/* Mark the running image valid if it is still pending verification (on the worker: the
 * otadata write is a flash write). */
void ota_mark_good_async(void);
/* "ota_0 (valid)" and the like, for the diagnostics. */
const char *ota_running_str(void);

#ifdef __cplusplus
}
#endif
