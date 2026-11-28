/* microSD card on SDMMC slot 0, raw (technical approach 2.3), and the PSRAM RAM disk.
 *
 * Bring-up order, exactly as section 2.3 lists it:
 *   1. LDO channel 4 through sd_pwr_ctrl_new_on_chip_ldo()
 *   2. sdmmc_host_init(), sdmmc_host_init_slot(SDMMC_HOST_SLOT_0), sdmmc_card_init()
 * No VFS, no FAT, no bsp_sdcard_mount(). Nothing here writes to the card.
 */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "driver/sdmmc_host.h"
#include "sd_protocol_defs.h"
#include "sd_pwr_ctrl.h"
#include "sd_pwr_ctrl_by_on_chip_ldo.h"
#include "sdmmc_cmd.h"

#include "common.h"
#include "evt.h"
#include "sd_card.h"
#include "sd_trace.h"

#define SD_LDO_CHANNEL    4
#define SD_LDO_MILLIVOLTS 3300
/* Time for the card supply to rise and settle before the first command. The SD
 * specification allows the supply ramp itself up to 35 ms. */
#define SD_POWER_SETTLE_MS 60
#define SD_POWER_OFF_MS    300

static const char *TAG = "sd_card";

static sd_pwr_ctrl_handle_t s_pwr;
static bool s_slot_inited;
static sdmmc_card_t *s_card; /* the real card, valid while s_backing == BACKING_SD */
static sd_card_cfg_t s_cfg;
static backing_t s_backing;

static sdmmc_card_t *s_ram_card;
static uint8_t *s_ram;
static uint64_t s_ram_bytes;

/* ---------------------------------------------------------------- power */

esp_err_t sd_card_power(bool on)
{
    if (on) {
        if (s_pwr == NULL) {
            const sd_pwr_ctrl_ldo_config_t ldo_cfg = { .ldo_chan_id = SD_LDO_CHANNEL };
            /* The driver acquires the channel as "adjustable" with a start value of 0 mV, so
             * IDF prints "ldo: The voltage value 0 is out of the recommended range" here.
             * That line is expected; the real voltage is set two lines below. */
            esp_err_t err = sd_pwr_ctrl_new_on_chip_ldo(&ldo_cfg, &s_pwr);
            if (err != ESP_OK) {
                s_pwr = NULL;
                printf("LDO channel %d could not be acquired: %s (0x%x).\n"
                       "  ESP_ERR_INVALID_ARG here means another driver already owns the channel.\n",
                       SD_LDO_CHANNEL, esp_err_to_name(err), err);
                return err;
            }
            err = sd_pwr_ctrl_set_io_voltage(s_pwr, SD_LDO_MILLIVOLTS);
            if (err != ESP_OK) {
                printf("LDO channel %d: setting %d mV failed: %s\n", SD_LDO_CHANNEL,
                       SD_LDO_MILLIVOLTS, esp_err_to_name(err));
                return err;
            }
            vTaskDelay(pdMS_TO_TICKS(SD_POWER_SETTLE_MS));
            evt_log("SD", "LDO ch%d on %d mV", SD_LDO_CHANNEL, SD_LDO_MILLIVOLTS);
        }
        return ESP_OK;
    }

    if (s_backing == BACKING_SD) {
        printf("the card is in use: run \"sd deinit\" first\n");
        return ESP_ERR_INVALID_STATE;
    }
    if (s_pwr != NULL) {
        esp_err_t err = sd_pwr_ctrl_del_on_chip_ldo(s_pwr);
        s_pwr = NULL;
        if (err != ESP_OK) {
            printf("releasing LDO channel %d failed: %s\n", SD_LDO_CHANNEL, esp_err_to_name(err));
            return err;
        }
        /* let the socket supply fall so the card really restarts */
        vTaskDelay(pdMS_TO_TICKS(SD_POWER_OFF_MS));
        evt_log("SD", "LDO ch%d off", SD_LDO_CHANNEL);
    }
    return ESP_OK;
}

bool sd_card_power_is_on(void)
{
    return s_pwr != NULL;
}

/* ---------------------------------------------------------------- init */

