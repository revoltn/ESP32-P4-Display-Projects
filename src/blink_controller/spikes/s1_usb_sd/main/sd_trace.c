/* Card transaction wrapper: trace ring, counters, idle timer, write gate. See sd_trace.h. */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "sd_protocol_defs.h"
#include "sdmmc_cmd.h"

#include "common.h"
#include "sd_trace.h"

#define SDT_RING_LEN 65536u /* power of two; 32 bytes each = 2 MB of PSRAM */

static const char *TAG = "sd_trace";

static sdt_rec_t *s_ring;
static uint32_t s_seq; /* records stored since boot (or since "trace clear") */
static bool s_record_all;
static sdt_stats_t s_st;

/* Recursive so that a task holding the bus (sd_trace_hold) can still talk to the card. */
static SemaphoreHandle_t s_lock;

static esp_err_t (*s_inner)(int slot, sdmmc_command_t *cmd);

static TaskHandle_t s_usb_tasks[2];
static TaskHandle_t s_excl_task;
/* The task whose previous command was CMD55: its next command is an application command.
 * Tracked per task because two tasks can interleave commands on the card. */
static TaskHandle_t s_app_cmd_task;

static const uint32_t s_gap_limit_ms[SDT_GAP_BUCKETS - 1] = {
    10, 100, 1000, 2000, 5000, 10000, 30000, 60000, 120000, 300000,
};
static const char *const s_gap_label[SDT_GAP_BUCKETS] = {
    "<10ms", "<100ms", "<1s", "<2s", "<5s", "<10s", "<30s", "<60s", "<120s", "<300s", ">=300s",
};

static inline bool is_usb_task(TaskHandle_t t)
{
    return t != NULL && (t == s_usb_tasks[0] || t == s_usb_tasks[1]);
}

static uint8_t classify(uint32_t op, bool acmd)
{
    switch (op) {
    case MMC_READ_BLOCK_SINGLE:
    case MMC_READ_BLOCK_MULTIPLE:
        return acmd ? 0 : SDT_F_READ;
    case MMC_WRITE_BLOCK_SINGLE:
    case MMC_WRITE_BLOCK_MULTIPLE:
        /* there is no ACMD24/25: treat as a write whatever came before */
        return SDT_F_WRITE;
    case MMC_ERASE:
        return SDT_F_ERASE;
    case SD_ERASE_GROUP_START:
    case SD_ERASE_GROUP_END:
    case MMC_ERASE_GROUP_START:
    case MMC_ERASE_GROUP_END:
        return acmd ? 0 : SDT_F_ERASE;
    case 26: /* PROGRAM_CID */
    case 27: /* PROGRAM_CSD */
    case 28: /* SET_WRITE_PROT */
    case 29: /* CLR_WRITE_PROT */
    case 42: /* LOCK_UNLOCK (ACMD42 is the harmless SET_CLR_CARD_DETECT) */
        return acmd ? 0 : SDT_F_PROTECT;
    default:
        return 0;
    }
}

