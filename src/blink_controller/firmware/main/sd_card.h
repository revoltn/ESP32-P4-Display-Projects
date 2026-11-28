/* The microSD card behind the emulated drive: SDMMC slot 0, 4-bit, powered from on-chip LDO
 * channel 4 (technical approach 2.3). Raw access only: no VFS, no FAT mount by IDF, no
 * bsp_sdcard_mount(). Nothing in this module writes to the card.
 * SPDX-License-Identifier: MIT
 *
 * Ported from spikes/s1_usb_sd/main/sd_card.c (built, flashed and smoke-tested on this board):
 * the LDO bring-up, the host and slot settings and the init order are the same; the RAM disk,
 * the card tests and the hand-written layout decoder are left out (the layout comes from
 * blink_core's bc_volume_probe). */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "sd_protocol_types.h"

#include "bc_blkdev.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool       ready;
    bool       sdhc;              /* block addressed (SDHC/SDXC) */
    char       name[8];           /* CID product name */
    uint64_t   sectors;
    int        freq_khz;          /* clock in use */
    int        width;             /* bus width in use */
    uint32_t   init_ms;           /* duration of the last successful init */
    uint32_t   inits, failures;
    esp_err_t  last_err;
} sd_card_info_t;

/* Card supply on, host and slot 0 set up, card identified, transaction wrapper installed.
 * The card structure is allocated once and kept: esp_tinyusb holds a pointer to it. */
esp_err_t sd_card_init(void);

/* Power-cycle the card and identify it again, into the same card structure. The caller has
 * made sure no host I/O is in flight (USB soft-disconnected, or no host attached). */
esp_err_t sd_card_reinit(void);

bool sd_card_ready(void);
/* The card structure for esp_tinyusb; NULL until the first successful init. */
sdmmc_card_t *sd_card_handle(void);

/* The card as 512-byte sectors for blink_core (read only; serialised; fails while the card is
 * not ready). Shared by the scan's and the reader's FatFs volumes. */
const bc_blkdev_t *sd_card_blkdev(void);

void sd_card_get_info(sd_card_info_t *out);
void sd_card_print_info(void);
/* Read-only: partition scheme, filesystem, cluster size, serial (bc_volume_probe). */
void sd_card_print_layout(void);

#ifdef __cplusplus
}
#endif