static void explain_init_failure(esp_err_t err, uint32_t first_seq)
{
    printf("\nSD card init FAILED: %s (0x%x)\n", esp_err_to_name(err), err);
    printf("commands sent during this attempt:\n");

    sdt_rec_t recs[16];
    uint32_t seq = first_seq;
    unsigned sent = 0;
    unsigned answered = 0;
    for (;;) {
        uint32_t n = sd_trace_copy(seq, recs, 16, NULL);
        if (n == 0) {
            break;
        }
        for (uint32_t i = 0; i < n; i++) {
            sd_trace_print_rec(&recs[i], false);
            /* CMD0 never has a response, so it says nothing about the card */
            if (recs[i].opcode != MMC_GO_IDLE_STATE || (recs[i].flags & SDT_F_ACMD)) {
                sent++;
                if (recs[i].err == 0) {
                    answered++;
                }
            }
        }
        seq += n;
    }

    printf("\nwhat it means:\n");
    if (err == ESP_ERR_TIMEOUT) {
        if (answered == 0) {
            printf("  0x107 with no answer to any of %u commands: nothing on the bus is responding.\n"
                   "  This is the error the factory firmware logs (\"send_op_cond (1) returned 0x107\").\n"
                   "  Check, in this order:\n"
                   "   1. A card is in the socket and pushed in until it latches.\n"
                   "   2. Supply: LDO channel %d is left ON now. Measure 3.3 V between the socket's\n"
                   "      VDD contact (pin 4 of a microSD socket) and GND. No voltage = the LDO\n"
                   "      route is wrong on this board revision; write the reading in the report.\n"
                   "   3. \"sd deinit\", then \"sd init 20000 1\" (1-bit bus; rules out D1-D3).\n"
                   "   4. \"sd deinit\", then \"sd init 20000 4 0 nopull\" and the reverse, in case the\n"
                   "      board's pull-ups and the internal ones disagree.\n"
                   "   5. Another card (an old 2-32 GB card is the most tolerant).\n",
                   sent, SD_LDO_CHANNEL);
        } else {
            printf("  0x107 after the card answered %u of %u commands: the card is powered and CMD\n"
                   "  works, but a later step got no answer. Suspect the data lines or the clock\n"
                   "  switch: try \"sd init 20000 1\" (1-bit), then another card.\n",
                   answered, sent);
        }
    } else if (err == ESP_ERR_INVALID_CRC) {
        printf("  0x109 CRC error: the card answers but bits arrive damaged. Stay at 20 MHz, try\n"
               "  another delay phase (\"sd init 40000 4 1\" .. 3) or the 1-bit bus.\n");
    } else if (err == ESP_ERR_INVALID_RESPONSE) {
        printf("  0x108 invalid response: the card answered something unexpected. Power-cycle it\n"
               "  (\"sd deinit\", \"sd init\"); if it repeats, try another card.\n");
    } else if (err == ESP_ERR_NOT_FOUND) {
        printf("  0x105: the host controller reports \"no card\" on its card-detect input.\n");
    } else if (err == ESP_ERR_NOT_SUPPORTED) {
        printf("  0x106: the card does not support something the driver asked for (for example\n"
               "  the 40 MHz high-speed switch). Use 20000.\n");
    } else {
        printf("  not one of the known signatures; copy the lines above into the report.\n");
    }
    printf("  The supply stays on until \"sd deinit\" or \"sd power off\".\n\n");
}