static void stats_update(const sdt_rec_t *r, int64_t t_end_us)
{
    const bool host = (r->origin == SDT_ORIGIN_USB);

    if (r->flags & SDT_F_REJECTED) {
        s_st.gate_rejects++;
        return;
    }
    if (r->flags & SDT_F_READ) {
        s_st.reads++;
        s_st.read_blocks += r->blocks;
        s_st.read_us += r->dur_us;
        if (r->dur_us > s_st.max_read_us) {
            s_st.max_read_us = r->dur_us;
        }
        if (host) {
            s_st.host_reads++;
            s_st.host_read_blocks += r->blocks;
            s_st.last_host_read_us = t_end_us;
            if (s_st.first_host_read_us == 0) {
                s_st.first_host_read_us = r->t_us;
            }
        }
    } else if (r->flags & SDT_F_WRITE) {
        s_st.writes++;
        s_st.write_blocks += r->blocks;
        s_st.write_us += r->dur_us;
        if (r->dur_us > s_st.max_write_us) {
            s_st.max_write_us = r->dur_us;
        }
        if (host) {
            if (s_st.last_host_write_us != 0) {
                int64_t gap_ms = (r->t_us - s_st.last_host_write_us) / 1000;
                if (gap_ms < 0) {
                    gap_ms = 0;
                }
                int b = 0;
                while (b < SDT_GAP_BUCKETS - 1 && gap_ms >= s_gap_limit_ms[b]) {
                    b++;
                }
                s_st.gap_hist[b]++;
                if (gap_ms > s_st.max_gap_ms) {
                    s_st.max_gap_ms = (uint32_t)gap_ms;
                }
            }
            s_st.host_writes++;
            s_st.host_write_blocks += r->blocks;
            s_st.last_host_write_us = t_end_us;
            if (s_st.first_host_write_us == 0) {
                s_st.first_host_write_us = r->t_us;
            }
        } else if (r->origin == SDT_ORIGIN_TEST) {
            s_st.test_writes++;
            s_st.test_write_blocks += r->blocks;
        } else {
            s_st.app_writes++;
        }
    } else if (r->flags & (SDT_F_ERASE | SDT_F_PROTECT)) {
        s_st.erases++;
        if (r->origin == SDT_ORIGIN_APP) {
            s_st.app_writes++;
        }
    } else {
        s_st.other_cmds++;
        if (r->dur_us > s_st.max_other_us) {
            s_st.max_other_us = r->dur_us;
        }
    }

    if (r->err != 0) {
        if (r->flags & (SDT_F_READ | SDT_F_WRITE | SDT_F_ERASE)) {
            if (r->err == (ESP_ERR_TIMEOUT & 0xFFFF)) {
                s_st.io_err_timeout++;
            } else if (r->err == (ESP_ERR_INVALID_CRC & 0xFFFF)) {
                s_st.io_err_crc++;
            } else {
                s_st.io_err_other++;
            }
        } else {
            s_st.cmd_errors++;
        }
    }
}

/* The function installed as card->host.do_transaction. */
static esp_err_t traced_do_transaction(int slot, sdmmc_command_t *cmd)
{
    if (s_inner == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    const TaskHandle_t cur = xTaskGetCurrentTaskHandle();
    const uint32_t op = cmd->opcode;

    sdt_rec_t r = {
        .arg = cmd->arg,
        .opcode = (uint8_t)op,
        .blocks = (cmd->data != NULL) ? (uint32_t)((cmd->datalen + 511) / 512) : 0,
        .t_us = s1_now_us(),
    };

    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);

    const bool acmd = (s_app_cmd_task == cur);
    if (acmd) {
        s_app_cmd_task = NULL;
        r.flags |= SDT_F_ACMD;
    }
    r.flags |= classify(op, acmd);
    r.origin = is_usb_task(cur) ? SDT_ORIGIN_USB
               : (cur == s_excl_task ? SDT_ORIGIN_TEST : SDT_ORIGIN_APP);

    esp_err_t ret;
    if ((r.flags & SDT_F_MUTATING) && r.origin == SDT_ORIGIN_APP) {
        /* The write gate. Nothing in this firmware may change the card except the host
         * (through USB) and the explicit scratch-card test. */
        r.flags |= SDT_F_REJECTED;
        ret = ESP_ERR_NOT_ALLOWED;
        cmd->error = ESP_ERR_NOT_ALLOWED;
    } else {
        ret = s_inner(slot, cmd);
    }

    const int64_t t_end = s1_now_us();
    const esp_err_t err = (ret != ESP_OK) ? ret : cmd->error;
    r.dur_us = (uint32_t)(t_end - r.t_us);
    r.err = (uint16_t)(err & 0xFFFF);
    r.resp = cmd->response[0];
    if (err == ESP_OK && op == MMC_APP_CMD && !acmd) {
        s_app_cmd_task = cur;
    }

    stats_update(&r, t_end);

    if (s_ring != NULL && (s_record_all || r.flags != 0 || r.err != 0)) {
        r.seq = s_seq;
        s_ring[s_seq & (SDT_RING_LEN - 1)] = r;
        s_seq++;
    }
    xSemaphoreGiveRecursive(s_lock);

    if (r.flags & SDT_F_REJECTED) {
        ESP_LOGE(TAG, "WRITE GATE: refused CMD%u lba %" PRIu32 " (%" PRIu32 " blocks) from task \"%s\"",
                 (unsigned)op, cmd->arg, r.blocks, pcTaskGetName(cur));
    }
    return ret;
}

