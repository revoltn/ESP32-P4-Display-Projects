/* USB host on the spare full-speed socket: sees what is plugged in and says whether this
 * firmware can use it (2026-11-22, a USB Wi-Fi dongle as a second network path).
 * SPDX-License-Identifier: MIT
 *
 * Which socket: the one the board's silkscreen calls "High speed USB" (it is the P4's
 * USB-Serial/JTAG port; the real high-speed port carries the Sync Module's drive). The console
 * runs on the CH340 UART socket, so that socket is free. Its pins are FSLS PHY 0, which belongs
 * to USB-Serial/JTAG by default; usb_host_port swaps the PHYs so the full-speed OTG controller
 * (OTG 1.1, peripheral_map BIT1) drives PHY 0 as a host. The secondary console on
 * USB-Serial/JTAG goes quiet from then on. The high-speed controller (the Sync Module's drive,
 * TinyUSB) is a separate controller and PHY and is not touched.
 *
 * What it can use: a generic driver exists only for USB network devices that follow a class
 * standard: CDC-ECM, CDC-NCM and RNDIS (USB Ethernet adapters, phone tethering, 4G sticks,
 * travel routers in client mode). Ordinary USB Wi-Fi adapters (Realtek, MediaTek, Atheros
 * chips; vendor class 0xFF) need a chip-specific driver and firmware that does not exist for
 * ESP-IDF: they are recognised and reported as such, not used. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    USBH_KIND_NONE = 0,
    USBH_KIND_NET_ECM,        /* usable class: CDC-ECM */
    USBH_KIND_NET_NCM,        /* usable class: CDC-NCM */
    USBH_KIND_NET_RNDIS,      /* usable class: RNDIS */
    USBH_KIND_WIFI_VENDOR,    /* a Wi-Fi chip with a vendor protocol: no driver */
    USBH_KIND_STORAGE,        /* mass storage (many Wi-Fi dongles start as a "driver CD") */
    USBH_KIND_HUB,
    USBH_KIND_OTHER,
} usbh_kind_t;

typedef struct {
    bool        started;      /* the host library is installed */
    bool        present;      /* a device is attached now */
    uint16_t    vid, pid;
    uint8_t     speed;        /* 0 low, 1 full, 2 high */
    usbh_kind_t kind;
    char        maker[32];
    char        product[48];
    uint32_t    attaches;
} usbh_status_t;

/* Install the host on the spare socket (after the drive and Wi-Fi are up). Logs and returns
 * false if it cannot; nothing else depends on it. */
bool usb_host_port_start(void);
void usb_host_port_get(usbh_status_t *out);
const char *usb_host_port_kind_str(usbh_kind_t k);
/* true for the kinds a class driver could use as a network path */
bool usb_host_port_kind_is_net(usbh_kind_t k);
/* Console "usb host": the survey, with every interface of the attached device. */
void usb_host_port_print(void);

#ifdef __cplusplus
}
#endif