esp_err_t sd_card_init(const sd_card_cfg_t *cfg)
{
    if (s_backing != BACKING_NONE) {
        printf("a backing store is already active (%s): \"sd deinit\" or \"ram off\" first\n",
               backing_name());
        return ESP_ERR_INVALID_STATE;
    }
    if ((cfg->width != 1 && cfg->width != 4) || cfg->delay_phase < 0 || cfg->delay_phase > 3 ||
            cfg->freq_khz < 400 || cfg->freq_khz > 40000) {
        printf("usage: sd init [khz 400..40000] [width 1|4] [phase 0..3] [nopull]\n");
        return ESP_ERR_INVALID_ARG;
    }
    const int64_t t0 = s1_now_us();

    /* 1. card supply */
    esp_err_t err = sd_card_power(true);
    if (err != ESP_OK) {
        return err;
    }

    /* 2. host and slot. esp_hosted's start-up constructor has normally initialised the
     * SDMMC host already (for slot 1, the Wi-Fi coprocessor); sdmmc_host_init() then
     * returns ESP_OK and logs "already initialized". */
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_0;
    host.max_freq_khz = (int)cfg->freq_khz;
    host.pwr_ctrl_handle = s_pwr;
    host.input_delay_phase = (sdmmc_delay_phase_t)(SDMMC_DELAY_PHASE_0 + cfg->delay_phase);
    host.flags &= ~SDMMC_HOST_FLAG_8BIT; /* four data lines are wired */
    if (cfg->width == 1) {
        host.flags &= ~SDMMC_HOST_FLAG_4BIT;
    }

    sdmmc_host_state_t before = { 0 };
    sdmmc_host_get_state(&before);
    err = sdmmc_host_init();
    if (err != ESP_OK) {
        printf("sdmmc_host_init failed: %s (0x%x)\n", esp_err_to_name(err), err);
        return err;
    }

    /* Slot 0 uses the dedicated IOMUX pins: CLK 43, CMD 44, D0-D3 39-42. */
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = (uint8_t)cfg->width;
    slot.cd = SDMMC_SLOT_NO_CD;
    slot.wp = SDMMC_SLOT_NO_WP;
    slot.flags = cfg->internal_pullup ? SDMMC_SLOT_FLAG_INTERNAL_PULLUP : 0;
    err = sdmmc_host_init_slot(SDMMC_HOST_SLOT_0, &slot);
    if (err != ESP_OK) {
        printf("sdmmc_host_init_slot(0) failed: %s (0x%x)\n", esp_err_to_name(err), err);
        return err;
    }
    s_slot_inited = true;

    sdmmc_card_t *card = heap_caps_calloc(1, sizeof(sdmmc_card_t), MALLOC_CAP_INTERNAL);
    if (card == NULL) {
        sdmmc_host_deinit_slot(SDMMC_HOST_SLOT_0);
        s_slot_inited = false;
        return ESP_ERR_NO_MEM;
    }

    /* 3. card. The wrapper goes in first so the init commands are in the trace. */
    sd_trace_wrap_host(&host);
    const bool prev_all = sd_trace_set_record_all(true);
    const uint32_t first_seq = sd_trace_next_seq();
    err = sdmmc_card_init(&host, card);
    sd_trace_set_record_all(prev_all);

    if (err != ESP_OK) {
        evt_log("SD", "init failed 0x%x (%u kHz %d-bit)", err, (unsigned)cfg->freq_khz, cfg->width);
        explain_init_failure(err, first_seq);
        sdmmc_host_deinit_slot(SDMMC_HOST_SLOT_0);
        s_slot_inited = false;
        free(card);
        return err;
    }

    s_card = card;
    s_cfg = *cfg;
    s_backing = BACKING_SD;
    sd_trace_reset_stats();

    sdmmc_host_state_t after = { 0 };
    sdmmc_host_get_state(&after);
    const int64_t t1 = s1_now_us();
    evt_log("SD", "init ok %d kHz %d-bit %lld ms", card->real_freq_khz, 1 << card->log_bus_width,
            (long long)((t1 - t0) / 1000));
    printf("SD card ready in %lld ms (at %lld ms after boot). SDMMC host was %s; slots in use now: %d\n",
           (long long)((t1 - t0) / 1000), (long long)(t1 / 1000),
           before.host_initialized ? "already initialised (esp_hosted)" : "not initialised",
           after.num_of_init_slots);
    sd_card_print_info();
    return ESP_OK;
}

esp_err_t sd_card_deinit(void)
{
    if (s_backing == BACKING_RAM) {
        printf("the RAM disk is active: use \"ram off\"\n");
        return ESP_ERR_INVALID_STATE;
    }
    if (s_backing == BACKING_SD) {
        s_backing = BACKING_NONE;
        free(s_card);
        s_card = NULL;
    }
    if (s_slot_inited) {
        /* Slot-scoped: the host stays up for slot 1 (the Wi-Fi coprocessor). */
        esp_err_t err = sdmmc_host_deinit_slot(SDMMC_HOST_SLOT_0);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "sdmmc_host_deinit_slot(0): %s", esp_err_to_name(err));
        }
        s_slot_inited = false;
    }
    return sd_card_power(false);
}

