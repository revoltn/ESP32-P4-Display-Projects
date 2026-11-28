/*
 * PC tests: write journal, idle timer, write gate.
 * Compiled twice: read-only build (BC_CARD_WRITE=0) and with BC_CARD_WRITE=1.
 * SPDX-License-Identifier: MIT
 */
#include <string.h>

#include "bctest.h"
#include "blink_core.h"

/* ---- journal -------------------------------------------------------------- */

static void journal_empty(void)
{
    bc_jentry_t ring[8];
    bc_journal_t j;
    bc_extent_t all = { 0, 0xFFFFFFFFu };
    bc_ms_t t = 0;

    bc_journal_init(&j, ring, 8, NULL, 1000);
    CHECK_EQ(bc_journal_mark(&j), 0);
    CHECK(!bc_journal_any_since(&j, 0));
    CHECK_EQ(bc_journal_written_since(&j, 0, &all, 1), BC_J_CLEAN);
    CHECK(!bc_journal_last_write(&j, &t));
    /* No write yet: idle counts from the start. */
    CHECK_EQ(bc_journal_idle_ms(&j, 4000), 3000);
    CHECK_EQ(bc_journal_idle_ms(&j, 500), 0);      /* a clock that went backwards */
}

static void journal_overlap_rules(void)
{
    bc_jentry_t ring[8];
    bc_journal_t j;
    bc_journal_init(&j, ring, 8, NULL, 0);

    uint32_t m0 = bc_journal_mark(&j);
    bc_journal_note_write(&j, 1000, 16, 100);      /* sectors 1000..1015 */
    CHECK(bc_journal_any_since(&j, m0));
    uint32_t m1 = bc_journal_mark(&j);
    CHECK_EQ(m1, m0 + 1);

    bc_extent_t before = { 900, 100 };             /* 900..999: touches nothing */
    bc_extent_t first = { 990, 11 };               /* 990..1000: one sector in common */
    bc_extent_t inside = { 1005, 2 };
    bc_extent_t last = { 1015, 50 };               /* 1015..: one sector in common */
    bc_extent_t after = { 1016, 50 };
    bc_extent_t empty = { 1000, 0 };
    CHECK_EQ(bc_journal_written_since(&j, m0, &before, 1), BC_J_CLEAN);
    CHECK_EQ(bc_journal_written_since(&j, m0, &first, 1), BC_J_WRITTEN);
    CHECK_EQ(bc_journal_written_since(&j, m0, &inside, 1), BC_J_WRITTEN);
    CHECK_EQ(bc_journal_written_since(&j, m0, &last, 1), BC_J_WRITTEN);
    CHECK_EQ(bc_journal_written_since(&j, m0, &after, 1), BC_J_CLEAN);
    CHECK_EQ(bc_journal_written_since(&j, m0, &empty, 1), BC_J_CLEAN);
    CHECK_EQ(bc_journal_written_since(&j, m0, NULL, 0), BC_J_CLEAN);

    /* Several extents: any one overlapping is enough. */
    bc_extent_t multi[3] = { { 10, 5 }, { 1010, 1 }, { 5000, 9 } };
    CHECK_EQ(bc_journal_written_since(&j, m0, multi, 3), BC_J_WRITTEN);
    CHECK_EQ(bc_journal_written_since(&j, m0, multi, 1), BC_J_CLEAN);

    /* Relative to a later mark the same write is history. */
    CHECK_EQ(bc_journal_written_since(&j, m1, &inside, 1), BC_J_CLEAN);
    bc_journal_note_write(&j, 5000, 8, 9000);
    CHECK_EQ(bc_journal_written_since(&j, m1, &inside, 1), BC_J_CLEAN);
    CHECK_EQ(bc_journal_written_since(&j, m1, &multi[2], 1), BC_J_WRITTEN);

    /* A write up to the very last sector does not overflow the arithmetic. */
    bc_journal_note_write(&j, 0xFFFFFFF0u, 16, 20000);
    bc_extent_t top = { 0xFFFFFFFFu, 1 };
    CHECK_EQ(bc_journal_written_since(&j, m1, &top, 1), BC_J_WRITTEN);

    /* A zero-length write is not a write. */
    uint32_t m2 = bc_journal_mark(&j);
    bc_journal_note_write(&j, 77, 0, 30000);
    CHECK_EQ(bc_journal_mark(&j), m2);
}