esp_err_t sd_trace_init(void)
{
    if (s_lock != NULL) {
        return ESP_OK;
    }
    s_lock = xSemaphoreCreateRecursiveMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    s_ring = heap_caps_calloc(SDT_RING_LEN, sizeof(sdt_rec_t), MALLOC_CAP_SPIRAM);
    if (s_ring == NULL) {
        ESP_LOGE(TAG, "no PSRAM for the trace ring: counters and the gate still work");
    }
    s_st.since_us = s1_now_us();
    return ESP_OK;
}

void sd_trace_wrap_host(sdmmc_host_t *host)
{
    if (host->do_transaction == traced_do_transaction) {
        return;
    }
    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    s_inner = host->do_transaction;
    s_app_cmd_task = NULL;
    xSemaphoreGiveRecursive(s_lock);
    host->do_transaction = traced_do_transaction;
}

/* ---------------------------------------------------------------- write gate */

void sd_trace_gate_set_usb_tasks(TaskHandle_t io_task, TaskHandle_t second_task)
{
    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    s_usb_tasks[0] = io_task;
    s_usb_tasks[1] = second_task;
    xSemaphoreGiveRecursive(s_lock);
}

esp_err_t sd_trace_gate_grant_exclusive(TaskHandle_t task)
{
    esp_err_t ret = ESP_OK;
    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    if (s_usb_tasks[0] != NULL || s_usb_tasks[1] != NULL) {
        ret = ESP_ERR_INVALID_STATE;
    } else {
        s_excl_task = task;
    }
    xSemaphoreGiveRecursive(s_lock);
    return ret;
}

void sd_trace_gate_revoke_exclusive(void)
{
    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    s_excl_task = NULL;
    xSemaphoreGiveRecursive(s_lock);
}

void sd_trace_gate_print(void)
{
    printf("write gate: host tasks ");
    if (s_usb_tasks[0] == NULL && s_usb_tasks[1] == NULL) {
        printf("(none: USB is not started)");
    }
    for (int i = 0; i < 2; i++) {
        if (s_usb_tasks[i] != NULL) {
            printf("\"%s\" ", pcTaskGetName(s_usb_tasks[i]));
        }
    }
    printf("; device-exclusive grant: %s\n",
           s_excl_task != NULL ? pcTaskGetName(s_excl_task) : "none");
    printf("  refused so far: %llu; accepted from other tasks (must be 0): %llu\n",
           (unsigned long long)s_st.gate_rejects, (unsigned long long)s_st.app_writes);
}

void sd_trace_hold(bool on)
{
    if (on) {
        xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    } else {
        xSemaphoreGiveRecursive(s_lock);
    }
}

/* ---------------------------------------------------------------- idle timer */

int64_t sd_trace_ms_since_host_write(void)
{
    const int64_t last = s_st.last_host_write_us;
    return last == 0 ? -1 : (s1_now_us() - last) / 1000;
}

void sd_trace_note_attach(void)
{
    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    s_st.first_host_read_us = 0;
    s_st.first_host_write_us = 0;
    xSemaphoreGiveRecursive(s_lock);
}

/* ---------------------------------------------------------------- output */

bool sd_trace_set_record_all(bool all)
{
    const bool prev = s_record_all;
    s_record_all = all;
    return prev;
}

bool sd_trace_get_record_all(void)
{
    return s_record_all;
}

uint32_t sd_trace_next_seq(void)
{
    return s_seq;
}

uint32_t sd_trace_copy(uint32_t seq, sdt_rec_t *out, uint32_t max, uint32_t *lost)
{
    uint32_t n = 0;
    uint32_t skipped = 0;
    if (s_ring == NULL) {
        if (lost != NULL) {
            *lost = 0;
        }
        return 0;
    }
    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    const uint32_t end = s_seq;
    if ((int32_t)(end - seq) < 0) {
        seq = end; /* the ring was cleared since the caller last looked */
    }
    if (end - seq > SDT_RING_LEN) {
        skipped = (end - SDT_RING_LEN) - seq;
        seq = end - SDT_RING_LEN;
    }
    while (n < max && seq != end) {
        out[n++] = s_ring[seq & (SDT_RING_LEN - 1)];
        seq++;
    }
    xSemaphoreGiveRecursive(s_lock);
    if (lost != NULL) {
        *lost = skipped;
    }
    return n;
}

