/* microSD card on SDMMC slot 0, raw. See sd_card.h.
 * SPDX-License-Identifier: MIT
 *
 * Bring-up order, exactly as technical approach 2.3 and spike S1:
 *   1. LDO channel 4 through sd_pwr_ctrl_new_on_chip_ldo(), 3.3 V
 *   2. sdmmc_host_init(), sdmmc_host_init_slot(SDMMC_HOST_SLOT_0), sdmmc_card_init()
 * esp_hosted's start-up constructor has normally initialised the SDMMC host already (slot 1,
 * the Wi-Fi coprocessor); sdmmc_host_init() then returns ESP_OK. */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/sdmmc_host.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sd_protocol_defs.h"
#include "sd_pwr_ctrl.h"
#include "sd_pwr_ctrl_by_on_chip_ldo.h"
#include "sdkconfig.h"
#include "sdmmc_cmd.h"

#include "evlog.h"
#include "sd_card.h"
#include "sd_gate.h"

static const char *TAG = "sd_card";

#define SD_LDO_CHANNEL     4
#define SD_LDO_MILLIVOLTS  3300
#define SD_POWER_SETTLE_MS 60     /* the SD specification allows a 35 ms supply ramp */
#define SD_POWER_OFF_MS    300
#define SD_LOCK_WAIT_MS    5000

static sd_pwr_ctrl_handle_t s_pwr;
static bool s_slot_inited;
static sdmmc_card_t *s_card;          /* allocated once, never freed */
static volatile bool s_ready;
static SemaphoreHandle_t s_mtx;       /* our own reads vs. re-initialisation */
static sd_card_info_t s_info;
static bc_blkdev_t s_blk;

static int blk_read(void *ctx, uint32_t lba, uint32_t count, void *buf);

static esp_err_t power_on(void)
{
    if (s_pwr != NULL) {
        return ESP_OK;
    }
    const sd_pwr_ctrl_ldo_config_t ldo_cfg = { .ldo_chan_id = SD_LDO_CHANNEL };
    /* The driver acquires the channel with a start value of 0 mV, so IDF prints
     * "ldo: The voltage value 0 is out of the recommended range". Expected. */
    esp_err_t err = sd_pwr_ctrl_new_on_chip_ldo(&ldo_cfg, &s_pwr);
    if (err != ESP_OK) {
        s_pwr = NULL;
        ESP_LOGE(TAG, "LDO channel %d: %s", SD_LDO_CHANNEL, esp_err_to_name(err));
        return err;
    }
    err = sd_pwr_ctrl_set_io_voltage(s_pwr, SD_LDO_MILLIVOLTS);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "LDO channel %d: setting %d mV failed: %s", SD_LDO_CHANNEL, SD_LDO_MILLIVOLTS,
                 esp_err_to_name(err));
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(SD_POWER_SETTLE_MS));
    return ESP_OK;
}

static void power_off(void)
{
    if (s_pwr != NULL) {
        sd_pwr_ctrl_del_on_chip_ldo(s_pwr);
        s_pwr = NULL;
        vTaskDelay(pdMS_TO_TICKS(SD_POWER_OFF_MS));   /* let the socket supply fall */
    }
}

/* Host, slot and card. The caller holds s_mtx. */
static esp_err_t bring_up(void)
{
    const int64_t t0 = esp_timer_get_time();
    esp_err_t err = power_on();
    if (err != ESP_OK) {
        return err;
    }
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_0;
    host.max_freq_khz = CONFIG_BLINK_SD_FREQ_KHZ;
    host.pwr_ctrl_handle = s_pwr;
    host.flags &= ~SDMMC_HOST_FLAG_8BIT;      /* four data lines are wired */

    err = sdmmc_host_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "sdmmc_host_init: %s", esp_err_to_name(err));
        return err;
    }
    /* Slot 0 uses the dedicated IOMUX pins: CLK 43, CMD 44, D0-D3 39-42. */
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4;
    slot.cd = SDMMC_SLOT_NO_CD;
    slot.wp = SDMMC_SLOT_NO_WP;
    slot.flags = SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    err = sdmmc_host_init_slot(SDMMC_HOST_SLOT_0, &slot);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "sdmmc_host_init_slot(0): %s", esp_err_to_name(err));
        return err;
    }
    s_slot_inited = true;

    if (s_card == NULL) {
        s_card = heap_caps_calloc(1, sizeof(sdmmc_card_t), MALLOC_CAP_INTERNAL);
        if (s_card == NULL) {
            return ESP_ERR_NO_MEM;
        }
    } else {
        memset(s_card, 0, sizeof(*s_card));
    }
    /* The wrapper goes in first so the init commands pass the gate too (they are all
     * "other" commands: no data written). */
    sd_gate_wrap_host(&host);
    err = sdmmc_card_init(&host, s_card);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "card init failed: %s (0x%x). Card missing or not latched? (0x107 = no answer)",
                 esp_err_to_name(err), err);
        sdmmc_host_deinit_slot(SDMMC_HOST_SLOT_0);
        s_slot_inited = false;
        return err;
    }
    const bool sdhc = (s_card->ocr & SD_OCR_SDHC_CAP) != 0;
    sd_gate_set_byte_addressed(!sdhc);
    s_blk.sector_count = (uint32_t)s_card->csd.capacity;

    int real_khz = 0;
    if (s_card->host.get_real_freq != NULL) {
        s_card->host.get_real_freq(s_card->host.slot, &real_khz);
    }
    s_info.ready = true;
    s_info.sdhc = sdhc;
    strlcpy(s_info.name, s_card->cid.name, sizeof(s_info.name));
    s_info.sectors = (uint64_t)(uint32_t)s_card->csd.capacity;
    s_info.freq_khz = real_khz;
    s_info.width = 1 << s_card->log_bus_width;
    s_info.init_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    return ESP_OK;
}

