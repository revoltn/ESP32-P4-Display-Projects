/*
 * blink_core: the write gate.
 * SPDX-License-Identifier: MIT
 */
#include <string.h>

#include "bc_gate.h"

bc_sd_class_t bc_sd_classify(const bc_sd_cmd_t *cmd, bool after_app_prefix)
{
    if (after_app_prefix) {
        /* Application commands (ACMD6, 13, 22, 23, 41, 42, 51) move no user data. */
        return BC_SD_OTHER;
    }
    switch (cmd->opcode) {
    case 17: case 18: return BC_SD_READ;
    case 24: case 25: return BC_SD_WRITE;
    case 32:          return BC_SD_ERASE_START;
    case 33:          return BC_SD_ERASE_END;
    case 38:          return BC_SD_ERASE;
    case 55:          return BC_SD_APP_PREFIX;
    case 27:          /* PROGRAM_CSD */
    case 28:          /* SET_WRITE_PROT */
    case 29:          /* CLR_WRITE_PROT */
    case 42:          /* LOCK_UNLOCK, which can force-erase the card */
        return BC_SD_ALTER;
    case 56:          /* GEN_CMD: a write when data goes to the card */
        return cmd->data_to_card ? BC_SD_ALTER : BC_SD_OTHER;
    default:
        return BC_SD_OTHER;
    }
}

void bc_gate_init(bc_gate_t *g, bc_journal_t *journal, bool byte_addressed, const bc_lock_t *lock)
{
    memset(g, 0, sizeof(*g));
    g->journal = journal;
    g->byte_addressed = byte_addressed;
    if (lock != NULL) {
        g->lock = *lock;
    }
}

static uint32_t to_lba(const bc_gate_t *g, uint32_t arg)
{
    return g->byte_addressed ? arg / BC_SECTOR_SIZE : arg;
}

static bc_gate_verdict_t deny(bc_gate_t *g, const bc_sd_cmd_t *cmd, bc_origin_t origin)
{
    g->stats.denied++;
    g->stats.last_denied_opcode = cmd->opcode;
    g->stats.last_denied_origin = (uint8_t)origin;
    return BC_GATE_DENY;
}

bc_gate_verdict_t bc_gate_check(bc_gate_t *g, const bc_sd_cmd_t *cmd, bc_origin_t origin, bc_ms_t now)
{
    unsigned o = origin == BC_ORIGIN_USB ? 0u : 1u;
    bc_gate_verdict_t verdict = BC_GATE_ALLOW;
    bool note = false;
    uint32_t note_lba = 0, note_count = 0;

    bc_lock(&g->lock);

    bc_sd_class_t cls = bc_sd_classify(cmd, g->app_next[o]);
    g->app_next[o] = (cls == BC_SD_APP_PREFIX);

    bool modifies = (cls == BC_SD_WRITE || cls == BC_SD_ERASE_START || cls == BC_SD_ERASE_END ||
                     cls == BC_SD_ERASE);

    if (cls == BC_SD_ALTER) {
        /* Nothing in this system has a reason to send these, whoever asks. */
        verdict = deny(g, cmd, origin);
    } else if (cls == BC_SD_READ) {
        if (o == 0) {
            g->stats.usb_reads++;
        } else {
            g->stats.device_reads++;
        }
    } else if (modifies && o == 0) {
#if BC_CARD_WRITE
        if (g->exclusive) {
            /* USB is detached while the device holds the card. A host write
             * here would be a bug; keep it away from the volume being edited. */
            verdict = deny(g, cmd, origin);
        } else
#endif
        if (cls == BC_SD_WRITE) {
            g->stats.usb_writes++;
            note = true;
            note_lba = to_lba(g, cmd->arg);
            note_count = cmd->blocks != 0 ? cmd->blocks : 1;
        } else if (cls == BC_SD_ERASE_START) {
            g->erase_start[o] = to_lba(g, cmd->arg);
            g->erase_start_ok[o] = true;
        } else if (cls == BC_SD_ERASE_END) {
            g->erase_end[o] = to_lba(g, cmd->arg);
            g->erase_end_ok[o] = true;
        } else {                                    /* BC_SD_ERASE */
            g->stats.usb_erases++;
            note = true;
            if (g->erase_start_ok[o] && g->erase_end_ok[o] && g->erase_end[o] >= g->erase_start[o]) {
                note_lba = g->erase_start[o];
                note_count = g->erase_end[o] - g->erase_start[o];
                note_count = note_count == 0xFFFFFFFFu ? note_count : note_count + 1;
            } else {
                note_lba = 0;                       /* range unknown: assume the whole card */
                note_count = 0xFFFFFFFFu;
            }
            g->erase_start_ok[o] = false;
            g->erase_end_ok[o] = false;
        }
    } else if (modifies) {
#if BC_CARD_WRITE
        if (g->exclusive) {
            if (cls == BC_SD_WRITE || cls == BC_SD_ERASE) {
                g->stats.device_writes++;
            }
        } else
#endif
        {
            verdict = deny(g, cmd, origin);
        }
    }

    bc_unlock(&g->lock);

    /* The journal has its own lock; note the write outside ours. Noting before
     * the card executes it means a running scan sees the change at once. */
    if (note && g->journal != NULL) {
        bc_journal_note_write(g->journal, note_lba, note_count, now);
    }
    return verdict;
}

void bc_gate_get_stats(const bc_gate_t *g, bc_gate_stats_t *out)
{
    bc_lock(&g->lock);
    *out = g->stats;
    bc_unlock(&g->lock);
}

#if BC_CARD_WRITE
void bc_gate_set_exclusive(bc_gate_t *g, bool exclusive)
{
    bc_lock(&g->lock);
    g->exclusive = exclusive;
    bc_unlock(&g->lock);
}
#endif