const char *sd_trace_opcode_name(uint8_t opcode, bool acmd)
{
    if (acmd) {
        switch (opcode) {
        case 6:  return "ACMD6 bus width";
        case 13: return "ACMD13 SD status";
        case 22: return "ACMD22 written blocks";
        case 23: return "ACMD23 pre-erase";
        case 41: return "ACMD41 op cond";
        case 42: return "ACMD42 card detect";
        case 51: return "ACMD51 SCR";
        default: return "ACMD";
        }
    }
    switch (opcode) {
    case 0:  return "CMD0 go idle";
    case 1:  return "CMD1 MMC op cond";
    case 2:  return "CMD2 all send CID";
    case 3:  return "CMD3 relative addr";
    case 5:  return "CMD5 SDIO op cond";
    case 6:  return "CMD6 switch";
    case 7:  return "CMD7 select";
    case 8:  return "CMD8 if cond";
    case 9:  return "CMD9 CSD";
    case 12: return "CMD12 stop";
    case 13: return "CMD13 status";
    case 16: return "CMD16 block len";
    case 17: return "CMD17 read 1";
    case 18: return "CMD18 read n";
    case 24: return "CMD24 write 1";
    case 25: return "CMD25 write n";
    case 32: return "CMD32 erase start";
    case 33: return "CMD33 erase end";
    case 38: return "CMD38 ERASE";
    case 52: return "CMD52 SDIO direct";
    case 55: return "CMD55 app cmd";
    default: return "CMD";
    }
}

static char origin_char(uint8_t origin)
{
    return origin == SDT_ORIGIN_USB ? 'U' : (origin == SDT_ORIGIN_TEST ? 'T' : 'A');
}

void sd_trace_print_rec(const sdt_rec_t *r, bool csv)
{
    if (csv) {
        printf("T,%lu,%lld.%03d,%u,%lu,%lu,%lu,%x,%c,%x,%lx\n", (unsigned long)r->seq,
               S1_MS(r->t_us), S1_FRAC(r->t_us), r->opcode, (unsigned long)r->arg,
               (unsigned long)r->blocks, (unsigned long)r->dur_us, r->err, origin_char(r->origin),
               r->flags, (unsigned long)r->resp);
    } else {
        printf("%8lu %12lld.%03d  %-22s lba %10lu  n %5lu  %8lu us  %s%c%s", (unsigned long)r->seq,
               S1_MS(r->t_us), S1_FRAC(r->t_us),
               sd_trace_opcode_name(r->opcode, r->flags & SDT_F_ACMD), (unsigned long)r->arg,
               (unsigned long)r->blocks, (unsigned long)r->dur_us,
               (r->flags & SDT_F_REJECTED) ? "REFUSED " : "", origin_char(r->origin),
               r->err ? "" : "\n");
        if (r->err) {
            printf("  ERR 0x%x (%s) resp %08lx\n", r->err, esp_err_to_name(r->err),
                   (unsigned long)r->resp);
        }
    }
}

void sd_trace_dump(int last_n, bool csv)
{
    const uint32_t end = s_seq;
    const uint32_t have = end < SDT_RING_LEN ? end : SDT_RING_LEN;
    const uint32_t n = (last_n > 0 && (uint32_t)last_n < have) ? (uint32_t)last_n : have;
    uint32_t seq = end - n;

    if (csv) {
        printf("# T,seq,ms,opcode,lba,blocks,dur_us,err_hex,origin(U=usb A=app T=test),flags_hex,resp_hex\n");
    }
    printf("# trace records %lu..%lu (recording %s)\n", (unsigned long)seq, (unsigned long)end,
           s_record_all ? "every command" : "data, erase, refused and failed commands");

    sdt_rec_t batch[16];
    while (seq != end) {
        uint32_t lost = 0;
        uint32_t want = end - seq;
        uint32_t got = sd_trace_copy(seq, batch, want < 16 ? want : 16, &lost);
        if (lost != 0) {
            printf("# %lu records overwritten while dumping\n", (unsigned long)lost);
            seq += lost;
        }
        if (got == 0) {
            break;
        }
        for (uint32_t i = 0; i < got; i++) {
            sd_trace_print_rec(&batch[i], csv);
        }
        seq += got;
    }
    printf("# end of trace\n");
}

