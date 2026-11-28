/*
 * bc_mkimage: build a raw disk image the way the Sync Module 2 lays out its drive.
 * SPDX-License-Identifier: MIT
 *
 * HOST TOOL ONLY. It partitions and formats with FatFs's f_mkfs and writes files through the
 * SM2 stand-in (sim/sm2sim.c). Nothing like it is, or may become, part of the firmware: the
 * display never formats a card (FR-USB-03).
 *
 *   bc_mkimage OUT.img [options]
 *     --size-mb N          image size (default 64)
 *     --fs exfat|fat32     filesystem (default exfat)
 *     --part-start LBA     first sector of the partition; 0 = no partition table (default 32)
 *     --au BYTES           cluster size (default 32768)
 *     --format-time T      "YYYY-MM-DD HH:MM:SS", the clock at format time; decides the serial
 *     --no-skeleton        do not create blink/, blink/.tmp/, blink_backup/
 *     --clip REL:SIZE[:KIND[:SEED]]
 *                          record a clip as the SM2 does (.tmp, then rename to blink/REL).
 *                          KIND: good (default), truncated, trailing, nomoov, zeros, fragmented
 *     --tmp SIZE           leave a recording in progress in blink/.tmp/
 *     --file PATH:SIZE     any file (volume-relative path), filled with a pattern
 *     --from-dir DIR       copy a folder tree into the volume root (for example the hub's fake
 *                          card from hub/tools/make_fake_card.py: DIR/blink/..., DIR/blink_backup/...)
 *     --demo               a standard set: both layouts, unusual names, one clip still
 *                          recording, one torn clip, a small file, a backup clip, a stray file
 *
 * Prints one line per clip written: "clip <crc32> <size> <path>".
 */
#if !defined(_MSC_VER) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L          /* opendir/stat under -std=c11 */
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_MSC_VER)
#include <io.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#endif

#include "bc_crc32.h"
#include "ff_port_host.h"
#include "mp4gen.h"
#include "simdisk.h"
#include "sm2sim.h"

static int usage(void)
{
    fprintf(stderr,
            "usage: bc_mkimage OUT.img [--size-mb N] [--fs exfat|fat32] [--part-start LBA] [--au BYTES]\n"
            "                  [--format-time \"YYYY-MM-DD HH:MM:SS\"] [--no-skeleton] [--demo]\n"
            "                  [--clip REL:SIZE[:KIND[:SEED]]]... [--tmp SIZE] [--file PATH:SIZE]...\n"
            "                  [--from-dir DIR]\n");
    return 2;
}

static bool kind_from(const char *s, mp4_kind_t *k)
{
    static const struct { const char *name; mp4_kind_t kind; } t[] = {
        { "good", MP4_GOOD }, { "truncated", MP4_TRUNCATED }, { "trailing", MP4_TRAILING_BYTES },
        { "nomoov", MP4_NO_MOOV }, { "zeros", MP4_ZEROS }, { "fragmented", MP4_FRAGMENTED },
        { "moovfirst", MP4_MOOV_FIRST },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        if (strcmp(s, t[i].name) == 0) {
            *k = t[i].kind;
            return true;
        }
    }
    return false;
}

static int record(sm2sim_t *s, const char *rel, uint32_t size, mp4_kind_t kind, uint32_t seed)
{
    uint8_t *data = mp4gen_make(size, seed, kind);
    if (data == NULL) {
        return -1;
    }
    int rc = sm2_record(s, rel, data, size);
    if (rc == 0) {
        printf("clip %08x %u blink/%s\n", (unsigned)bc_crc32_update(0, data, size), (unsigned)size, rel);
    } else {
        fprintf(stderr, "bc_mkimage: cannot record %s (FatFs error %d)\n", rel, rc);
    }
    free(data);
    return rc;
}

/* --clip REL:SIZE[:KIND[:SEED]] */
static int clip_arg(sm2sim_t *s, char *arg, uint32_t *seed)
{
    char *parts[4] = { 0 };
    int n = 0;
    char *p = arg;
    /* REL may not contain ':'; FAT names cannot. */
    while (n < 4 && p != NULL) {
        parts[n++] = p;
        p = strchr(p, ':');
        if (p != NULL) {
            *p++ = '\0';
        }
    }
    if (n < 2) {
        return -1;
    }
    mp4_kind_t kind = MP4_GOOD;
    if (n >= 3 && !kind_from(parts[2], &kind)) {
        fprintf(stderr, "bc_mkimage: unknown kind %s\n", parts[2]);
        return -1;
    }
    uint32_t sd = n >= 4 ? (uint32_t)strtoul(parts[3], NULL, 10) : ++*seed;
    return record(s, parts[0], (uint32_t)strtoul(parts[1], NULL, 10), kind, sd);
}

