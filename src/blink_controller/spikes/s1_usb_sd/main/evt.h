/* Event journal: USB bus events, SCSI commands, sense data, Wi-Fi changes and operator
 * marks, each with a microsecond timestamp. Printed as "E," lines that the PC-side
 * analyser (spikes/tools/trace_analyze.py) reads next to the SD trace's "T," lines. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EVT_KIND_LEN 8
#define EVT_TEXT_LEN 60

typedef struct {
    uint32_t seq;
    int64_t t_us;
    char kind[EVT_KIND_LEN];
    char text[EVT_TEXT_LEN];
} evt_rec_t;

void evt_init(void);

/* Safe from any task, not from an ISR. `kind` is a short tag: USB, SCSI, SENSE, MARK, ... */
void evt_log(const char *kind, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* Number of events stored since boot; also the sequence number the next event will get. */
uint32_t evt_next_seq(void);

/* Copy event `seq` into `out`. False when it has been overwritten or does not exist yet. */
bool evt_get(uint32_t seq, evt_rec_t *out);

/* One "E,<seq>,<ms>,<kind>,<text>" line. */
void evt_print(const evt_rec_t *rec);

/* Print the newest `last_n` events (0 = everything still in the ring). */
void evt_dump(int last_n);

#ifdef __cplusplus
}
#endif
