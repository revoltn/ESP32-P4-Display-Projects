/*
 * PC test bed: a simulated SD card with a host-side write cache.
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bc_crc32.h"
#include "simdisk.h"

#define SS BC_SECTOR_SIZE

static int dev_read(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    simdisk_t *d = (simdisk_t *)ctx;

    d->dev_read_calls++;
    if (d->dev_read_hook != NULL) {
        d->dev_read_hook(d->dev_read_hook_ctx, d->dev_read_calls, lba, count);
    }
    if (d->dev_fail_from != 0 && d->dev_read_calls >= d->dev_fail_from) {
        return -1;
    }
    if ((uint64_t)lba + count > d->sectors) {
        return -1;
    }
    d->dev_sectors_read += count;
    memcpy(buf, d->card + (size_t)lba * SS, (size_t)count * SS);
    return 0;
}

simdisk_t *simdisk_create(uint32_t sectors)
{
    simdisk_t *d = (simdisk_t *)calloc(1, sizeof(*d));
    if (d == NULL) {
        return NULL;
    }
    d->sectors = sectors;
    d->card = (uint8_t *)calloc(sectors, SS);
    d->cache = (uint8_t *)calloc(sectors, SS);
    d->dirty = (uint8_t *)calloc(sectors, 1);
    if (d->card == NULL || d->cache == NULL || d->dirty == NULL) {
        simdisk_free(d);
        return NULL;
    }
    d->write_through = true;
    d->chunk_sectors = 16;
    d->blkdev.ctx = d;
    d->blkdev.sector_count = sectors;
    d->blkdev.read = dev_read;
    return d;
}

void simdisk_free(simdisk_t *d)
{
    if (d != NULL) {
        free(d->card);
        free(d->cache);
        free(d->dirty);
        free(d);
    }
}

void simdisk_set_gate(simdisk_t *d, bc_gate_t *gate, const bc_ms_t *clock)
{
    d->gate = gate;
    d->clock = clock;
}

const bc_blkdev_t *simdisk_blkdev(simdisk_t *d)
{
    return &d->blkdev;
}

int simdisk_host_read(simdisk_t *d, uint32_t lba, uint32_t count, void *buf)
{
    if ((uint64_t)lba + count > d->sectors) {
        return -1;
    }
    memcpy(buf, d->cache + (size_t)lba * SS, (size_t)count * SS);
    return 0;
}

/* Put a run of cached sectors on the card, as one or more write commands. */
static void commit(simdisk_t *d, uint32_t lba, uint32_t count)
{
    while (count > 0) {
        uint32_t n = count < d->chunk_sectors ? count : d->chunk_sectors;
        bool allowed = true;
        if (d->gate != NULL) {
            bc_sd_cmd_t cmd;
            memset(&cmd, 0, sizeof(cmd));
            cmd.opcode = n == 1 ? 24 : 25;       /* WRITE_BLOCK / WRITE_MULTIPLE_BLOCK */
            cmd.arg = lba;
            cmd.blocks = n;
            cmd.data_to_card = true;
            bc_ms_t now = d->clock != NULL ? *d->clock : 0;
            allowed = bc_gate_check(d->gate, &cmd, BC_ORIGIN_USB, now) == BC_GATE_ALLOW;
        }
        if (allowed) {
            memcpy(d->card + (size_t)lba * SS, d->cache + (size_t)lba * SS, (size_t)n * SS);
            d->card_sectors_written += n;
            d->card_write_cmds++;
        } else {
            d->gate_denied++;
        }
        for (uint32_t i = 0; i < n; i++) {
            if (d->dirty[lba + i]) {
                d->dirty[lba + i] = 0;
                d->dirty_count--;
            }
        }
        lba += n;
        count -= n;
    }
}

int simdisk_host_write(simdisk_t *d, uint32_t lba, uint32_t count, const void *buf)
{
    if ((uint64_t)lba + count > d->sectors) {
        return -1;
    }
    memcpy(d->cache + (size_t)lba * SS, buf, (size_t)count * SS);
    if (d->write_through) {
        commit(d, lba, count);
    } else {
        for (uint32_t i = 0; i < count; i++) {
            if (!d->dirty[lba + i]) {
                d->dirty[lba + i] = 1;
                d->dirty_count++;
            }
        }
    }
    return 0;
}

static bool in_extents(uint32_t lba, const bc_extent_t *ext, unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        if (lba >= ext[i].lba && lba - ext[i].lba < ext[i].count) {
            return true;
        }
    }
    return false;
}

/* Flush dirty sectors for which keep() is false... selection by mode:
 * mode 0: all; 1: inside ext only; 2: outside ext only. */
static void flush_select(simdisk_t *d, int mode, const bc_extent_t *ext, unsigned n, uint32_t limit)
{
    uint32_t lba = 0;
    uint32_t done = 0;

    while (lba < d->sectors && d->dirty_count > 0 && done < limit) {
        bool pick = d->dirty[lba] != 0;
        if (pick && mode != 0) {
            bool inside = in_extents(lba, ext, n);
            pick = mode == 1 ? inside : !inside;
        }
        if (!pick) {
            lba++;
            continue;
        }
        uint32_t run = 1;
        while (lba + run < d->sectors && done + run < limit && d->dirty[lba + run]) {
            if (mode != 0) {
                bool inside = in_extents(lba + run, ext, n);
                if ((mode == 1) != inside) {
                    break;
                }
            }
            run++;
        }
        commit(d, lba, run);
        done += run;
        lba += run;
    }
}

void simdisk_flush_all(simdisk_t *d)
{
    flush_select(d, 0, NULL, 0, 0xFFFFFFFFu);
}

void simdisk_flush_range(simdisk_t *d, uint32_t lba, uint32_t count)
{
    bc_extent_t e;
    e.lba = lba;
    e.count = count;
    flush_select(d, 1, &e, 1, 0xFFFFFFFFu);
}

void simdisk_flush_except(simdisk_t *d, const bc_extent_t *ext, unsigned n)
{
    flush_select(d, 2, ext, n, 0xFFFFFFFFu);
}

void simdisk_flush_part(simdisk_t *d, const bc_extent_t *ext, unsigned n, uint32_t max_sectors)
{
    flush_select(d, 1, ext, n, max_sectors);
}

void simdisk_poke(simdisk_t *d, uint32_t lba, uint32_t count, const void *buf)
{
    if ((uint64_t)lba + count > d->sectors) {
        return;
    }
    memcpy(d->card + (size_t)lba * SS, buf, (size_t)count * SS);
    memcpy(d->cache + (size_t)lba * SS, buf, (size_t)count * SS);
}

uint32_t simdisk_card_crc(const simdisk_t *d)
{
    return bc_crc32_update(0, d->card, (size_t)d->sectors * SS);
}

int simdisk_save(const simdisk_t *d, const char *path)
{
    FILE *f = fopen(path, "wb");
    if (f == NULL) {
        return -1;
    }
    size_t total = (size_t)d->sectors * SS;
    size_t done = fwrite(d->card, 1, total, f);
    int rc = fclose(f);
    return (done == total && rc == 0) ? 0 : -1;
}