/* ---------------------------------------------------------------- RAM disk */

static bool ramdisk_check_buffer_alignment(int slot, const void *buf, size_t size)
{
    (void)slot;
    (void)buf;
    (void)size;
    return true; /* plain memcpy: any buffer will do */
}

/* Stands in for sdmmc_host_do_transaction(): answers the few commands that
 * sdmmc_read_sectors() / sdmmc_write_sectors() send. */
static esp_err_t ramdisk_do_transaction(int slot, sdmmc_command_t *cmd)
{
    (void)slot;
    const uint32_t ready = MMC_R1_READY_FOR_DATA | (MMC_R1_CURRENT_STATE_TRAN << 9);
    memset(cmd->response, 0, sizeof(cmd->response));
    cmd->error = ESP_OK;

    switch (cmd->opcode) {
    case MMC_READ_BLOCK_SINGLE:
    case MMC_READ_BLOCK_MULTIPLE:
    case MMC_WRITE_BLOCK_SINGLE:
    case MMC_WRITE_BLOCK_MULTIPLE: {
        const uint64_t off = (uint64_t)cmd->arg * 512u;
        if (cmd->data == NULL || s_ram == NULL || off + cmd->datalen > s_ram_bytes) {
            cmd->error = ESP_ERR_INVALID_SIZE;
            return ESP_ERR_INVALID_SIZE;
        }
        if (cmd->opcode == MMC_READ_BLOCK_SINGLE || cmd->opcode == MMC_READ_BLOCK_MULTIPLE) {
            memcpy(cmd->data, s_ram + off, cmd->datalen);
        } else {
            memcpy(s_ram + off, cmd->data, cmd->datalen);
        }
        cmd->response[0] = ready;
        return ESP_OK;
    }
    case MMC_SEND_STATUS:
        cmd->response[0] = ready;
        return ESP_OK;
    case MMC_APP_CMD:
        cmd->response[0] = ready | MMC_R1_APP_CMD;
        return ESP_OK;
    default:
        cmd->error = ESP_ERR_NOT_SUPPORTED;
        return ESP_ERR_NOT_SUPPORTED;
    }
}

esp_err_t ramdisk_create(uint32_t size_mb)
{
    if (s_backing != BACKING_NONE) {
        printf("a backing store is already active (%s): \"sd deinit\" or \"ram off\" first\n",
               backing_name());
        return ESP_ERR_INVALID_STATE;
    }
    if (size_mb < 1 || size_mb > 24) {
        printf("RAM disk size must be 1..24 MB\n");
        return ESP_ERR_INVALID_ARG;
    }
    const size_t bytes = (size_t)size_mb * 1024 * 1024;
    s_ram = heap_caps_calloc(1, bytes, MALLOC_CAP_SPIRAM);
    s_ram_card = heap_caps_calloc(1, sizeof(sdmmc_card_t), MALLOC_CAP_INTERNAL);
    if (s_ram == NULL || s_ram_card == NULL) {
        printf("not enough PSRAM for %lu MB (largest free block %u KB)\n", (unsigned long)size_mb,
               (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024));
        free(s_ram);
        free(s_ram_card);
        s_ram = NULL;
        s_ram_card = NULL;
        return ESP_ERR_NO_MEM;
    }
    s_ram_bytes = bytes;

    sdmmc_card_t *c = s_ram_card;
    c->host.flags = SDMMC_HOST_FLAG_4BIT | SDMMC_HOST_FLAG_1BIT;
    c->host.slot = SDMMC_HOST_SLOT_0;
    c->host.max_freq_khz = SDMMC_FREQ_DEFAULT;
    c->host.io_voltage = 3.3f;
    c->host.do_transaction = ramdisk_do_transaction;
    c->host.check_buffer_alignment = ramdisk_check_buffer_alignment;
    c->host.unaligned_multi_block_rw_max_chunk_size = 16;
    c->ocr = SD_OCR_SDHC_CAP | SD_OCR_CARD_READY; /* block addressing, like any card over 2 GB */
    strlcpy(c->cid.name, "RAMDISK", sizeof(c->cid.name));
    c->csd.capacity = (int)(bytes / 512);
    c->csd.sector_size = 512;
    c->csd.read_block_len = 9;
    c->rca = 1;
    c->is_mem = 1;
    c->max_freq_khz = SDMMC_FREQ_DEFAULT;
    c->real_freq_khz = 0;
    c->log_bus_width = 2;
    sd_trace_wrap_host(&c->host);

    s_backing = BACKING_RAM;
    sd_trace_reset_stats();
    evt_log("SD", "RAM disk %lu MB", (unsigned long)size_mb);
    printf("RAM disk ready: %lu MB of zeroed PSRAM, %d sectors. It is empty and unformatted;\n"
           "a PC will offer to format it. Contents are lost at reset.\n",
           (unsigned long)size_mb, c->csd.capacity);
    return ESP_OK;
}

