/*
 * bc_scan: run blink_core's clip scan over a raw disk image and print what would be uploaded.
 * SPDX-License-Identifier: MIT
 *
 * Linked against FatFs built with FF_FS_READONLY=1: this program has no way to write to the
 * image, and the image file is opened read-only as well. Point it at an image made by
 * bc_mkimage, or at a copy of a card the Sync Module formatted (dd if=/dev/sdX of=card.img).
 *
 *   bc_scan IMAGE [--settle-ms N] [--cursor YYMMDD] [--backup] [--no-crc] [--query]
 *                 [--expect-ready N] [--expect-quarantined N]
 *
 * --backup walks blink_backup/ as well, as the display does when the hub's
 * system.card.archive_backup_folder is on (default: off, as the hub's default).
 *
 * The image does not change while it is scanned, so two scans settle_ms apart (default 10000,
 * on a virtual clock) stand in for the device's two sightings; a clip that is stable but not a
 * whole MP4 is reported as pending ("not a whole MP4"), not quarantined, because the 10-minute
 * quarantine needs real time to pass. The "would upload" list is newest first, with the CRC-32
 * that goes into X-Clip-Crc32. --query prints the body of the first POST /clips/query.
 * Exit status: 0 ok, 1 an expectation failed or the image could not be scanned, 2 usage.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bc_fatfs_idf.h"
#include "blink_core.h"
#include "imgfile.h"

#define MAX_CLIPS 4096

static int usage(void)
{
    fprintf(stderr,
            "usage: bc_scan IMAGE [--settle-ms N] [--cursor YYMMDD] [--backup] [--no-crc] [--query]\n"
            "               [--expect-ready N] [--expect-quarantined N]\n");
    return 2;
}

static void print_volume(const bc_volume_t *v)
{
    char serial[9];
    bc_volume_serial_str(v->vbr.serial, serial);
    printf("volume: %s, partition table %s", bc_fs_type_str(v->vbr.fs_type), bc_pt_scheme_str(v->scheme));
    if (v->scheme == BC_PT_MBR) {
        printf(" (entry %d, type 0x%02X)", v->part_index, v->part_index >= 0 ? v->mbr[v->part_index].type : 0);
    }
    printf(", start sector %u, %u sectors\n", (unsigned)v->part_start, (unsigned)v->part_sectors);
    if (v->vbr.fs_type != BC_FS_NONE) {
        printf("        serial %s (X-Volume), cluster %u bytes, %u clusters\n", serial,
               (unsigned)(v->vbr.sectors_per_cluster * BC_SECTOR_SIZE), (unsigned)v->vbr.cluster_count);
    }
}

int main(int argc, char **argv)
{
    const char *image = NULL;
    uint32_t settle = 10000;
    uint32_t cursor = 0;
    bool crc = true, query = false, backup = false;
    long expect_ready = -1, expect_quar = -1;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        bool has = i + 1 < argc;
        if (strcmp(a, "--settle-ms") == 0 && has) {
            settle = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(a, "--cursor") == 0 && has) {
            cursor = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(a, "--no-crc") == 0) {
            crc = false;
        } else if (strcmp(a, "--backup") == 0) {
            backup = true;
        } else if (strcmp(a, "--query") == 0) {
            query = true;
        } else if (strcmp(a, "--expect-ready") == 0 && has) {
            expect_ready = strtol(argv[++i], NULL, 10);
        } else if (strcmp(a, "--expect-quarantined") == 0 && has) {
            expect_quar = strtol(argv[++i], NULL, 10);
        } else if (a[0] != '-' && image == NULL) {
            image = a;
        } else {
            return usage();
        }
    }
    if (image == NULL) {
        return usage();
    }

    imgfile_t img;
    if (imgfile_open(&img, image) != 0) {
        fprintf(stderr, "bc_scan: cannot open %s\n", image);
        return 1;
    }
    static bc_fatvol_t scanvol, readvol;
    bc_clip_t *clips = (bc_clip_t *)calloc(MAX_CLIPS, sizeof(bc_clip_t));
    static bc_sealed_day_t sealed[400];
    static bc_cliptab_t tab;
    bc_scan_t *scan = (bc_scan_t *)calloc(1, sizeof(bc_scan_t));
    bc_scan_result_t res;
    if (clips == NULL || scan == NULL || bc_fatfs_idf_attach(&scanvol, &img.dev) != BC_OK ||
        bc_fatfs_idf_attach(&readvol, &img.dev) != BC_OK) {
        fprintf(stderr, "bc_scan: out of memory\n");
        return 1;
    }
    bc_cliptab_init(&tab, clips, MAX_CLIPS, sealed, 400, NULL);
    bc_scan_cfg_t cfg;
    bc_scan_cfg_default(&cfg);
    cfg.ready.stable_ms = settle;
    cfg.archive_backup = backup;
    bc_scan_init(scan, bc_fatvol_fs(&scanvol), &tab, NULL, &cfg);

    /* A cursor applies only to the volume it was made for: take the volume from a first probe. */
    if (cursor != 0) {
        bc_volume_t v;
        if (bc_volume_probe(&img.dev, &v) == BC_OK && v.vbr.fs_type != BC_FS_NONE) {
            bc_cliptab_reset(&tab, &v, cursor);
        }
    }

    printf("image: %s, %llu bytes\n", image, (unsigned long long)img.bytes);
    bc_scan_run(scan, 1, &res);
    print_volume(&res.vol);
    if (res.status != BC_OK) {
        printf("scan: %s (%s)\n", bc_err_str(res.status),
               bc_scan_end_kind(&res) == BC_SCAN_END_UNSUPPORTED ? "the display would wait for Blink to format the drive"
                                                                  : "the display would try again");
        return 1;
    }
    bc_scan_run(scan, 1 + (bc_ms_t)settle, &res);
    if (res.status != BC_OK) {
        printf("second scan: %s\n", bc_err_str(res.status));
        return 1;
    }
    printf("scan: %u month folder(s), %u day(s), %u clip(s); ignored %u, skipped folders %u, names too long %u\n",
           (unsigned)res.months, (unsigned)res.days, (unsigned)res.clips, (unsigned)res.ignored,
           (unsigned)res.skipped_dirs, (unsigned)res.long_names);
    if (res.backup_on) {
        printf("      blink_backup/: %s, %u clip(s) of the above\n", res.backup_found ? "walked" : "not on the card",
               (unsigned)res.backup_clips);
    } else {
        printf("      blink_backup/: not walked (--backup to include it)\n");
    }
    printf("      %u read call(s), %u sector(s) read, writes asked of the disk driver: %u\n",
           (unsigned)scanvol.stats.read_calls, (unsigned)scanvol.stats.sectors_read,
           (unsigned)scanvol.stats.write_attempts);

    printf("\nclips:\n");
    for (uint32_t i = 0; i < tab.capacity; i++) {
        bc_clip_t c;
        char path[BC_PATH_MAX];
        if (!bc_cliptab_get(&tab, i, &c) || bc_clip_path(&c, path, sizeof(path)) == 0) {
            continue;
        }
        printf("  %-6s %-11s %10llu  %-30s %s\n", bc_sm2_root_tag((bc_root_t)c.root),
               bc_clip_state_str((bc_clip_state_t)c.state), (unsigned long long)c.size,
               c.state == BC_CLIP_READY ? "" : bc_why_str((bc_why_t)c.why), path);
    }

    /* Newest first, as the upload queue takes them. */
    printf("\nwould upload (newest first):\n");
    bc_query_item_t *items = (bc_query_item_t *)calloc(MAX_CLIPS, sizeof(bc_query_item_t));
    unsigned n = items != NULL ? bc_upload_query_batch(&tab, items, MAX_CLIPS) : 0;
    uint8_t *buf = (uint8_t *)malloc(65536);
    int rc = 0;
    for (unsigned k = 0; k < n; k++) {
        uint32_t c32 = 0;
        if (crc && buf != NULL) {
            /* The same path the uploader takes: its own volume object, size and extents
             * checked against what the scan validated. */
            bc_upload_job_t job;
            bc_clip_t c;
            bc_clip_reader_t rd;
            memset(&job, 0, sizeof(job));
            if (bc_cliptab_get(&tab, items[k].slot, &c)) {
                job.slot = items[k].slot;
                job.gen = c.gen;
                job.size = c.size;
                job.start_cluster = c.start_cluster;
                job.n_ext = c.n_ext;
                job.ext_bounding = (c.flags & BC_CLIP_F_EXT_BOUNDING) != 0;
                memcpy(job.ext, c.ext, sizeof(job.ext));
                snprintf(job.path, sizeof(job.path), "%s", items[k].path);
            }
            bc_err_t err = bc_clip_reader_open(&rd, bc_fatvol_fs(&readvol), NULL, &job);
            if (err == BC_OK) {
                err = bc_clip_reader_crc32(&rd, buf, 65536, &c32);
                bc_clip_reader_close(&rd);
            }
            if (err != BC_OK) {
                printf("  %10llu  read failed: %s  %s\n", (unsigned long long)items[k].size, bc_err_str(err),
                       items[k].path);
                rc = 1;
                continue;
            }
            printf("  %10llu  crc32 %08x  %s\n", (unsigned long long)items[k].size, (unsigned)c32, items[k].path);
        } else {
            printf("  %10llu  %s\n", (unsigned long long)items[k].size, items[k].path);
        }
    }
    if (n == 0) {
        printf("  (nothing)\n");
    }
    if (query && n > 0) {
        char serial[9];
        size_t cap = (size_t)BC_QUERY_BATCH_MAX * (BC_PATH_MAX * 6 + 40) + 64;
        char *body = (char *)malloc(cap);
        bc_volume_serial_str(res.vol.vbr.serial, serial);
        unsigned m = n < BC_QUERY_BATCH_MAX ? n : BC_QUERY_BATCH_MAX;
        if (body != NULL && bc_upload_query_json(serial, items, m, body, cap) > 0) {
            printf("\nPOST /api/v1/clips/query\n%s\n", body);
        }
        free(body);
    }

    bc_clip_counts_t counts = res.counts;
    printf("\nsummary: %u ready, %u pending, %u too small, %u quarantined; cursor would be %06u\n",
           (unsigned)counts.ready, (unsigned)counts.pending, (unsigned)counts.small,
           (unsigned)counts.quarantined, (unsigned)res.cursor_day);
    if (scanvol.stats.write_attempts != 0 || readvol.stats.write_attempts != 0) {
        printf("ERROR: a write was asked of the disk driver\n");
        rc = 1;
    }
    if (expect_ready >= 0 && (long)counts.ready != expect_ready) {
        printf("EXPECTED %ld ready, found %u\n", expect_ready, (unsigned)counts.ready);
        rc = 1;
    }
    if (expect_quar >= 0 && (long)counts.quarantined != expect_quar) {
        printf("EXPECTED %ld quarantined, found %u\n", expect_quar, (unsigned)counts.quarantined);
        rc = 1;
    }
    bc_fatfs_idf_detach(&readvol);
    bc_fatfs_idf_detach(&scanvol);
    imgfile_close(&img);
    free(buf);
    free(items);
    free(scan);
    free(clips);
    return rc;
}