static void journal_merging(void)
{
    bc_jentry_t ring[8];
    bc_journal_t j;
    bc_journal_init(&j, ring, 8, NULL, 0);

    /* A clip written in 8 KiB chunks is one entry. */
    for (uint32_t i = 0; i < 500; i++) {
        bc_journal_note_write(&j, 100000 + i * 16, 16, 10 + i);
    }
    CHECK_EQ(j.used, 1);
    CHECK_EQ(j.seq, 500);
    CHECK_EQ(j.sectors_written, 8000);
    CHECK_EQ(ring[0].lba, 100000);
    CHECK_EQ(ring[0].count, 8000);

    /* Data interleaved with rewrites of the same metadata sectors: the look-back
     * keeps both runs compact. */
    for (uint32_t i = 0; i < 100; i++) {
        bc_journal_note_write(&j, 108000 + i * 16, 16, 600 + i);   /* continues the data run */
        bc_journal_note_write(&j, 64, 1, 600 + i);                 /* FAT sector */
        bc_journal_note_write(&j, 2048, 1, 600 + i);               /* directory sector */
    }
    CHECK_EQ(j.used, 3);
    CHECK_EQ(ring[0].count, 9600);
    CHECK_EQ(j.lost_upto, 0);

    /* After the merge window a continuation starts a new entry. */
    bc_journal_note_write(&j, 109600, 16, 600 + 99 + BC_JOURNAL_MERGE_WINDOW_MS + 1);
    CHECK_EQ(j.used, 4);

    /* A straddling entry is counted in full: a mark taken in the middle of a
     * merged run still reports the run as written. */
    bc_journal_t k;
    bc_jentry_t ring2[4];
    bc_journal_init(&k, ring2, 4, NULL, 0);
    bc_journal_note_write(&k, 500, 8, 1);
    uint32_t mid = bc_journal_mark(&k);
    bc_journal_note_write(&k, 508, 8, 2);
    bc_extent_t early = { 500, 8 };
    CHECK_EQ(k.used, 1);
    CHECK_EQ(bc_journal_written_since(&k, mid, &early, 1), BC_J_WRITTEN);
}

static void journal_overflow(void)
{
    bc_jentry_t ring[4];
    bc_journal_t j;
    bc_extent_t far_away = { 900000, 10 };
    bc_extent_t hit = { 7000, 1 };

    bc_journal_init(&j, ring, 4, NULL, 0);
    uint32_t m0 = bc_journal_mark(&j);
    /* Scattered writes, far apart in time so that none merge. */
    for (uint32_t i = 0; i < 4; i++) {
        bc_journal_note_write(&j, 1000 * (i + 1), 1, 10000 * (bc_ms_t)(i + 1));
    }
    CHECK_EQ(bc_journal_written_since(&j, m0, &far_away, 1), BC_J_CLEAN);   /* ring holds all four */
    uint32_t m4 = bc_journal_mark(&j);

    bc_journal_note_write(&j, 5000, 1, 50000);     /* drops the first */
    CHECK_EQ(j.used, 4);
    /* Since m0 a write was lost: cannot say "clean". */
    CHECK_EQ(bc_journal_written_since(&j, m0, &far_away, 1), BC_J_UNKNOWN);
    /* Since m4 everything is still on record. */
    CHECK_EQ(bc_journal_written_since(&j, m4, &far_away, 1), BC_J_CLEAN);
    /* A definite hit beats "unknown". */
    bc_journal_note_write(&j, 7000, 1, 60000);
    CHECK_EQ(bc_journal_written_since(&j, m0, &hit, 1), BC_J_WRITTEN);

    /* No storage at all: nothing is remembered, every later question is "unknown". */
    bc_journal_t z;
    bc_journal_init(&z, NULL, 0, NULL, 0);
    uint32_t zm = bc_journal_mark(&z);
    CHECK_EQ(bc_journal_written_since(&z, zm, &far_away, 1), BC_J_CLEAN);
    bc_journal_note_write(&z, 1, 1, 5);
    CHECK(bc_journal_any_since(&z, zm));
    CHECK_EQ(bc_journal_written_since(&z, zm, &far_away, 1), BC_J_UNKNOWN);
    CHECK_EQ(bc_journal_written_since(&z, bc_journal_mark(&z), &far_away, 1), BC_J_CLEAN);
}

