/*
 * PC tests: the fixture shared by the scenario, reader and end-to-end tests.
 * SPDX-License-Identifier: MIT
 *
 *   simdisk  the card. Host writes pass the write gate (as the SD transaction wrapper on the
 *            device), which feeds the journal, timed by the rig's virtual clock.
 *   sm2      the Sync Module stand-in with its own read-write FatFs volume on the card.
 *   device   blink_core: two read-only FatFs volumes bound through the ESP-IDF glue
 *            (bc_fatfs_idf_attach), one for the scan and one for the clip reader, a clip table,
 *            the journal and the scan context.
 */
#ifndef RIG_H
#define RIG_H

#include "bc_fatfs_idf.h"
#include "blink_core.h"
#include "mp4gen.h"
#include "simdisk.h"
#include "sm2sim.h"

#define RIG_CLIPS   256
#define RIG_SEALED  64
#define RIG_JOURNAL 512

typedef struct {
    simdisk_t   *disk;
    sm2sim_t     sm2;
    bc_ms_t      now;
    bc_jentry_t  jring[RIG_JOURNAL];
    bc_journal_t journal;
    bc_gate_t    gate;
    bc_fatvol_t  scanvol;
    bc_fatvol_t  readvol;
    bc_clip_t    clips[RIG_CLIPS];
    bc_sealed_day_t sealed[RIG_SEALED];
    bc_cliptab_t tab;
    bc_scan_t    scan;
    bc_scan_result_t res;
} rig_t;

/* The default card: 64 MiB, exFAT, partition at sector 32, 32 KiB clusters, skeleton. */
void rig_format_default(sm2_format_t *f);

/* A new rig. fmt NULL: the card stays blank (all zeros). NULL if anything failed. */
rig_t *rig_new(uint32_t sectors, const sm2_format_t *fmt);
void   rig_free(rig_t *r);

/* Run one scan at r->now (after advancing the clock by advance_ms). Returns res.status. */
bc_err_t rig_scan(rig_t *r, bc_ms_t advance_ms);

/* Record a clip the SM2's way (.tmp, then rename into blink/<rel>). Content from mp4gen. */
int rig_record(rig_t *r, const char *rel, uint32_t size, mp4_kind_t kind, uint32_t seed);

/* Write a clip of the daily backup: blink_backup/<rel>, folders created on the way, written in
 * place (how the module writes a backup is not known; this is the harder case for the readiness
 * rule). The same size and seed as a rig_record() give the same bytes. */
int rig_backup(rig_t *r, const char *rel, uint32_t size, mp4_kind_t kind, uint32_t seed);

/* State of a clip in the table by its volume-relative path; BC_CLIP_FREE if not there. */
bc_clip_state_t rig_state(rig_t *r, const char *path);
bool rig_clip(rig_t *r, const char *path, bc_clip_t *out);

/* CRC-32 of what mp4gen makes for these parameters. */
uint32_t rig_expected_crc(uint32_t size, uint32_t seed, mp4_kind_t kind);

/* The device's read-only view of the card wrote nothing: FatFs asked the disk driver for no
 * write, and the gate refused nothing. */
bool rig_device_clean(const rig_t *r);

#endif /* RIG_H */
