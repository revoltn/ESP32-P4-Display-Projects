/* The emulated USB drive: esp_tinyusb 3.0.1 mass storage on the high-speed port, with the
 * mandatory safety settings of technical approach 3.6. */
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

/* Load the stored identity. Call once at boot. */
void usb_drive_init(void);

/* Print the safety settings this build was compiled with and stop the firmware if one of
 * the compile-time ones is wrong. Called at boot. */
void usb_drive_boot_selfcheck(void);

/* Expose the current backing store (sd_card.h) to the USB host. */
esp_err_t usb_drive_start(void);
/* Soft-disconnect, then remove the USB stack. Best effort: a reboot is the clean way. */
esp_err_t usb_drive_stop(void);
bool usb_drive_started(void);
/* A host has configured the drive (SET_CONFIGURATION seen) and has not left since. */
bool usb_drive_configured(void);
/* esp_timer time of the last ATTACHED event, 0 if none. */
int64_t usb_drive_last_attach_us(void);

/* tud_disconnect() / tud_connect(): the device leaves / rejoins the bus without a reset. */
esp_err_t usb_drive_soft_disconnect(void);
esp_err_t usb_drive_soft_connect(void);

/* Test hook: answer "not ready, medium not present" although the card is fine, as a card
 * reader with its card pulled would. With `present` true and `unit_attention` true the
 * next TEST UNIT READY reports "not ready to ready change, medium may have changed" once,
 * the signal a Linux USB gadget raises when its backing file is swapped. */
void usb_drive_set_medium(bool present, bool unit_attention);

usb_identity_t usb_drive_get_identity(void);
/* Stored in NVS; takes effect at the next "usb start". */
esp_err_t usb_drive_set_identity(usb_identity_t id);
const char *usb_drive_identity_name(usb_identity_t id);

/* Verbose logging: esp_tinyusb's own debug lines plus every TEST UNIT READY in the journal. */
void usb_drive_set_debug(bool on);

void usb_drive_print_status(void);
void usb_drive_print_scsi(void);
/* One line for the "status" command. */
void usb_drive_print_brief(void);

#ifdef __cplusplus
}
#endif
