/* The card transaction wrapper. See sd_gate.h.
 * SPDX-License-Identifier: MIT */
#include <inttypes.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "sd_protocol_defs.h"
#include "sdmmc_cmd.h"

#include "app.h"
#include "clip_scan.h"
#include "sd_gate.h"

static const char *TAG = "sd_gate";

#define JOURNAL_ENTRIES 256      /* 24 bytes each, PSRAM */

static bc_journal_t s_journal;
static bc_gate_t s_gate;
static portMUX_TYPE s_journal_mux = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE s_gate_mux = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE s_stat_mux = portMUX_INITIALIZER_UNLOCKED;

static esp_err_t (*s_inner)(int slot, sdmmc_command_t *cmd);
static volatile TaskHandle_t s_usb_task;
static sd_gate_stats_t s_st;
static uint32_t s_denied_logged;
static bool s_inited;

static void mux_lock(void *ctx)
{
    taskENTER_CRITICAL((portMUX_TYPE *)ctx);
}

static void mux_unlock(void *ctx)
{
    taskEXIT_CRITICAL((portMUX_TYPE *)ctx);
}

void sd_gate_init(void)
{
    if (s_inited) {
        return;
    }
    bc_jentry_t *ring = heap_caps_calloc(JOURNAL_ENTRIES, sizeof(bc_jentry_t), MALLOC_CAP_SPIRAM);
    if (ring == NULL) {
        ring = heap_caps_calloc(JOURNAL_ENTRIES, sizeof(bc_jentry_t), MALLOC_CAP_DEFAULT);
    }
    const bc_lock_t jlock = { .lock = mux_lock, .unlock = mux_unlock, .ctx = &s_journal_mux };
    const bc_lock_t glock = { .lock = mux_lock, .unlock = mux_unlock, .ctx = &s_gate_mux };
    /* With no storage the journal cannot prove anything: every question answers "unknown",
     * which blink_core treats as "assume the worst" (no clip becomes ready). */
    bc_journal_init(&s_journal, ring, ring != NULL ? JOURNAL_ENTRIES : 0, &jlock, app_now_ms());
    bc_gate_init(&s_gate, &s_journal, false, &glock);
    s_st.last_host_write_ms = -1;
    s_inited = true;
}

bc_journal_t *sd_gate_journal(void)
{
    return &s_journal;
}

void sd_gate_set_byte_addressed(bool byte_addressed)
{
    taskENTER_CRITICAL(&s_gate_mux);
    s_gate.byte_addressed = byte_addressed;
    taskEXIT_CRITICAL(&s_gate_mux);
}

void sd_gate_set_usb_task(TaskHandle_t task)
{
    s_usb_task = task;
}

static bool is_data_cmd(uint32_t op)
{
    return op == MMC_READ_BLOCK_SINGLE || op == MMC_READ_BLOCK_MULTIPLE || op == MMC_WRITE_BLOCK_SINGLE ||
           op == MMC_WRITE_BLOCK_MULTIPLE;
}

/* The function installed as card->host.do_transaction. Runs in the calling task: esp_tinyusb's
 * storage task for the Sync Module's commands, the scan and upload tasks for ours. */
static esp_err_t gated_do_transaction(int slot, sdmmc_command_t *cmd)
{
    if (s_inner == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    const TaskHandle_t cur = xTaskGetCurrentTaskHandle();
    const TaskHandle_t usb = s_usb_task;
    const bc_ms_t now = app_now_ms();
    bc_sd_cmd_t c = {
        .opcode = (uint8_t)cmd->opcode,
        .arg = cmd->arg,
        .blocks = (cmd->data != NULL && cmd->datalen > 0) ? (uint32_t)((cmd->datalen + 511) / 512) : 0,
        .data_to_card = cmd->data != NULL && cmd->datalen > 0 && (cmd->flags & SCF_CMD_READ) == 0,
    };
    const bc_origin_t origin = (usb != NULL && cur == usb) ? BC_ORIGIN_USB : BC_ORIGIN_DEVICE;

    if (bc_gate_check(&s_gate, &c, origin, now) == BC_GATE_DENY) {
        cmd->error = ESP_ERR_NOT_ALLOWED;
        if (s_denied_logged < 20) {
            s_denied_logged++;
            ESP_LOGE(TAG, "WRITE GATE: refused CMD%u arg %" PRIu32 " (%" PRIu32 " blocks) from task \"%s\"",
                     (unsigned)cmd->opcode, cmd->arg, c.blocks, pcTaskGetName(cur));
        }
        return ESP_ERR_NOT_ALLOWED;
    }

    const int64_t t0 = esp_timer_get_time();
    const esp_err_t ret = s_inner(slot, cmd);
    const uint32_t dur = (uint32_t)(esp_timer_get_time() - t0);
    const esp_err_t err = ret != ESP_OK ? ret : cmd->error;

    if (is_data_cmd(cmd->opcode)) {
        taskENTER_CRITICAL(&s_stat_mux);
        s_st.data_cmds++;
        if (dur > s_st.max_cmd_us) {
            s_st.max_cmd_us = dur;
        }
        if (err == ESP_ERR_TIMEOUT) {
            s_st.io_err_timeout++;
        } else if (err == ESP_ERR_INVALID_CRC) {
            s_st.io_err_crc++;
        } else if (err != ESP_OK) {
            s_st.io_err_other++;
        }
        if (origin == BC_ORIGIN_USB && c.data_to_card && err == ESP_OK) {
            s_st.last_host_write_ms = (int64_t)now;
        }
        taskEXIT_CRITICAL(&s_stat_mux);
        clip_scan_on_card_io(err == ESP_OK);
    }
    return ret;
}

void sd_gate_wrap_host(sdmmc_host_t *host)
{
    if (host->do_transaction == gated_do_transaction) {
        return;
    }
    s_inner = host->do_transaction;
    host->do_transaction = gated_do_transaction;
}

void sd_gate_get_stats(sd_gate_stats_t *out)
{
    taskENTER_CRITICAL(&s_stat_mux);
    *out = s_st;
    taskEXIT_CRITICAL(&s_stat_mux);
    bc_gate_get_stats(&s_gate, &out->gate);
}