static void journal_idle_timer(void)
{
    bc_jentry_t ring[4];
    bc_journal_t j;
    bc_ms_t t = 0;

    bc_journal_init(&j, ring, 4, NULL, 0);
    bc_journal_note_write(&j, 10, 1, 7000);
    CHECK(bc_journal_last_write(&j, &t));
    CHECK_EQ(t, 7000);
    CHECK_EQ(bc_journal_idle_ms(&j, 7000), 0);
    CHECK_EQ(bc_journal_idle_ms(&j, 12500), 5500);
    bc_journal_note_write(&j, 11, 1, 12600);       /* any later write restarts the timer */
    CHECK_EQ(bc_journal_idle_ms(&j, 12700), 100);
}

static int s_lock_depth, s_lock_calls, s_lock_max;

static void count_lock(void *ctx)
{
    (void)ctx;
    s_lock_calls++;
    if (++s_lock_depth > s_lock_max) {
        s_lock_max = s_lock_depth;
    }
}

static void count_unlock(void *ctx)
{
    (void)ctx;
    s_lock_depth--;
}

static void journal_and_gate_locking(void)
{
    bc_jentry_t ring[4];
    bc_journal_t j;
    bc_gate_t g;
    bc_gate_stats_t st;
    bc_lock_t lk = { count_lock, count_unlock, NULL };
    bc_extent_t e = { 0, 100 };
    bc_sd_cmd_t wr = { 25, 10, 16, true };

    s_lock_depth = s_lock_calls = s_lock_max = 0;
    bc_journal_init(&j, ring, 4, &lk, 0);
    bc_gate_init(&g, &j, false, &lk);
    CHECK_EQ(bc_gate_check(&g, &wr, BC_ORIGIN_USB, 5), BC_GATE_ALLOW);
    (void)bc_journal_mark(&j);
    (void)bc_journal_written_since(&j, 0, &e, 1);
    (void)bc_journal_idle_ms(&j, 10);
    (void)bc_journal_last_write(&j, NULL);
    bc_gate_get_stats(&g, &st);
    CHECK(s_lock_calls >= 6);
    CHECK_EQ(s_lock_depth, 0);                     /* every lock was released */
    CHECK_EQ(s_lock_max, 1);                       /* and never taken twice (not recursive) */
}

void suite_journal(void)
{
    RUN(journal_empty);
    RUN(journal_overlap_rules);
    RUN(journal_merging);
    RUN(journal_overflow);
    RUN(journal_idle_timer);
    RUN(journal_and_gate_locking);
}

/* ---- gate ------------------------------------------------------------------ */

static bc_sd_cmd_t cmd(uint8_t opcode, uint32_t arg, uint32_t blocks, bool to_card)
{
    bc_sd_cmd_t c;
    c.opcode = opcode;
    c.arg = arg;
    c.blocks = blocks;
    c.data_to_card = to_card;
    return c;
}

static void gate_classify(void)
{
    bc_sd_cmd_t c;
    c = cmd(17, 0, 1, false);  CHECK_EQ(bc_sd_classify(&c, false), BC_SD_READ);
    c = cmd(18, 0, 8, false);  CHECK_EQ(bc_sd_classify(&c, false), BC_SD_READ);
    c = cmd(24, 0, 1, true);   CHECK_EQ(bc_sd_classify(&c, false), BC_SD_WRITE);
    c = cmd(25, 0, 8, true);   CHECK_EQ(bc_sd_classify(&c, false), BC_SD_WRITE);
    c = cmd(32, 0, 0, false);  CHECK_EQ(bc_sd_classify(&c, false), BC_SD_ERASE_START);
    c = cmd(33, 0, 0, false);  CHECK_EQ(bc_sd_classify(&c, false), BC_SD_ERASE_END);
    c = cmd(38, 0, 0, false);  CHECK_EQ(bc_sd_classify(&c, false), BC_SD_ERASE);
    c = cmd(55, 0, 0, false);  CHECK_EQ(bc_sd_classify(&c, false), BC_SD_APP_PREFIX);
    c = cmd(27, 0, 1, true);   CHECK_EQ(bc_sd_classify(&c, false), BC_SD_ALTER);
    c = cmd(28, 0, 0, false);  CHECK_EQ(bc_sd_classify(&c, false), BC_SD_ALTER);
    c = cmd(29, 0, 0, false);  CHECK_EQ(bc_sd_classify(&c, false), BC_SD_ALTER);
    c = cmd(42, 0, 1, true);   CHECK_EQ(bc_sd_classify(&c, false), BC_SD_ALTER);
    c = cmd(56, 0, 1, true);   CHECK_EQ(bc_sd_classify(&c, false), BC_SD_ALTER);
    c = cmd(56, 1, 1, false);  CHECK_EQ(bc_sd_classify(&c, false), BC_SD_OTHER);
    /* Init and status commands move no user data. */
    static const uint8_t harmless[] = { 0, 2, 3, 6, 7, 8, 9, 10, 12, 13, 16, 23, 41, 51 };
    for (size_t i = 0; i < sizeof(harmless); i++) {
        c = cmd(harmless[i], 0, 0, false);
        CHECK_EQ(bc_sd_classify(&c, false), BC_SD_OTHER);
    }
    /* After CMD55 the number means an application command: ACMD42 is "set
     * card detect", not LOCK_UNLOCK; ACMD23 is not a write. */
    c = cmd(42, 0, 0, false);  CHECK_EQ(bc_sd_classify(&c, true), BC_SD_OTHER);
    c = cmd(23, 8, 0, false);  CHECK_EQ(bc_sd_classify(&c, true), BC_SD_OTHER);
    c = cmd(25, 0, 0, false);  CHECK_EQ(bc_sd_classify(&c, true), BC_SD_OTHER);
}

