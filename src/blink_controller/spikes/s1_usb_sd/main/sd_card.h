/* The storage behind the emulated drive: the microSD card in SDMMC slot 0 (technical
 * approach 2.3), or a PSRAM RAM disk that stands in for it before a card is bought. */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "sd_protocol_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BACKING_NONE = 0,
    BACKING_SD,
    BACKING_RAM,
} backing_t;

typedef struct {
    uint32_t freq_khz;   /* 20000 or 40000 */
    int width;           /* 4 or 1 */
    int delay_phase;     /* 0..3, input delay phase (only matters at 40 MHz) */
    bool internal_pullup;
} sd_card_cfg_t;

#define SD_CARD_CFG_DEFAULT() { .freq_khz = 20000, .width = 4, .delay_phase = 0, .internal_pullup = true }

/* LDO channel 4 on (3.3 V) / off. sd_card_init() turns it on itself; these exist so the
 * supply can be measured at the socket with no card, and so a card can be power-cycled. */
esp_err_t sd_card_power(bool on);
bool sd_card_power_is_on(void);

/* Raw bring-up of slot 0: LDO channel 4, sdmmc_host_init(), sdmmc_host_init_slot(),
 * sdmmc_card_init(). No VFS, no FAT, no bsp_sdcard_mount(). On failure the reason is
 * explained on the console and the supply is left on for measuring. */
esp_err_t sd_card_init(const sd_card_cfg_t *cfg);
esp_err_t sd_card_deinit(void);

/* PSRAM RAM disk presented through the same sdmmc_card_t interface (and therefore through
 * the same trace wrapper and the same esp_tinyusb code path) as the real card. */
esp_err_t ramdisk_create(uint32_t size_mb);
esp_err_t ramdisk_destroy(void);

backing_t backing_kind(void);
const char *backing_name(void);
/* The card behind the drive, or NULL when there is none. */
sdmmc_card_t *backing_card(void);
uint64_t backing_sectors(void);

void sd_card_print_info(void);
/* Read-only look at sector 0 and the first partition's boot sector: partition scheme,
 * filesystem, cluster size, volume serial. Prints an "L," line for the analyser. */
esp_err_t sd_card_print_layout(void);
/* Hex dump of `count` sectors starting at `lba` (first 512 bytes of each). */
esp_err_t sd_card_dump_sectors(uint32_t lba, uint32_t count);

#ifdef __cplusplus
}
#endif