static int file_arg(sm2sim_t *s, char *arg)
{
    char *colon = strrchr(arg, ':');
    if (colon == NULL) {
        return -1;
    }
    *colon = '\0';
    uint32_t size = (uint32_t)strtoul(colon + 1, NULL, 10);
    uint8_t *data = (uint8_t *)malloc(size > 0 ? size : 1);
    if (data == NULL) {
        return -1;
    }
    for (uint32_t i = 0; i < size; i++) {
        data[i] = (uint8_t)(i * 7u);
    }
    char dir[300];
    snprintf(dir, sizeof(dir), "%s", arg);
    char *slash = strrchr(dir, '/');
    int rc = 0;
    if (slash != NULL) {
        *slash = '\0';
        rc = sm2_mkdir(s, dir);
    }
    if (rc == 0) {
        rc = sm2_write(s, arg, data, size);
    }
    free(data);
    return rc;
}

/* ---- --from-dir ------------------------------------------------------------------------ */

static int copy_file(sm2sim_t *s, const char *src, const char *rel)
{
    FILE *f = fopen(src, "rb");
    if (f == NULL) {
        return -1;
    }
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *data = (uint8_t *)malloc(len > 0 ? (size_t)len : 1);
    int rc = -1;
    if (data != NULL && fread(data, 1, (size_t)len, f) == (size_t)len) {
        rc = sm2_write(s, rel, data, (uint32_t)len);
        if (rc == 0) {
            printf("file %08x %ld %s\n", (unsigned)bc_crc32_update(0, data, (size_t)len), len, rel);
        }
    }
    free(data);
    fclose(f);
    return rc;
}

static int copy_tree(sm2sim_t *s, const char *src, const char *rel)
{
    char path[1024], sub[600];
    int rc = 0;
#if defined(_MSC_VER)
    struct _finddata_t fd;
    snprintf(path, sizeof(path), "%s/*", src);
    intptr_t h = _findfirst(path, &fd);
    if (h == -1) {
        return -1;
    }
    do {
        if (strcmp(fd.name, ".") == 0 || strcmp(fd.name, "..") == 0) {
            continue;
        }
        snprintf(path, sizeof(path), "%s/%s", src, fd.name);
        snprintf(sub, sizeof(sub), "%s%s%s", rel, rel[0] ? "/" : "", fd.name);
        if (fd.attrib & _A_SUBDIR) {
            rc = sm2_mkdir(s, sub);
            if (rc == 0) {
                rc = copy_tree(s, path, sub);
            }
        } else {
            rc = copy_file(s, path, sub);
        }
    } while (rc == 0 && _findnext(h, &fd) == 0);
    _findclose(h);
#else
    DIR *d = opendir(src);
    struct dirent *e;
    if (d == NULL) {
        return -1;
    }
    while (rc == 0 && (e = readdir(d)) != NULL) {
        struct stat st;
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
            continue;
        }
        snprintf(path, sizeof(path), "%s/%s", src, e->d_name);
        snprintf(sub, sizeof(sub), "%s%s%s", rel, rel[0] ? "/" : "", e->d_name);
        if (stat(path, &st) != 0) {
            rc = -1;
        } else if (S_ISDIR(st.st_mode)) {
            rc = sm2_mkdir(s, sub);
            if (rc == 0) {
                rc = copy_tree(s, path, sub);
            }
        } else {
            rc = copy_file(s, path, sub);
        }
    }
    closedir(d);
#endif
    return rc;
}

/* ---- --demo ---------------------------------------------------------------------------- */

static int demo(sm2sim_t *s)
{
    static const struct { const char *rel; uint32_t size; mp4_kind_t kind; } clips[] = {
        /* six complete clips, both layouts, unusual names */
        { "26-04/26-04-27/23-59-58_front_door_001.mp4", 1500000, MP4_GOOD },
        { "26-04/26-04-28/04-38-40_garage_001.mp4", 300000, MP4_GOOD },
        { "26-04/26-04-28/04-38-40_garage_002.mp4", 310000, MP4_MOOV_FIRST },
        { "26-04/26-04-28/06-00-00_G\xC3\xA4rten Haus #2_001.mp4", 650000, MP4_GOOD },
        { "26-04/28-05-00-00_FrontDoor_123456.mp4", 420000, MP4_FRAGMENTED },
        { "26-03/31-23-00-00_Back_7.mp4", 200000, MP4_GOOD },
        /* torn (boxes do not tile) and too small: never ready */
        { "26-04/26-04-28/07-00-00_garage_001.mp4", 250000, MP4_TRUNCATED },
        { "26-04/26-04-28/08-00-00_garage_001.mp4", 4000, MP4_GOOD },
    };
    uint32_t seed = 100;
    for (size_t i = 0; i < sizeof(clips) / sizeof(clips[0]); i++) {
        if (record(s, clips[i].rel, clips[i].size, clips[i].kind, ++seed) != 0) {
            return -1;
        }
    }
    /* A clip still being recorded, a daily backup clip, and a stray file. */
    char tmp[48];
    uint8_t *data = mp4gen_make(180000, 7, MP4_NO_MOOV);
    if (data == NULL || sm2_record_begin(s, data, 180000, tmp, sizeof(tmp)) != 0) {
        free(data);
        return -1;
    }
    free(data);
    data = mp4gen_make(150000, 8, MP4_GOOD);
    int rc = data != NULL ? sm2_mkdir(s, "blink_backup/26-04/26-04-28") : -1;
    if (rc == 0) {
        rc = sm2_write(s, "blink_backup/26-04/26-04-28/03-00-00_garage_001.mp4", data, 150000);
    }
    free(data);
    if (rc == 0) {
        rc = sm2_write(s, "blink/26-04/26-04-28/notes.txt", "not a clip", 10);
    }
    return rc;
}

