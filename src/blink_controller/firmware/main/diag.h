/* Console diagnostics: memory and tasks.
 * Provenance: diag_print_heap/diag_print_tasks copied from spikes/s1_usb_sd/main/diag.c (MIT,
 * same author). The spike's boot journal is replaced by the crash counter and evlog. */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

void diag_print_heap(void);
void diag_print_tasks(void);

#ifdef __cplusplus
}
#endif
