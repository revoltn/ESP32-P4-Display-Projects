/*
 * blink_core: the write gate, the decision logic of the SD transaction wrapper.
 * SPDX-License-Identifier: MIT
 *
 * On the device, sd_card.c replaces card->host.do_transaction with a wrapper.
 * For every SD command the wrapper fills a bc_sd_cmd_t, says which task issued
 * it, and calls bc_gate_check(). If the answer is BC_GATE_DENY it returns an
 * error without touching the card. The gate
 *
 *   - lets the USB host's reads and writes through and notes each write in the
 *     journal (which also drives the idle timer);
 *   - refuses every write, erase or card-altering command that does not come
 *     from the USB I/O task (FR-USB-04: the second barrier behind the read-only
 *     disk driver);
 *   - only when built with BC_CARD_WRITE=1, lets the device write while it holds
 *     the card exclusively (the cleanup window, USB detached).
 *
 * Command numbers are from the SD Physical Layer Simplified Specification.
 */
#ifndef BC_GATE_H
#define BC_GATE_H

#include "bc_journal.h"
#include "bc_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BC_SD_OTHER = 0,     /* status, select, init and anything else that moves no user data */
    BC_SD_READ,          /* CMD17, CMD18 */
    BC_SD_WRITE,         /* CMD24, CMD25 */
    BC_SD_ERASE_START,   /* CMD32 */
    BC_SD_ERASE_END,     /* CMD33 */
    BC_SD_ERASE,         /* CMD38 */
    BC_SD_APP_PREFIX,    /* CMD55: the next command is an application command */
    BC_SD_ALTER          /* CMD27/28/29/42/56(write): change or lock the card. Never allowed. */
} bc_sd_class_t;

typedef struct {
    uint8_t  opcode;         /* command index, 0..63 (sdmmc_command_t.opcode) */
    uint32_t arg;            /* command argument */
    uint32_t blocks;         /* data length in 512-byte blocks, 0 if no data phase */
    bool     data_to_card;   /* data phase goes host -> card */
} bc_sd_cmd_t;

typedef enum {
    BC_ORIGIN_USB = 0,       /* the TinyUSB / MSC I/O task, acting for the Sync Module */
    BC_ORIGIN_DEVICE = 1     /* any other task: our own reader */
} bc_origin_t;

typedef enum { BC_GATE_ALLOW = 0, BC_GATE_DENY = 1 } bc_gate_verdict_t;

typedef struct {
    uint32_t usb_reads, usb_writes, usb_erases;
    uint32_t device_reads, device_writes;   /* device_writes stays 0 in the read-only build */
    uint32_t denied;                        /* refused commands: must stay 0 in normal running */
    uint8_t  last_denied_opcode;
    uint8_t  last_denied_origin;
} bc_gate_stats_t;

typedef struct {
    bc_journal_t   *journal;       /* may be NULL */
    bool            byte_addressed;/* standard-capacity card: arguments are byte offsets */
    bool            app_next[2];   /* per origin: previous command was CMD55 */
    bool            erase_start_ok[2], erase_end_ok[2];
    uint32_t        erase_start[2], erase_end[2];
#if BC_CARD_WRITE
    bool            exclusive;     /* the device holds the card; USB is detached */
#endif
    bc_gate_stats_t stats;
    bc_lock_t       lock;
} bc_gate_t;

/* Classify a command. after_app_prefix: the same origin's previous command was CMD55. */
bc_sd_class_t bc_sd_classify(const bc_sd_cmd_t *cmd, bool after_app_prefix);

/*
 * journal:        receives the host's writes; may be NULL.
 * byte_addressed: true for SDSC cards (not SDHC/SDXC), whose read/write
 *                 arguments are byte offsets, not block numbers.
 * lock:           hooks for a short critical section, or NULL.
 */
void bc_gate_init(bc_gate_t *g, bc_journal_t *journal, bool byte_addressed, const bc_lock_t *lock);

/* Decide one command. Call before passing it to the card. */
bc_gate_verdict_t bc_gate_check(bc_gate_t *g, const bc_sd_cmd_t *cmd, bc_origin_t origin, bc_ms_t now);

void bc_gate_get_stats(const bc_gate_t *g, bc_gate_stats_t *out);

#if BC_CARD_WRITE
/* Open or close the gate for the device's own writes. Only the drive state
 * machine's cleanup cycle calls this, with USB detached. */
void bc_gate_set_exclusive(bc_gate_t *g, bool exclusive);
#endif

#ifdef __cplusplus
}
#endif

#endif /* BC_GATE_H */