esp_err_t ramdisk_destroy(void)
{
    if (s_backing != BACKING_RAM) {
        return ESP_ERR_INVALID_STATE;
    }
    s_backing = BACKING_NONE;
    free(s_ram);
    free(s_ram_card);
    s_ram = NULL;
    s_ram_card = NULL;
    s_ram_bytes = 0;
    return ESP_OK;
}

/* ---------------------------------------------------------------- accessors */

backing_t backing_kind(void)
{
    return s_backing;
}

const char *backing_name(void)
{
    switch (s_backing) {
    case BACKING_SD:  return "SD card";
    case BACKING_RAM: return "RAM disk";
    default:          return "none";
    }
}

sdmmc_card_t *backing_card(void)
{
    switch (s_backing) {
    case BACKING_SD:  return s_card;
    case BACKING_RAM: return s_ram_card;
    default:          return NULL;
    }
}

uint64_t backing_sectors(void)
{
    sdmmc_card_t *c = backing_card();
    return c != NULL ? (uint64_t)(uint32_t)c->csd.capacity : 0;
}

/* ---------------------------------------------------------------- inspection */

void sd_card_print_info(void)
{
    sdmmc_card_t *c = backing_card();
    if (c == NULL) {
        printf("no backing store. LDO channel %d is %s.\n", SD_LDO_CHANNEL, s_pwr ? "ON" : "off");
        return;
    }
    const uint64_t sectors = backing_sectors();
    printf("backing: %s\n", backing_name());
    printf("  name \"%s\"  capacity %llu sectors = %llu MB (%llu.%llu GB)\n", c->cid.name,
           (unsigned long long)sectors, (unsigned long long)(sectors / 2048),
           (unsigned long long)(sectors / 2097152),
           (unsigned long long)((sectors % 2097152) * 10 / 2097152));
    if (s_backing != BACKING_SD) {
        return;
    }
    int real_khz = 0;
    if (c->host.get_real_freq != NULL) {
        c->host.get_real_freq(c->host.slot, &real_khz);
    }
    printf("  requested %u kHz, %d-bit, delay phase %d, internal pull-ups %s\n",
           (unsigned)s_cfg.freq_khz, s_cfg.width, s_cfg.delay_phase,
           s_cfg.internal_pullup ? "on" : "off");
    printf("  in use: %d kHz on the bus (card max %lu kHz), %d-bit, %s\n", real_khz,
           (unsigned long)c->max_freq_khz, 1 << c->log_bus_width,
           (c->ocr & SD_OCR_SDHC_CAP) ? "SDHC/SDXC (block addressed)" : "SDSC (byte addressed)");
    printf("  CID: manufacturer 0x%02x, OEM 0x%04x, revision %d.%d, serial 0x%08x, date %d-%02d\n",
           c->cid.mfg_id, c->cid.oem_id, (c->cid.revision >> 4) & 0xF, c->cid.revision & 0xF,
           (unsigned)c->cid.serial, 2000 + ((c->cid.date >> 4) & 0xFF), c->cid.date & 0xF);
    printf("  CSD v%d, SD spec field %u, OCR 0x%08lx, RCA 0x%04x\n", c->csd.csd_ver + 1,
           (unsigned)c->scr.sd_spec, (unsigned long)c->ocr, c->rca);
    printf("  SD status: allocation unit %u KB, discard %s\n", (unsigned)c->ssr.alloc_unit_kb,
           c->ssr.discard_support ? "supported" : "not supported");
    printf("  LDO channel %d: ON at %d mV (set by this firmware)\n", SD_LDO_CHANNEL,
           SD_LDO_MILLIVOLTS);
}

