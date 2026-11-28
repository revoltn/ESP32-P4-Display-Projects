/*
 * PC tests: suites of bc_tests_cw, the unit tests built against BC_CARD_WRITE=1.
 * SPDX-License-Identifier: MIT
 *
 * The cleanup pieces (exclusive write gate, the cleanup cycle of the drive state machine) exist
 * only in this build; everything else must behave the same as in the read-only build.
 */
#include "bctest.h"

void suite_crc32(void);
void suite_sm2path(void);
void suite_mp4(void);
void suite_volume(void);
void suite_ready(void);
void suite_cursor(void);
void suite_upload(void);
void suite_journal(void);
void suite_gate(void);
void suite_drive(void);
void suite_json(void);
void suite_query(void);
void suite_put(void);
void suite_hubmsg(void);
void suite_live(void);
void suite_hublink(void);
void suite_alert(void);
void suite_chime(void);
void suite_boot(void);

const bct_suite_t bct_suites[] = {
    { "crc32", suite_crc32 },
    { "sm2path", suite_sm2path },
    { "mp4", suite_mp4 },
    { "volume", suite_volume },
    { "ready", suite_ready },
    { "cursor", suite_cursor },
    { "upload", suite_upload },
    { "journal", suite_journal },
    { "gate", suite_gate },
    { "drive", suite_drive },
    { "json", suite_json },
    { "query", suite_query },
    { "put", suite_put },
    { "hubmsg", suite_hubmsg },
    { "live", suite_live },
    { "hublink", suite_hublink },
    { "alert", suite_alert },
    { "chime", suite_chime },
    { "boot", suite_boot },
    { NULL, NULL }
};