static void gate_usb_host_is_served(void)
{
    bc_jentry_t ring[8];
    bc_journal_t j;
    bc_gate_t g;
    bc_gate_stats_t st;
    bc_sd_cmd_t c;
    bc_extent_t e = { 4096, 16 };

    bc_journal_init(&j, ring, 8, NULL, 0);
    bc_gate_init(&g, &j, false, NULL);

    c = cmd(18, 4096, 16, false);
    CHECK_EQ(bc_gate_check(&g, &c, BC_ORIGIN_USB, 100), BC_GATE_ALLOW);
    CHECK_EQ(bc_journal_mark(&j), 0);              /* reads are not journalled */

    c = cmd(25, 4096, 16, true);
    CHECK_EQ(bc_gate_check(&g, &c, BC_ORIGIN_USB, 200), BC_GATE_ALLOW);
    CHECK_EQ(bc_journal_mark(&j), 1);
    CHECK_EQ(bc_journal_written_since(&j, 0, &e, 1), BC_J_WRITTEN);
    CHECK_EQ(bc_journal_idle_ms(&j, 250), 50);     /* the idle timer follows host writes */

    c = cmd(24, 9000, 1, true);                    /* single-block write */
    CHECK_EQ(bc_gate_check(&g, &c, BC_ORIGIN_USB, 300), BC_GATE_ALLOW);
    c = cmd(24, 9500, 0, true);                    /* block count missing: counted as one */
    CHECK_EQ(bc_gate_check(&g, &c, BC_ORIGIN_USB, 300), BC_GATE_ALLOW);
    bc_extent_t one = { 9500, 1 };
    CHECK_EQ(bc_journal_written_since(&j, 1, &one, 1), BC_J_WRITTEN);

    bc_gate_get_stats(&g, &st);
    CHECK_EQ(st.usb_reads, 1);
    CHECK_EQ(st.usb_writes, 3);
    CHECK_EQ(st.denied, 0);
    CHECK_EQ(st.device_writes, 0);
}

static void gate_device_cannot_write(void)
{
    bc_jentry_t ring[8];
    bc_journal_t j;
    bc_gate_t g;
    bc_gate_stats_t st;
    bc_sd_cmd_t c;
    static const uint8_t forbidden[] = { 24, 25, 32, 33, 38, 27, 28, 29, 42 };

    bc_journal_init(&j, ring, 8, NULL, 0);
    bc_gate_init(&g, &j, false, NULL);

    /* The device reads freely ... */
    c = cmd(17, 0, 1, false);
    CHECK_EQ(bc_gate_check(&g, &c, BC_ORIGIN_DEVICE, 1), BC_GATE_ALLOW);
    c = cmd(18, 64, 32, false);
    CHECK_EQ(bc_gate_check(&g, &c, BC_ORIGIN_DEVICE, 1), BC_GATE_ALLOW);
    c = cmd(13, 0, 0, false);
    CHECK_EQ(bc_gate_check(&g, &c, BC_ORIGIN_DEVICE, 1), BC_GATE_ALLOW);

    /* ... and can send nothing that changes the card. */
    for (size_t i = 0; i < sizeof(forbidden); i++) {
        c = cmd(forbidden[i], 1000, 1, true);
        CHECK_EQ(bc_gate_check(&g, &c, BC_ORIGIN_DEVICE, 2), BC_GATE_DENY);
    }
    c = cmd(56, 0, 1, true);
    CHECK_EQ(bc_gate_check(&g, &c, BC_ORIGIN_DEVICE, 2), BC_GATE_DENY);

    bc_gate_get_stats(&g, &st);
    CHECK_EQ(st.denied, sizeof(forbidden) + 1);
    CHECK_EQ(st.last_denied_opcode, 56);
    CHECK_EQ(st.last_denied_origin, BC_ORIGIN_DEVICE);
    CHECK_EQ(st.device_reads, 2);
    CHECK_EQ(st.device_writes, 0);
    CHECK_EQ(bc_journal_mark(&j), 0);              /* a refused write is not a host write */

    /* Card-altering commands are refused from the USB side too. */
    c = cmd(42, 0, 1, true);
    CHECK_EQ(bc_gate_check(&g, &c, BC_ORIGIN_USB, 3), BC_GATE_DENY);
    c = cmd(27, 0, 1, true);
    CHECK_EQ(bc_gate_check(&g, &c, BC_ORIGIN_USB, 3), BC_GATE_DENY);
}