static void ensure_mutex(void)
{
    if (s_mtx == NULL) {
        s_mtx = xSemaphoreCreateMutex();
        s_blk.ctx = NULL;
        s_blk.read = blk_read;
    }
}

static void record(esp_err_t err)
{
    s_info.last_err = err;
    if (err == ESP_OK) {
        s_info.inits++;
    } else {
        s_info.failures++;
        s_info.ready = false;
    }
}

esp_err_t sd_card_init(void)
{
    ensure_mutex();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    esp_err_t err = s_ready ? ESP_OK : bring_up();
    record(err);
    s_ready = (err == ESP_OK);
    xSemaphoreGive(s_mtx);
    if (err == ESP_OK) {
        evlog(EV_SD, "card %s %lu MB, %d kHz %d-bit, %lu ms", s_info.name,
              (unsigned long)(s_info.sectors / 2048), s_info.freq_khz, s_info.width, (unsigned long)s_info.init_ms);
    } else {
        evlog_warn(EV_SD, "card init failed: 0x%x", err);
    }
    return err;
}

esp_err_t sd_card_reinit(void)
{
    ensure_mutex();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_ready = false;
    s_info.ready = false;
    if (s_slot_inited) {
        /* Slot-scoped: the host stays up for slot 1 (the Wi-Fi coprocessor). */
        sdmmc_host_deinit_slot(SDMMC_HOST_SLOT_0);
        s_slot_inited = false;
    }
    power_off();
    esp_err_t err = bring_up();
    record(err);
    s_ready = (err == ESP_OK);
    xSemaphoreGive(s_mtx);
    if (err == ESP_OK) {
        evlog(EV_SD, "card re-initialised (%lu ms)", (unsigned long)s_info.init_ms);
    } else {
        evlog_warn(EV_SD, "card re-init failed: 0x%x", err);
    }
    return err;
}

bool sd_card_ready(void)
{
    return s_ready;
}

sdmmc_card_t *sd_card_handle(void)
{
    return s_card != NULL && s_info.inits > 0 ? s_card : NULL;
}

static int blk_read(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    (void)ctx;
    if (s_mtx == NULL || xSemaphoreTake(s_mtx, pdMS_TO_TICKS(SD_LOCK_WAIT_MS)) != pdTRUE) {
        return -1;
    }
    int rc = -1;
    if (s_ready && s_card != NULL) {
        /* A buffer that does not satisfy the DMA alignment rule is bounced sector by sector
         * by the driver; the upload's chunk buffer is aligned so whole runs go direct. */
        rc = sdmmc_read_sectors(s_card, buf, lba, count) == ESP_OK ? 0 : -1;
    }
    xSemaphoreGive(s_mtx);
    return rc;
}

const bc_blkdev_t *sd_card_blkdev(void)
{
    ensure_mutex();
    return &s_blk;
}

void sd_card_get_info(sd_card_info_t *out)
{
    *out = s_info;
    out->ready = s_ready;
}

void sd_card_print_info(void)
{
    sd_card_info_t i;
    sd_card_get_info(&i);
    printf("card: %s; inits %lu, failures %lu, last result %s\n", i.ready ? "ready" : "NOT ready",
           (unsigned long)i.inits, (unsigned long)i.failures, esp_err_to_name(i.last_err));
    if (i.inits == 0) {
        return;
    }
    printf("  name \"%s\", %llu sectors = %llu MB, %s\n", i.name, (unsigned long long)i.sectors,
           (unsigned long long)(i.sectors / 2048), i.sdhc ? "SDHC/SDXC (block addressed)" : "SDSC (byte addressed)");
    printf("  bus %d kHz, %d-bit (asked for %d kHz); last init took %lu ms; LDO channel %d at %d mV\n",
           i.freq_khz, i.width, CONFIG_BLINK_SD_FREQ_KHZ, (unsigned long)i.init_ms, SD_LDO_CHANNEL,
           SD_LDO_MILLIVOLTS);
    if (s_card != NULL) {
        printf("  CID manufacturer 0x%02x OEM 0x%04x serial 0x%08x date %d-%02d; allocation unit %u KB\n",
               s_card->cid.mfg_id, s_card->cid.oem_id, (unsigned)s_card->cid.serial,
               2000 + ((s_card->cid.date >> 4) & 0xFF), s_card->cid.date & 0xF, (unsigned)s_card->ssr.alloc_unit_kb);
    }
}

void sd_card_print_layout(void)
{
    bc_volume_t vol;
    bc_err_t err = bc_volume_probe(&s_blk, &vol);
    if (err != BC_OK) {
        printf("layout: card not readable (%s)\n", bc_err_str(err));
        return;
    }
    printf("layout (read-only): scheme %s", bc_pt_scheme_str(vol.scheme));
    if (vol.part_index >= 0) {
        printf(", partition %d type 0x%02X", vol.part_index + 1, vol.mbr[vol.part_index].type);
    }
    printf(", volume at sector %lu, %lu sectors\n", (unsigned long)vol.part_start, (unsigned long)vol.part_sectors);
    if (vol.vbr.fs_type == BC_FS_NONE) {
        printf("  no FAT/exFAT volume: the Sync Module has not formatted this card (or it is foreign)\n");
        return;
    }
    printf("  %s, serial %08lX, cluster %lu sectors (%lu KB), %lu clusters\n", bc_fs_type_str(vol.vbr.fs_type),
           (unsigned long)vol.vbr.serial, (unsigned long)vol.vbr.sectors_per_cluster,
           (unsigned long)(vol.vbr.sectors_per_cluster / 2), (unsigned long)vol.vbr.cluster_count);
}