static void *sector_buf_alloc(size_t sectors)
{
    /* 128-byte alignment satisfies the SDMMC DMA for internal RAM (64) and PSRAM (128) */
    return heap_caps_aligned_calloc(128, 1, sectors * 512, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
}

static inline uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static inline uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t rd64(const uint8_t *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

typedef enum { FS_NONE, FS_EXFAT, FS_FAT32, FS_FAT16, FS_NTFS } fs_kind_t;

static fs_kind_t boot_sector_kind(const uint8_t *s)
{
    if (s[510] != 0x55 || s[511] != 0xAA) {
        return FS_NONE;
    }
    if (memcmp(s + 3, "EXFAT   ", 8) == 0) {
        return FS_EXFAT;
    }
    if (memcmp(s + 3, "NTFS    ", 8) == 0) {
        return FS_NTFS;
    }
    /* Only the first five bytes: formatters pad the type text with spaces or NULs (the 128 GB card
     * of 2026-11-21 had "FAT32\0\0\0"). A 16-bit FAT size of 0 with a 32-bit one set is FAT32. */
    if (memcmp(s + 82, "FAT32", 5) == 0 || (rd16(s + 17) == 0 && rd16(s + 22) == 0 && rd32(s + 36) != 0)) {
        return FS_FAT32;
    }
    if (memcmp(s + 54, "FAT1", 4) == 0) {
        return FS_FAT16;
    }
    return FS_NONE;
}

static void print_volume(const uint8_t *s, fs_kind_t kind, uint32_t part_start, uint32_t part_sectors,
                         const char *scheme, unsigned ptype)
{
    if (kind == FS_EXFAT) {
        const uint64_t vol_len = rd64(s + 72);
        const uint32_t fat_off = rd32(s + 80);
        const uint32_t fat_len = rd32(s + 84);
        const uint32_t heap_off = rd32(s + 88);
        const uint32_t clusters = rd32(s + 92);
        const uint32_t root = rd32(s + 96);
        const uint32_t serial = rd32(s + 100);
        const unsigned bps_shift = s[108];
        const unsigned spc_shift = s[109];
        const unsigned cluster_sectors = 1u << spc_shift;
        printf("  filesystem: exFAT, revision %u.%u, %u FAT(s), volume flags 0x%04x\n", s[105], s[104],
               s[110], rd16(s + 106));
        printf("  bytes/sector %u, cluster %u sectors = %u KB, %lu clusters, %u %% in use\n",
               1u << bps_shift, cluster_sectors, (cluster_sectors * (1u << bps_shift)) / 1024,
               (unsigned long)clusters, s[112]);
        printf("  volume length %llu sectors, FAT at +%lu (%lu sectors), cluster heap at +%lu, root cluster %lu\n",
               (unsigned long long)vol_len, (unsigned long)fat_off, (unsigned long)fat_len,
               (unsigned long)heap_off, (unsigned long)root);
        printf("  volume serial %04X-%04X\n", (unsigned)(serial >> 16), (unsigned)(serial & 0xFFFF));
        printf("L,scheme=%s,ptype=%02x,part_start=%lu,part_sectors=%lu,fs=exfat,cluster_sectors=%u,"
               "fat_start=%lu,fat_sectors=%lu,heap_start=%lu,clusters=%lu,root_cluster=%lu,serial=%08lX\n",
               scheme, ptype, (unsigned long)part_start, (unsigned long)part_sectors, cluster_sectors,
               (unsigned long)(part_start + fat_off), (unsigned long)fat_len,
               (unsigned long)(part_start + heap_off), (unsigned long)clusters, (unsigned long)root,
               (unsigned long)serial);
    } else if (kind == FS_FAT32 || kind == FS_FAT16) {
        const unsigned bps = rd16(s + 11);
        const unsigned spc = s[13];
        const unsigned reserved = rd16(s + 14);
        const unsigned nfats = s[16];
        const unsigned root_entries = rd16(s + 17);
        const uint32_t fat_len = (kind == FS_FAT32) ? rd32(s + 36) : rd16(s + 22);
        const uint32_t serial = (kind == FS_FAT32) ? rd32(s + 67) : rd32(s + 39);
        const uint32_t root_dir_sectors = (root_entries * 32u + (bps ? bps - 1 : 0)) / (bps ? bps : 512);
        const uint32_t heap_off = reserved + nfats * fat_len + root_dir_sectors;
        printf("  filesystem: %s, bytes/sector %u, cluster %u sectors = %u KB, %u FAT(s) of %lu sectors\n",
               kind == FS_FAT32 ? "FAT32" : "FAT12/16", bps, spc, (spc * bps) / 1024, nfats,
               (unsigned long)fat_len);
        printf("  FAT at +%u, data area at +%lu, volume serial %04X-%04X\n", reserved,
               (unsigned long)heap_off, (unsigned)(serial >> 16), (unsigned)(serial & 0xFFFF));
        printf("L,scheme=%s,ptype=%02x,part_start=%lu,part_sectors=%lu,fs=%s,cluster_sectors=%u,"
               "fat_start=%lu,fat_sectors=%lu,heap_start=%lu,clusters=0,root_cluster=%lu,serial=%08lX\n",
               scheme, ptype, (unsigned long)part_start, (unsigned long)part_sectors,
               kind == FS_FAT32 ? "fat32" : "fat16", spc, (unsigned long)(part_start + reserved),
               (unsigned long)(nfats * fat_len), (unsigned long)(part_start + heap_off),
               (unsigned long)(kind == FS_FAT32 ? rd32(s + 44) : 0), (unsigned long)serial);
    } else if (kind == FS_NTFS) {
        printf("  filesystem: NTFS (the Sync Module does not support it)\n");
        printf("L,scheme=%s,ptype=%02x,part_start=%lu,part_sectors=%lu,fs=ntfs\n", scheme, ptype,
               (unsigned long)part_start, (unsigned long)part_sectors);
    } else {
        printf("  filesystem: not recognised (no exFAT, FAT or NTFS boot sector)\n");
        printf("L,scheme=%s,ptype=%02x,part_start=%lu,part_sectors=%lu,fs=unknown\n", scheme, ptype,
               (unsigned long)part_start, (unsigned long)part_sectors);
    }
}

esp_err_t sd_card_print_layout(void)
{
    sdmmc_card_t *c = backing_card();
    if (c == NULL) {
        printf("no backing store\n");
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t *s = sector_buf_alloc(1);
    if (s == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = sdmmc_read_sectors(c, s, 0, 1);
    if (err != ESP_OK) {
        printf("reading sector 0 failed: %s (0x%x)\n", esp_err_to_name(err), err);
        free(s);
        return err;
    }

    printf("layout of the %s (%llu sectors), read-only inspection:\n", backing_name(),
           (unsigned long long)backing_sectors());
    if (s[510] != 0x55 || s[511] != 0xAA) {
        bool blank = true;
        for (int i = 0; i < 512; i++) {
            if (s[i] != 0x00 && s[i] != 0xFF) {
                blank = false;
                break;
            }
        }
        printf("  sector 0 has no 55 AA signature: %s\n",
               blank ? "blank (never formatted, or wiped)" : "unknown content");
        printf("L,scheme=none,fs=none\n");
        free(s);
        return ESP_OK;
    }

    fs_kind_t kind = boot_sector_kind(s);
    if (kind != FS_NONE) {
        printf("  partition scheme: none (the filesystem starts at sector 0, \"superfloppy\")\n");
        print_volume(s, kind, 0, (uint32_t)backing_sectors(), "superfloppy", 0);
        free(s);
        return ESP_OK;
    }

    /* MBR: four 16-byte entries at offset 446 */
    uint32_t first_start = 0;
    uint32_t first_len = 0;
    unsigned first_type = 0;
    bool gpt = false;
    printf("  partition scheme: MBR, disk signature %08lX\n", (unsigned long)rd32(s + 440));
    for (int i = 0; i < 4; i++) {
        const uint8_t *e = s + 446 + i * 16;
        const unsigned type = e[4];
        const uint32_t start = rd32(e + 8);
        const uint32_t len = rd32(e + 12);
        if (type == 0 && len == 0) {
            continue;
        }
        printf("    entry %d: type 0x%02X%s, start sector %lu (byte offset %llu), %lu sectors (%lu MB)%s\n",
               i + 1, type,
               type == 0x07 ? " (exFAT/NTFS)" : (type == 0x0C || type == 0x0B) ? " (FAT32)"
               : type == 0xEE ? " (GPT protective)" : (type == 0x06 || type == 0x0E) ? " (FAT16)" : "",
               (unsigned long)start, (unsigned long long)start * 512ULL, (unsigned long)len,
               (unsigned long)(len / 2048), (e[0] & 0x80) ? ", active" : "");
        if (type == 0xEE) {
            gpt = true;
        }
        if (first_len == 0) {
            first_start = start;
            first_len = len;
            first_type = type;
        }
    }

    const char *scheme = "mbr";
    if (gpt) {
        scheme = "gpt";
        err = sdmmc_read_sectors(c, s, 2, 1); /* first GPT entry array sector */
        if (err == ESP_OK) {
            first_start = (uint32_t)rd64(s + 32);
            first_len = (uint32_t)(rd64(s + 40) - rd64(s + 32) + 1);
            printf("  GPT: first partition starts at sector %lu, %lu sectors\n",
                   (unsigned long)first_start, (unsigned long)first_len);
        }
    }
    if (first_len == 0 || first_start >= backing_sectors()) {
        printf("  no usable partition entry\n");
        printf("L,scheme=%s,fs=none\n", scheme);
        free(s);
        return ESP_OK;
    }
    err = sdmmc_read_sectors(c, s, first_start, 1);
    if (err != ESP_OK) {
        printf("reading the boot sector at %lu failed: %s\n", (unsigned long)first_start,
               esp_err_to_name(err));
        free(s);
        return err;
    }
    print_volume(s, boot_sector_kind(s), first_start, first_len, scheme, first_type);
    free(s);
    return ESP_OK;
}

esp_err_t sd_card_dump_sectors(uint32_t lba, uint32_t count)
{
    sdmmc_card_t *c = backing_card();
    if (c == NULL) {
        printf("no backing store\n");
        return ESP_ERR_INVALID_STATE;
    }
    if (count == 0) {
        count = 1;
    }
    if (count > 8) {
        count = 8;
    }
    uint8_t *s = sector_buf_alloc(1);
    if (s == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = ESP_OK;
    for (uint32_t i = 0; i < count; i++) {
        const int64_t t0 = s1_now_us();
        err = sdmmc_read_sectors(c, s, lba + i, 1);
        const int64_t dt = s1_now_us() - t0;
        if (err != ESP_OK) {
            printf("sector %lu: read failed: %s (0x%x)\n", (unsigned long)(lba + i),
                   esp_err_to_name(err), err);
            break;
        }
        printf("sector %lu (read in %lld us):\n", (unsigned long)(lba + i), (long long)dt);
        for (int row = 0; row < 512; row += 16) {
            /* collapse runs of identical all-zero rows */
            bool zero = true;
            for (int k = 0; k < 16; k++) {
                if (s[row + k] != 0) {
                    zero = false;
                    break;
                }
            }
            if (zero && row != 0 && row != 496) {
                continue;
            }
            printf("  %03x:", row);
            for (int k = 0; k < 16; k++) {
                printf(" %02x", s[row + k]);
            }
            printf("  ");
            for (int k = 0; k < 16; k++) {
                const uint8_t ch = s[row + k];
                putchar((ch >= 0x20 && ch < 0x7F) ? ch : '.');
            }
            printf("\n");
        }
    }
    free(s);
    return err;
}
