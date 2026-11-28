/* LVGL health watch: an lv_timer heartbeat checked by an esp_timer that runs independently of
 * the LVGL task, plus an INFO-level trace of touch press/release events. A stall of 30 s asks
 * for a planned restart with a core dump, which waits for the Sync Module to be write-idle.
 *
 * Provenance: copied from src/bedside_clock/main/ui_watch.h (MIT, same author). Change: the
 * stall no longer aborts at once (a reset is a drive unplug for the Sync Module).
 * Call once under the display lock after the first screen exists. */
#pragma once

void ui_watch_start(void);
