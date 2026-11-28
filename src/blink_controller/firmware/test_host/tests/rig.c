/*
 * PC tests: the fixture shared by the scenario, reader and end-to-end tests.
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ff_port_host.h"
#include "rig.h"

void rig_format_default(sm2_format_t *f)
{
    sm2_format_default(f);
    f->au_bytes = 32768;
}

rig_t *rig_new(uint32_t sectors, const sm2_format_t *fmt)
{
    rig_t *r = (rig_t *)calloc(1, sizeof(*r));
    if (r == NULL) {
        return NULL;
    }
    r->now = 1000;
    r->disk = simdisk_create(sectors);
    if (r->disk == NULL) {
        free(r);
        return NULL;
    }
    bc_journal_init(&r->journal, r->jring, RIG_JOURNAL, NULL, r->now);
    bc_gate_init(&r->gate, &r->journal, false, NULL);
    simdisk_set_gate(r->disk, &r->gate, &r->now);

    if (sm2_attach(&r->sm2, r->disk) != 0) {
        rig_free(r);
        return NULL;
    }
    if (fmt != NULL && sm2_format(&r->sm2, fmt) != 0) {
        rig_free(r);
        return NULL;
    }
    if (bc_fatfs_idf_attach(&r->scanvol, simdisk_blkdev(r->disk)) != BC_OK ||
        bc_fatfs_idf_attach(&r->readvol, simdisk_blkdev(r->disk)) != BC_OK) {
        rig_free(r);
        return NULL;
    }
    bc_cliptab_init(&r->tab, r->clips, RIG_CLIPS, r->sealed, RIG_SEALED, NULL);
    bc_scan_init(&r->scan, bc_fatvol_fs(&r->scanvol), &r->tab, &r->journal, NULL);
    return r;
}

void rig_free(rig_t *r)
{
    if (r == NULL) {
        return;
    }
    bc_fatfs_idf_detach(&r->readvol);
    bc_fatfs_idf_detach(&r->scanvol);
    sm2_detach(&r->sm2);
    simdisk_free(r->disk);
    free(r);
}

bc_err_t rig_scan(rig_t *r, bc_ms_t advance_ms)
{
    r->now += advance_ms;
    bc_scan_run(&r->scan, r->now, &r->res);
    return r->res.status;
}

int rig_record(rig_t *r, const char *rel, uint32_t size, mp4_kind_t kind, uint32_t seed)
{
    uint8_t *data = mp4gen_make(size, seed, kind);
    if (data == NULL) {
        return -1;
    }
    int rc = sm2_record(&r->sm2, rel, data, size);
    free(data);
    return rc;
}

int rig_backup(rig_t *r, const char *rel, uint32_t size, mp4_kind_t kind, uint32_t seed)
{
    char path[320], dir[320];
    snprintf(path, sizeof(path), "blink_backup/%s", rel);
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash != NULL) {
        *slash = '\0';
        int rc = sm2_mkdir(&r->sm2, dir);
        if (rc != 0) {
            return rc;
        }
    }
    uint8_t *data = mp4gen_make(size, seed, kind);
    if (data == NULL) {
        return -1;
    }
    int rc = sm2_write(&r->sm2, path, data, size);
    free(data);
    return rc;
}

bool rig_clip(rig_t *r, const char *path, bc_clip_t *out)
{
    return bc_cliptab_find_path(&r->tab, path, out);
}

bc_clip_state_t rig_state(rig_t *r, const char *path)
{
    bc_clip_t c;
    return bc_cliptab_find_path(&r->tab, path, &c) ? (bc_clip_state_t)c.state : BC_CLIP_FREE;
}

uint32_t rig_expected_crc(uint32_t size, uint32_t seed, mp4_kind_t kind)
{
    uint8_t *data = mp4gen_make(size, seed, kind);
    uint32_t crc = data != NULL ? bc_crc32_update(0, data, size) : 0;
    free(data);
    return crc;
}

bool rig_device_clean(const rig_t *r)
{
    bc_gate_stats_t st;
    bc_gate_get_stats(&r->gate, &st);
    return r->scanvol.stats.write_attempts == 0 && r->readvol.stats.write_attempts == 0 &&
           st.denied == 0 && st.device_writes == 0 && r->disk->gate_denied == 0;
}