void sd_trace_clear(void)
{
    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    s_seq = 0;
    xSemaphoreGiveRecursive(s_lock);
}

void sd_trace_get_stats(sdt_stats_t *out)
{
    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    *out = s_st;
    xSemaphoreGiveRecursive(s_lock);
}

void sd_trace_reset_stats(void)
{
    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    memset(&s_st, 0, sizeof(s_st));
    s_st.since_us = s1_now_us();
    xSemaphoreGiveRecursive(s_lock);
}

static unsigned mbps_x100(uint64_t blocks, uint64_t us)
{
    /* MB/s x 100 over the time spent inside transactions. In floating point: the integer
     * form either truncated small rates to 0 or overflowed for a whole 64 GB card. */
    return us == 0 ? 0 : (unsigned)((double)blocks * 512.0 * 100.0 * 1e6 / ((double)us * 1048576.0));
}

void sd_trace_print_stats(void)
{
    sdt_stats_t s;
    sd_trace_get_stats(&s);
    const int64_t now = s1_now_us();

    printf("card statistics over the last %lld s\n", (long long)((now - s.since_us) / 1000000));
    printf("  reads : %llu commands, %llu blocks (%llu MB), host %llu / %llu blocks, max %lu us\n",
           (unsigned long long)s.reads, (unsigned long long)s.read_blocks,
           (unsigned long long)(s.read_blocks / 2048), (unsigned long long)s.host_reads,
           (unsigned long long)s.host_read_blocks, (unsigned long)s.max_read_us);
    printf("  writes: %llu commands, %llu blocks (%llu MB), host %llu / %llu blocks, test %llu, max %lu us\n",
           (unsigned long long)s.writes, (unsigned long long)s.write_blocks,
           (unsigned long long)(s.write_blocks / 2048), (unsigned long long)s.host_writes,
           (unsigned long long)s.host_write_blocks, (unsigned long long)s.test_writes,
           (unsigned long)s.max_write_us);
    unsigned r = mbps_x100(s.read_blocks, s.read_us);
    unsigned w = mbps_x100(s.write_blocks, s.write_us);
    printf("  rate inside transactions: read %u.%02u MB/s, write %u.%02u MB/s\n", r / 100, r % 100,
           w / 100, w % 100);
    printf("  erase/protect commands: %llu   other commands: %llu (max %lu us)\n",
           (unsigned long long)s.erases, (unsigned long long)s.other_cmds,
           (unsigned long)s.max_other_us);
    printf("  I/O ERRORS: timeout %llu, CRC %llu, other %llu   (other-command errors: %llu)\n",
           (unsigned long long)s.io_err_timeout, (unsigned long long)s.io_err_crc,
           (unsigned long long)s.io_err_other, (unsigned long long)s.cmd_errors);
    printf("  write gate: refused %llu, accepted from firmware tasks %llu (must be 0)\n",
           (unsigned long long)s.gate_rejects, (unsigned long long)s.app_writes);
    if (s.last_host_write_us != 0) {
        printf("  host write idle for %lld ms; last host read %lld ms ago\n",
               (long long)((now - s.last_host_write_us) / 1000),
               s.last_host_read_us ? (long long)((now - s.last_host_read_us) / 1000) : -1LL);
    } else {
        printf("  the host has not written yet; last host read %lld ms ago\n",
               s.last_host_read_us ? (long long)((now - s.last_host_read_us) / 1000) : -1LL);
    }
    printf("  gaps between host writes (max %lu ms):", (unsigned long)s.max_gap_ms);
    for (int i = 0; i < SDT_GAP_BUCKETS; i++) {
        printf(" %s=%lu", s_gap_label[i], (unsigned long)s.gap_hist[i]);
    }
    printf("\n");
}
