/* Raw card tests: sequential read, pattern verify, and the destructive write-verify of
 * spike S1 ("10 GB write-verify on a scratch card").
 *
 * The write-verify test is the ONLY code in this firmware that writes to the card. It
 * holds the trace wrapper's device-exclusive grant while it runs, and it cannot start
 * while the USB drive is started.
 */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "sdmmc_cmd.h"

#include "common.h"
#include "evt.h"
#include "sd_card.h"
#include "sd_test.h"
#include "sd_trace.h"
#include "usb_drive.h"

#define TEST_SEED        0x51D5CA4Du
#define TEST_COUNTDOWN_S 8
#define PROGRESS_US      (5 * 1000000LL)

static volatile bool s_running;
static volatile bool s_stop;
static sd_test_args_t s_args;

/* One 512-byte sector of the pattern: its own address, the seed, then an xorshift32
 * stream. A sector written to the wrong place, or read from it, never verifies. */
static void pattern_sector(uint8_t *p, uint32_t lba)
{
    uint32_t *w = (uint32_t *)p;
    uint32_t x = (lba * 2654435761u) ^ TEST_SEED;
    if (x == 0) {
        x = 0x9E3779B9u;
    }
    w[0] = lba;
    w[1] = TEST_SEED;
    for (int i = 2; i < 128; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        w[i] = x;
    }
}

static void pattern_fill(uint8_t *buf, uint32_t lba, uint32_t sectors)
{
    for (uint32_t i = 0; i < sectors; i++) {
        pattern_sector(buf + i * 512u, lba + i);
    }
}

typedef struct {
    uint64_t bytes;
    uint64_t io_errors;
    uint64_t bad_sectors;
    int64_t us;
    bool aborted;
} phase_result_t;

static void print_rate(const char *what, const phase_result_t *r, uint64_t total_bytes)
{
    const unsigned mbps100 = r->us > 0 ? (unsigned)(r->bytes * 100ULL / 1048576ULL * 1000000ULL / (uint64_t)r->us) : 0;
    printf("[sd test] %s: %llu / %llu MB, %u.%02u MB/s, I/O errors %llu, bad sectors %llu\n", what,
           (unsigned long long)(r->bytes / 1048576ULL), (unsigned long long)(total_bytes / 1048576ULL),
           mbps100 / 100, mbps100 % 100, (unsigned long long)r->io_errors,
           (unsigned long long)r->bad_sectors);
}

/* phase: 'w' write the pattern, 'v' read and compare, 'r' read only */
static phase_result_t run_phase(char phase, sdmmc_card_t *card, uint8_t *buf, uint8_t *expect,
                                uint32_t first_lba, uint32_t total_sectors, uint32_t chunk_sectors)
{
    phase_result_t res = { 0 };
    const char *name = phase == 'w' ? "write" : (phase == 'v' ? "verify" : "read");
    const int64_t t0 = s1_now_us();
    int64_t next_report = t0 + PROGRESS_US;
    unsigned shown = 0;

    for (uint32_t done = 0; done < total_sectors && !s_stop;) {
        const uint32_t n = (total_sectors - done < chunk_sectors) ? total_sectors - done : chunk_sectors;
        const uint32_t lba = first_lba + done;
        esp_err_t err;

        if (phase == 'w') {
            pattern_fill(buf, lba, n);
            err = sdmmc_write_sectors(card, buf, lba, n);
        } else {
            err = sdmmc_read_sectors(card, buf, lba, n);
        }
        if (err != ESP_OK) {
            res.io_errors++;
            if (shown < 10) {
                shown++;
                printf("[sd test] %s error at sector %lu (+%lu): %s (0x%x)\n", name, (unsigned long)lba,
                       (unsigned long)n, esp_err_to_name(err), err);
            }
            if (res.io_errors >= 100) {
                printf("[sd test] 100 I/O errors: giving up on this phase\n");
                res.aborted = true;
                break;
            }
        } else if (phase == 'v') {
            pattern_fill(expect, lba, n);
            if (memcmp(buf, expect, (size_t)n * 512u) != 0) {
                for (uint32_t s = 0; s < n; s++) {
                    const uint8_t *a = buf + s * 512u;
                    const uint8_t *b = expect + s * 512u;
                    if (memcmp(a, b, 512) == 0) {
                        continue;
                    }
                    res.bad_sectors++;
                    if (shown < 10) {
                        shown++;
                        int off = 0;
                        while (off < 511 && a[off] == b[off]) {
                            off++;
                        }
                        printf("[sd test] MISMATCH sector %lu byte %d: read %02x, expected %02x "
                               "(sector header says lba %lu)\n",
                               (unsigned long)(lba + s), off, a[off], b[off],
                               (unsigned long)((const uint32_t *)a)[0]);
                    }
                }
            }
        }
        done += n;
        res.bytes = (uint64_t)done * 512u;

        const int64_t now = s1_now_us();
        if (now >= next_report) {
            next_report = now + PROGRESS_US;
            res.us = now - t0;
            print_rate(name, &res, (uint64_t)total_sectors * 512u);
        }
    }
    res.us = s1_now_us() - t0;
    if (s_stop) {
        res.aborted = true;
    }
    return res;
}

