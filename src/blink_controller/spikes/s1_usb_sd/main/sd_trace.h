/* The card transaction wrapper of technical approach 3.6 ("Seeing what the SM2 does").
 *
 * Every command to the card, from esp_tinyusb and from this firmware, goes through
 * card->host.do_transaction. This module replaces that pointer and gets the opcode, block
 * address, length, duration and result of each command. It keeps:
 *   - a trace ring (PSRAM), dumped as text or CSV;
 *   - counters, latency maxima and a histogram of the gaps between host writes;
 *   - the time of the last host write (the idle timer);
 *   - the write gate: a write, erase or protection command is passed to the card only when
 *     it comes from the USB storage I/O task, or from the one task that holds the
 *     "device exclusive" grant (the scratch-card test). Everything else is refused with
 *     ESP_ERR_NOT_ALLOWED before it reaches the bus.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sd_protocol_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* sdt_rec_t.flags */
#define SDT_F_ACMD     0x01 /* application command (the one that follows CMD55) */
#define SDT_F_REJECTED 0x02 /* stopped by the write gate, never sent to the card */
#define SDT_F_WRITE    0x04 /* CMD24 / CMD25 */
#define SDT_F_READ     0x08 /* CMD17 / CMD18 */
#define SDT_F_ERASE    0x10 /* CMD32 / CMD33 / CMD35 / CMD36 / CMD38 */
#define SDT_F_PROTECT  0x20 /* CMD26-29, CMD42: program CID/CSD, write protect, lock */
#define SDT_F_MUTATING (SDT_F_WRITE | SDT_F_ERASE | SDT_F_PROTECT)

typedef enum {
    SDT_ORIGIN_USB = 0, /* the esp_tinyusb storage I/O task */
    SDT_ORIGIN_APP = 1, /* any other task of this firmware */
    SDT_ORIGIN_TEST = 2, /* the task holding the device-exclusive grant */
} sdt_origin_t;

typedef struct {
    uint32_t seq;
    uint32_t arg;    /* command argument: the block address for data commands */
    int64_t t_us;    /* when the command was issued (includes waiting for the bus lock) */
    uint32_t dur_us; /* until do_transaction returned */
    uint32_t blocks; /* data length in 512-byte blocks, 0 for commands without data */
    uint32_t resp;   /* R1 response word */
    uint16_t err;    /* low 16 bits of the esp_err_t, 0 = OK */
    uint8_t opcode;
    uint8_t flags;   /* SDT_F_* */
    uint8_t origin;  /* sdt_origin_t */
    uint8_t reserved[3];
} sdt_rec_t;

#define SDT_GAP_BUCKETS 11

typedef struct {
    int64_t since_us; /* when the counters were last reset */
    /* by kind; "host" = origin USB */
    uint64_t reads, read_blocks, host_reads, host_read_blocks;
    uint64_t writes, write_blocks, host_writes, host_write_blocks;
    uint64_t test_writes, test_write_blocks;
    uint64_t app_writes; /* accepted mutating commands from neither USB nor the test: must stay 0 */
    uint64_t erases, other_cmds;
    uint64_t gate_rejects;
    /* failures of read / write / erase commands: the number the pass criteria talk about */
    uint64_t io_err_timeout, io_err_crc, io_err_other;
    /* failures of other commands; card probing during init produces a few by design */
    uint64_t cmd_errors;
    uint64_t read_us, write_us;
    uint32_t max_read_us, max_write_us, max_other_us;
    int64_t last_host_write_us, last_host_read_us; /* 0 = none yet */
    int64_t first_host_read_us, first_host_write_us; /* since sd_trace_note_attach() */
    uint32_t gap_hist[SDT_GAP_BUCKETS]; /* gaps between consecutive host writes */
    uint32_t max_gap_ms;
} sdt_stats_t;

/* Allocate the ring. Call once, before any card is initialised. */
esp_err_t sd_trace_init(void);

/* Put the wrapper in front of host->do_transaction. Call on the sdmmc_host_t that is about
 * to be passed to sdmmc_card_init(), so the init commands are traced too. */
void sd_trace_wrap_host(sdmmc_host_t *host);

/* ---- write gate ---- */

/* The tasks whose writes are host writes. Either may be NULL. */
void sd_trace_gate_set_usb_tasks(TaskHandle_t io_task, TaskHandle_t second_task);
/* "Device exclusive": let `task` write. Refused (ESP_ERR_INVALID_STATE) while USB tasks are
 * registered. */
esp_err_t sd_trace_gate_grant_exclusive(TaskHandle_t task);
void sd_trace_gate_revoke_exclusive(void);
void sd_trace_gate_print(void);

/* Block new card transactions until released. Used around operations that reprogram the
 * shared SDMMC controller's clock (the Wi-Fi coprocessor's link coming up). */
void sd_trace_hold(bool on);

/* ---- idle timer ---- */

/* Milliseconds since the last host write, or -1 when the host has not written yet. */
int64_t sd_trace_ms_since_host_write(void);
/* Start "first read / first write after attach" afresh. */
void sd_trace_note_attach(void);

/* ---- output ---- */

/* true: record every command (status polls, init commands). false: data and erase
 * commands, rejected commands and failed commands only. Returns the previous setting. */
bool sd_trace_set_record_all(bool all);
bool sd_trace_get_record_all(void);

uint32_t sd_trace_next_seq(void);
/* Copy up to `max` records starting at `seq`. Returns the count copied; *lost is set to the
 * number of records before `seq` + count that were overwritten. */
uint32_t sd_trace_copy(uint32_t seq, sdt_rec_t *out, uint32_t max, uint32_t *lost);
void sd_trace_print_rec(const sdt_rec_t *rec, bool csv);
/* Newest `last_n` records (0 = everything in the ring). */
void sd_trace_dump(int last_n, bool csv);
void sd_trace_clear(void);

void sd_trace_get_stats(sdt_stats_t *out);
void sd_trace_print_stats(void);
void sd_trace_reset_stats(void);

const char *sd_trace_opcode_name(uint8_t opcode, bool acmd);

#ifdef __cplusplus
}
#endif
