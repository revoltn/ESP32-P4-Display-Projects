/* The card transaction wrapper (technical approach 3.6, "Seeing what the SM2 does").
 * SPDX-License-Identifier: MIT
 *
 * Every command to the card, from esp_tinyusb and from this firmware, goes through
 * card->host.do_transaction. sd_gate replaces that pointer. For each command it asks
 * blink_core's write gate (bc_gate_check), which
 *   - lets the Sync Module's reads and writes through and notes each write in the journal
 *     (the idle timer and readiness rule 4 come from there);
 *   - refuses every write, erase or card-altering command that does not come from the USB
 *     storage I/O task: the second barrier behind the read-only FatFs disk driver.
 * Data commands report their result to the drive state machine (three errors in a row mean
 * "card failed").
 *
 * Ported from spikes/s1_usb_sd/main/sd_trace.c, which made the same decisions itself; here
 * the decisions are blink_core's (PC-tested) and the trace ring is left out. */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sd_protocol_types.h"

#include "bc_gate.h"
#include "bc_journal.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bc_gate_stats_t gate;            /* usb/device reads and writes, denied (must stay 0) */
    uint32_t io_err_timeout, io_err_crc, io_err_other;
    uint32_t data_cmds;
    uint32_t max_cmd_us;
    int64_t  last_host_write_ms;     /* -1 = none since boot */
} sd_gate_stats_t;

/* Allocate the journal (PSRAM) and set up the gate. Call once before the card is initialised. */
void sd_gate_init(void);

/* Put the wrapper in front of host->do_transaction. Call on the sdmmc_host_t that is about to
 * be passed to sdmmc_card_init() (it copies the host into the card). Idempotent. */
void sd_gate_wrap_host(sdmmc_host_t *host);

/* The card's addressing, after a successful init (SDSC cards use byte offsets). */
void sd_gate_set_byte_addressed(bool byte_addressed);

/* The task whose writes are host writes (esp_tinyusb's "msc_async_io", or "TinyUSB" in the
 * synchronous fallback build). NULL = none (USB stopped). */
void sd_gate_set_usb_task(TaskHandle_t task);

bc_journal_t *sd_gate_journal(void);
void sd_gate_get_stats(sd_gate_stats_t *out);

#ifdef __cplusplus
}
#endif