static void test_task(void *arg)
{
    (void)arg;
    const sd_test_args_t a = s_args;
    sdmmc_card_t *card = backing_card();
    const uint64_t cap = backing_sectors();
    uint64_t first = (uint64_t)a.start_mb * 2048u;
    uint64_t total = (uint64_t)a.megabytes * 2048u;
    const uint32_t chunk_sectors = a.chunk_kb * 2u;
    uint8_t *buf = NULL;
    uint8_t *expect = NULL;
    bool granted = false;

    if (card == NULL || first >= cap) {
        printf("[sd test] nothing to test: no backing store, or the start is beyond its end\n");
        goto out;
    }
    if (first + total > cap) {
        total = cap - first;
        printf("[sd test] range clipped to the end of the %s: %llu MB\n", backing_name(),
               (unsigned long long)(total / 2048u));
    }
    buf = heap_caps_aligned_calloc(128, 1, (size_t)chunk_sectors * 512u, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    expect = heap_caps_malloc((size_t)chunk_sectors * 512u, MALLOC_CAP_SPIRAM);
    if (buf == NULL || expect == NULL) {
        printf("[sd test] out of memory for %lu KB buffers\n", (unsigned long)a.chunk_kb);
        goto out;
    }

    if (a.mode == SD_TEST_WRITE_VERIFY) {
        printf("\n[sd test] *** DESTRUCTIVE: sectors %llu..%llu of the %s (\"%s\", %llu MB) WILL BE OVERWRITTEN ***\n"
               "[sd test] starting in %d s. Type \"sd stop\" to cancel.\n",
               (unsigned long long)first, (unsigned long long)(first + total - 1), backing_name(),
               card->cid.name, (unsigned long long)(cap / 2048u), TEST_COUNTDOWN_S);
        for (int i = 0; i < TEST_COUNTDOWN_S * 10 && !s_stop; i++) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        if (s_stop) {
            printf("[sd test] cancelled before anything was written\n");
            goto out;
        }
        if (usb_drive_started()) {
            printf("[sd test] refused: the USB drive was started meanwhile\n");
            goto out;
        }
        if (sd_trace_gate_grant_exclusive(xTaskGetCurrentTaskHandle()) != ESP_OK) {
            printf("[sd test] refused: the write gate is held by USB\n");
            goto out;
        }
        granted = true;
        evt_log("SD", "writetest start lba %llu +%llu", (unsigned long long)first, (unsigned long long)total);
    }

    sd_trace_reset_stats();
    printf("[sd test] %s, %llu MB from sector %llu, %lu KB per command\n",
           a.mode == SD_TEST_READ ? "read" : (a.mode == SD_TEST_VERIFY ? "verify" : "write + verify"),
           (unsigned long long)(total / 2048u), (unsigned long long)first, (unsigned long)a.chunk_kb);

    phase_result_t w = { 0 };
    phase_result_t v = { 0 };
    if (a.mode == SD_TEST_WRITE_VERIFY) {
        w = run_phase('w', card, buf, expect, (uint32_t)first, (uint32_t)total, chunk_sectors);
        print_rate("write DONE", &w, total * 512u);
        /* the grant is only needed while writing */
        sd_trace_gate_revoke_exclusive();
        granted = false;
    }
    if (!s_stop && !w.aborted) {
        const char phase = (a.mode == SD_TEST_READ) ? 'r' : 'v';
        v = run_phase(phase, card, buf, expect, (uint32_t)first, (uint32_t)total, chunk_sectors);
        print_rate(phase == 'r' ? "read DONE" : "verify DONE", &v, total * 512u);
    }

    const bool complete = !s_stop && !w.aborted && !v.aborted;
    const bool pass = complete && w.io_errors == 0 && v.io_errors == 0 && v.bad_sectors == 0;
    printf("[sd test] RESULT: %s%s. write errors %llu, read errors %llu, bad sectors %llu\n",
           pass ? "PASS" : "FAIL", complete ? "" : " (stopped early)", (unsigned long long)w.io_errors,
           (unsigned long long)v.io_errors, (unsigned long long)v.bad_sectors);
    evt_log("SD", "test %s werr %llu rerr %llu bad %llu", pass ? "PASS" : "FAIL",
            (unsigned long long)w.io_errors, (unsigned long long)v.io_errors,
            (unsigned long long)v.bad_sectors);
    sd_trace_print_stats();

out:
    if (granted) {
        sd_trace_gate_revoke_exclusive();
    }
    free(buf);
    free(expect);
    s_running = false;
    vTaskDelete(NULL);
}

esp_err_t sd_test_start(const sd_test_args_t *args)
{
    if (s_running) {
        printf("a card test is already running (\"sd stop\" ends it)\n");
        return ESP_ERR_INVALID_STATE;
    }
    if (backing_card() == NULL) {
        printf("no backing store: \"sd init\" or \"ram on\" first\n");
        return ESP_ERR_INVALID_STATE;
    }
    if (args->megabytes == 0 || args->chunk_kb == 0 || args->chunk_kb > 128) {
        printf("megabytes must be > 0 and the chunk 1..128 KB\n");
        return ESP_ERR_INVALID_ARG;
    }
    if (args->mode == SD_TEST_WRITE_VERIFY && usb_drive_started()) {
        printf("REFUSED: the USB drive is started. A host may be using the card.\n"
               "Run \"usb stop\" (or reboot without starting USB) and try again.\n");
        return ESP_ERR_INVALID_STATE;
    }
    s_args = *args;
    s_stop = false;
    s_running = true;
    /* core 0, with everything else that takes the SDMMC lock (technical approach 3.11) */
    if (xTaskCreatePinnedToCore(test_task, "sd_test", 4096, NULL, 4, NULL, 0) != pdPASS) {
        s_running = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void sd_test_stop(void)
{
    s_stop = true;
}

bool sd_test_running(void)
{
    return s_running;
}