static void gate_app_commands(void)
{
    bc_gate_t g;
    bc_gate_stats_t st;
    bc_sd_cmd_t c;

    bc_gate_init(&g, NULL, false, NULL);
    /* Card init from the device: CMD55 + ACMD41, CMD55 + ACMD42, CMD55 + ACMD23. */
    c = cmd(55, 0, 0, false);
    CHECK_EQ(bc_gate_check(&g, &c, BC_ORIGIN_DEVICE, 0), BC_GATE_ALLOW);
    c = cmd(41, 0x40FF8000u, 0, false);
    CHECK_EQ(bc_gate_check(&g, &c, BC_ORIGIN_DEVICE, 0), BC_GATE_ALLOW);
    c = cmd(55, 0, 0, false);
    CHECK_EQ(bc_gate_check(&g, &c, BC_ORIGIN_DEVICE, 0), BC_GATE_ALLOW);
    c = cmd(42, 0, 0, false);                      /* ACMD42 here */
    CHECK_EQ(bc_gate_check(&g, &c, BC_ORIGIN_DEVICE, 0), BC_GATE_ALLOW);
    /* The prefix covers exactly one command. */
    c = cmd(42, 0, 1, true);                       /* now it is CMD42 LOCK_UNLOCK */
    CHECK_EQ(bc_gate_check(&g, &c, BC_ORIGIN_DEVICE, 0), BC_GATE_DENY);
    /* A CMD55 from the USB task does not turn the device's next command into
     * an application command. */
    c = cmd(55, 0, 0, false);
    CHECK_EQ(bc_gate_check(&g, &c, BC_ORIGIN_USB, 0), BC_GATE_ALLOW);
    c = cmd(25, 100, 8, true);
    CHECK_EQ(bc_gate_check(&g, &c, BC_ORIGIN_DEVICE, 0), BC_GATE_DENY);
    bc_gate_get_stats(&g, &st);
    CHECK_EQ(st.denied, 2);
}

static void gate_addressing_and_erase(void)
{
    bc_jentry_t ring[8];
    bc_journal_t j;
    bc_gate_t g;
    bc_gate_stats_t st;
    bc_sd_cmd_t c;

    /* A standard-capacity card addresses bytes: the journal still gets sectors. */
    bc_journal_init(&j, ring, 8, NULL, 0);
    bc_gate_init(&g, &j, true, NULL);
    c = cmd(25, 512 * 300, 4, true);
    CHECK_EQ(bc_gate_check(&g, &c, BC_ORIGIN_USB, 1), BC_GATE_ALLOW);
    bc_extent_t e = { 300, 4 }, miss = { 304, 4 };
    CHECK_EQ(bc_journal_written_since(&j, 0, &e, 1), BC_J_WRITTEN);
    CHECK_EQ(bc_journal_written_since(&j, 0, &miss, 1), BC_J_CLEAN);

    /* A host erase is journalled as a write of the erased range (inclusive end). */
    bc_journal_init(&j, ring, 8, NULL, 0);
    bc_gate_init(&g, &j, false, NULL);
    c = cmd(32, 2000, 0, false);
    CHECK_EQ(bc_gate_check(&g, &c, BC_ORIGIN_USB, 1), BC_GATE_ALLOW);
    c = cmd(33, 2999, 0, false);
    CHECK_EQ(bc_gate_check(&g, &c, BC_ORIGIN_USB, 1), BC_GATE_ALLOW);
    CHECK_EQ(bc_journal_mark(&j), 0);              /* nothing erased yet */
    c = cmd(38, 0, 0, false);
    CHECK_EQ(bc_gate_check(&g, &c, BC_ORIGIN_USB, 1), BC_GATE_ALLOW);
    bc_extent_t in_last = { 2999, 1 }, past = { 3000, 10 };
    CHECK_EQ(bc_journal_written_since(&j, 0, &in_last, 1), BC_J_WRITTEN);
    CHECK_EQ(bc_journal_written_since(&j, 0, &past, 1), BC_J_CLEAN);

    /* An erase whose range was not seen is assumed to cover the whole card. */
    uint32_t m = bc_journal_mark(&j);
    c = cmd(38, 0, 0, false);
    CHECK_EQ(bc_gate_check(&g, &c, BC_ORIGIN_USB, 5000), BC_GATE_ALLOW);
    CHECK_EQ(bc_journal_written_since(&j, m, &past, 1), BC_J_WRITTEN);
    bc_gate_get_stats(&g, &st);
    CHECK_EQ(st.usb_erases, 2);
}

