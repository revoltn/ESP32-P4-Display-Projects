/* Boot steps 5-7 (technical approach 3.5), run on the worker after app_main has done 1-4.
 * SPDX-License-Identifier: MIT
 *
 * Pattern from src/bedside_clock/main/boot_seq.c (staged start on the worker; safe mode after
 * repeated crashes keeps only what must work). */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

void boot_seq_start(bool safe_mode);

#ifdef __cplusplus
}
#endif