int main(int argc, char **argv)
{
    const char *out = NULL;
    uint32_t size_mb = 64;
    sm2_format_t fmt;
    uint32_t seed = 0;

    sm2_format_default(&fmt);
    fmt.au_bytes = 32768;

    /* First pass: the image and format options. */
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        bool has = i + 1 < argc;
        if (strcmp(a, "--size-mb") == 0 && has) {
            size_mb = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(a, "--fs") == 0 && has) {
            const char *v = argv[++i];
            if (strcmp(v, "exfat") == 0) {
                fmt.fs = SM2_FS_EXFAT;
            } else if (strcmp(v, "fat32") == 0) {
                fmt.fs = SM2_FS_FAT32;
                if (fmt.au_bytes == 32768) {
                    fmt.au_bytes = 512;     /* FAT32 needs 65525+ clusters */
                }
            } else {
                return usage();
            }
        } else if (strcmp(a, "--part-start") == 0 && has) {
            fmt.part_start = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(a, "--au") == 0 && has) {
            fmt.au_bytes = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(a, "--format-time") == 0 && has) {
            unsigned y, mo, d, h, mi, sec;
            if (sscanf(argv[++i], "%u-%u-%u %u:%u:%u", &y, &mo, &d, &h, &mi, &sec) != 6) {
                return usage();
            }
            fmt.fattime = ff_port_fattime(y, mo, d, h, mi, sec);
        } else if (strcmp(a, "--no-skeleton") == 0) {
            fmt.skeleton = false;
        } else if (a[0] == '-' && a[1] == '-') {
            if (strcmp(a, "--demo") != 0) {
                i++;                         /* content options take one value; second pass */
            }
        } else if (out == NULL) {
            out = a;
        } else {
            return usage();
        }
    }
    if (out == NULL || size_mb < 8 || size_mb > 4096) {
        return usage();
    }

    simdisk_t *disk = simdisk_create(size_mb * 2048u);
    sm2sim_t sm2;
    if (disk == NULL || sm2_attach(&sm2, disk) != 0) {
        fprintf(stderr, "bc_mkimage: out of memory\n");
        return 1;
    }
    int rc = sm2_format(&sm2, &fmt);
    if (rc != 0) {
        fprintf(stderr, "bc_mkimage: format failed (FatFs error %d)\n", rc);
        return 1;
    }

    /* Second pass: the content, in the order given. */
    for (int i = 1; i < argc && rc == 0; i++) {
        const char *a = argv[i];
        bool has = i + 1 < argc;
        if (strcmp(a, "--clip") == 0 && has) {
            rc = clip_arg(&sm2, argv[++i], &seed);
        } else if (strcmp(a, "--file") == 0 && has) {
            rc = file_arg(&sm2, argv[++i]);
        } else if (strcmp(a, "--tmp") == 0 && has) {
            char tmp[48];
            uint32_t size = (uint32_t)strtoul(argv[++i], NULL, 10);
            uint8_t *data = mp4gen_make(size, ++seed, MP4_NO_MOOV);
            rc = data != NULL ? sm2_record_begin(&sm2, data, size, tmp, sizeof(tmp)) : -1;
            free(data);
        } else if (strcmp(a, "--from-dir") == 0 && has) {
            rc = copy_tree(&sm2, argv[++i], "");
        } else if (strcmp(a, "--demo") == 0) {
            rc = demo(&sm2);
        } else if (a[0] == '-' && a[1] == '-' && strcmp(a, "--no-skeleton") != 0) {
            i++;
        }
    }
    if (rc != 0) {
        fprintf(stderr, "bc_mkimage: writing the content failed (%d)\n", rc);
        return 1;
    }
    sm2_unmount(&sm2);
    if (simdisk_save(disk, out) != 0) {
        fprintf(stderr, "bc_mkimage: cannot write %s\n", out);
        return 1;
    }
    fprintf(stderr, "bc_mkimage: %s: %u MiB, %s, partition at %u, %u-byte clusters\n", out, (unsigned)size_mb,
            fmt.fs == SM2_FS_EXFAT ? "exFAT" : "FAT32", (unsigned)fmt.part_start, (unsigned)fmt.au_bytes);
    sm2_detach(&sm2);
    simdisk_free(disk);
    return 0;
}
