/*
 * PC test bed: a simulated SD card with a host-side write cache.
 * SPDX-License-Identifier: MIT
 *
 * Two views of the same card:
 *
 *   card   what is physically on the card. This is all the device can read.
 *   cache  what the USB host (the simulated Sync Module) believes it has
 *          written: the card plus writes it has not flushed yet.
 *
 * With write_through off, host writes stay in the cache until a test flushes
 * them, all at once or selectively. That is how the torn states of a live
 * volume are produced: a directory entry on the card whose file data has not
 * arrived, a rename that is visible before the last data block, and so on.
 *
 * Every write that reaches the card is announced to a bc_gate_t as a write
 * from the USB task, in chunks of at most chunk_sectors, exactly as the SD
 * transaction wrapper would see it on the device. The gate feeds the journal.
 */
#ifndef SIMDISK_H
#define SIMDISK_H

#include <stdbool.h>
#include <stdint.h>

#include "bc_blkdev.h"
#include "bc_gate.h"

typedef struct simdisk {
    uint32_t  sectors;
    uint8_t  *card;
    uint8_t  *cache;
    uint8_t  *dirty;              /* one byte per sector: in cache, not yet on the card */
    uint32_t  dirty_count;
    bool      write_through;      /* default true: host writes hit the card at once */
    uint32_t  chunk_sectors;      /* default 16 (8 KiB, CONFIG_TINYUSB_MSC_BUFSIZE) */

    bc_gate_t *gate;              /* may be NULL */
    const bc_ms_t *clock;         /* virtual time for the announcements; may be NULL */

    /* statistics */
    uint64_t  card_sectors_written;
    uint32_t  card_write_cmds;
    uint32_t  gate_denied;        /* host writes the gate refused: must stay 0 */
    uint32_t  dev_read_calls;
    uint64_t  dev_sectors_read;

    /* fault injection and hooks for the device's reads */
    uint32_t  dev_fail_from;      /* 0 = never; else device read number N and later fail */
    void    (*dev_read_hook)(void *ctx, uint32_t call_no, uint32_t lba, uint32_t count);
    void     *dev_read_hook_ctx;

    bc_blkdev_t blkdev;           /* the device's read-only view of the card */
} simdisk_t;

/* Returns NULL if memory is short. The card starts as all zeros. */
simdisk_t *simdisk_create(uint32_t sectors);
void       simdisk_free(simdisk_t *d);

/* Announce card writes to this gate, timed by this clock. */
void simdisk_set_gate(simdisk_t *d, bc_gate_t *gate, const bc_ms_t *clock);

/* The host's side. 0 = success. */
int simdisk_host_read(simdisk_t *d, uint32_t lba, uint32_t count, void *buf);
int simdisk_host_write(simdisk_t *d, uint32_t lba, uint32_t count, const void *buf);

/* Let cached writes reach the card. */
void simdisk_flush_all(simdisk_t *d);
void simdisk_flush_range(simdisk_t *d, uint32_t lba, uint32_t count);
/* Everything except the given runs: "the metadata got there, the data did not". */
void simdisk_flush_except(simdisk_t *d, const bc_extent_t *ext, unsigned n);
/* At most max_sectors of the dirty sectors inside the given runs, lowest first. */
void simdisk_flush_part(simdisk_t *d, const bc_extent_t *ext, unsigned n, uint32_t max_sectors);

/* Write straight to the card and the cache, bypassing gate and journal (for
 * preparing an image: "this was on the card before we looked"). */
void simdisk_poke(simdisk_t *d, uint32_t lba, uint32_t count, const void *buf);

/* CRC-32 of the whole card image: unchanged means nothing wrote to it. */
uint32_t simdisk_card_crc(const simdisk_t *d);

/* The device's block device (read only). */
const bc_blkdev_t *simdisk_blkdev(simdisk_t *d);

/* Save the card image to a file / load one. 0 = success. */
int simdisk_save(const simdisk_t *d, const char *path);

#endif /* SIMDISK_H */