#if BC_CARD_WRITE
static void gate_exclusive_window(void)
{
    bc_jentry_t ring[8];
    bc_journal_t j;
    bc_gate_t g;
    bc_gate_stats_t st;
    bc_sd_cmd_t wr = cmd(25, 100, 8, true);
    bc_sd_cmd_t lock = cmd(42, 0, 1, true);

    bc_journal_init(&j, ring, 8, NULL, 0);
    bc_gate_init(&g, &j, false, NULL);
    CHECK_EQ(bc_gate_check(&g, &wr, BC_ORIGIN_DEVICE, 1), BC_GATE_DENY);    /* closed by default */

    bc_gate_set_exclusive(&g, true);
    CHECK_EQ(bc_gate_check(&g, &wr, BC_ORIGIN_DEVICE, 2), BC_GATE_ALLOW);   /* the cleanup window */
    CHECK_EQ(bc_gate_check(&g, &wr, BC_ORIGIN_USB, 2), BC_GATE_DENY);       /* USB is detached */
    CHECK_EQ(bc_gate_check(&g, &lock, BC_ORIGIN_DEVICE, 2), BC_GATE_DENY);  /* still never */
    CHECK_EQ(bc_journal_mark(&j), 0);                                       /* own writes are not host writes */

    bc_gate_set_exclusive(&g, false);
    CHECK_EQ(bc_gate_check(&g, &wr, BC_ORIGIN_DEVICE, 3), BC_GATE_DENY);
    CHECK_EQ(bc_gate_check(&g, &wr, BC_ORIGIN_USB, 3), BC_GATE_ALLOW);
    bc_gate_get_stats(&g, &st);
    CHECK_EQ(st.device_writes, 1);
    CHECK_EQ(st.denied, 4);
}
#else
static void gate_no_exclusive_in_read_only_build(void)
{
    /* There is no state of a read-only gate in which the device may write:
     * try every command number from the device side, twice (the second pass
     * with whatever state the first left behind). */
    bc_gate_t g;
    bc_gate_stats_t st;
    bc_gate_init(&g, NULL, false, NULL);
    for (int pass = 0; pass < 2; pass++) {
        for (unsigned op = 0; op < 64; op++) {
            bc_sd_cmd_t c = cmd((uint8_t)op, 1234, 4, true);
            bc_gate_verdict_t v = bc_gate_check(&g, &c, BC_ORIGIN_DEVICE, 1);
            if (op == 24 || op == 25 || op == 32 || op == 33 || op == 38 ||
                op == 27 || op == 28 || op == 29 || op == 42) {
                CHECK_EQ(v, BC_GATE_DENY);
            }
        }
    }
    bc_gate_get_stats(&g, &st);
    CHECK_EQ(st.device_writes, 0);
    CHECK_EQ(st.denied, 2 * 9);                    /* the nine above, each pass (56 follows 55 here,
                                                      so it is an application command) */
}
#endif

void suite_gate(void)
{
    RUN(gate_classify);
    RUN(gate_usb_host_is_served);
    RUN(gate_device_cannot_write);
    RUN(gate_app_commands);
    RUN(gate_addressing_and_erase);
#if BC_CARD_WRITE
    RUN(gate_exclusive_window);
#else
    RUN(gate_no_exclusive_in_read_only_build);
#endif
}
