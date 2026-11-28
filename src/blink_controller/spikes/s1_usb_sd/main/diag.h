/* Heap and task statistics, and the boot journal that tells an ordered reboot from one
 * esp_hosted (or a crash) forced. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Read the journal the previous run left in .noinit RAM, print what ended it, start this
 * run's journal. Call first thing in app_main. */
void diag_boot(void);

/* True when the previous run ended in a panic or a watchdog: autorun is skipped then, so a
 * crashing boot script cannot loop for ever. */
bool diag_last_boot_crashed(void);

/* Restarts that nobody typed "reboot" for, since power-on. */
uint32_t diag_unexpected_restarts(void);

/* "reboot" command: mark the restart as ordered, then restart. */
void diag_reboot(void) __attribute__((noreturn));

void diag_print_heap(void);
void diag_print_tasks(void);
void diag_print_boot(void);

#ifdef __cplusplus
}
#endif
