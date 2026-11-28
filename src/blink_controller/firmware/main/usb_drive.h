/* The emulated USB drive: esp_tinyusb 3.0.1 mass storage on the high-speed port, with the
 * mandatory safety settings of technical approach 3.6, asserted at boot.
 * SPDX-License-Identifier: MIT
 *
 * Ported from spikes/s1_usb_sd/main/usb_drive.c (built, flashed and smoke-tested on this
 * board). Kept: the configuration and its asserts, the explicit MSC driver install before
 * the storage, the -Wl,--wrap interception of four MSC callbacks, the SCSI observers and the
 * three identities. Changed: bus events feed the drive state machine (clip_scan.c); the
 * identity and the "medium may have changed" signal come from Kconfig with an NVS override
 * (the spike S2 switches); console printing is reduced to status getters. */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    USB_ID_DEFAULT = 0, /* Espressif VID, self-powered configuration, MAC serial, own INQUIRY strings */
    USB_ID_SANDISK,     /* 0781:5571 "SanDisk Cruzer Fit": the S2 fallback identity (code study A37) */
    USB_ID_STOCK,       /* esp_tinyusb's untouched default descriptors and INQUIRY strings */
} usb_identity_t;

typedef struct {
    bool     started;
    bool     configured;        /* a host has configured the drive and not left since */
    bool     suspended;
    bool     soft_disconnected;
    bool     high_speed;        /* speed of the last attach */
    usb_identity_t identity;
    bool     ua_on_attach;
    uint32_t attaches, detaches, suspends, resumes;
    uint32_t tripwire;          /* esp_tinyusb's storage event ran: must stay 0 */
    int64_t  start_ms;          /* ms after reset when USB was started; -1 = not started */
    int64_t  last_attach_ms;    /* -1 = never */
    int64_t  enum_ms;           /* start/connect to configured, last time */
    uint32_t scsi_reads, scsi_writes, tur_ready, tur_not_ready, unsupported;
    uint8_t  prevent_removal;
} usb_drive_status_t;

/* Load the identity and the "medium changed" option (settings). Call once at boot. */
void usb_drive_init(void);

/* Print the safety settings and stop the firmware if one of them is wrong. Called at boot,
 * before the card is exposed. */
void usb_drive_boot_selfcheck(void);

/* Expose the card (sd_card_handle()) to the USB host. Asserts the settings on the exact
 * structures handed to esp_tinyusb, then reads the storage's mount point back. */
esp_err_t usb_drive_start(void);
bool usb_drive_started(void);

/* tud_disconnect() / tud_connect(). The disconnect also reports "detached" to the drive state
 * machine (TinyUSB may not call its own unmount callback for a soft disconnect). */
esp_err_t usb_drive_soft_disconnect(void);
esp_err_t usb_drive_soft_connect(void);

/* Test hook (S2): answer "not ready, medium not present" although the card is fine. With
 * present and unit_attention, the next TEST UNIT READY reports "medium may have changed" once. */
void usb_drive_set_medium(bool present, bool unit_attention);

/* esp_tinyusb's own debug lines plus every TEST UNIT READY in the journal. */
void usb_drive_set_debug(bool on);

void usb_drive_get_status(usb_drive_status_t *out);
const char *usb_drive_identity_name(usb_identity_t id);
void usb_drive_print_status(void);
void usb_drive_print_scsi(void);

#ifdef __cplusplus
}
#endif
