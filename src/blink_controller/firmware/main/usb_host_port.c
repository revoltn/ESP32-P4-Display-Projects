/* USB host on the spare full-speed socket. See usb_host_port.h.
 * SPDX-License-Identifier: MIT
 *
 * Host plumbing after src/bedside_clock/main/usb_audio.c (same author): one library daemon
 * task and one client task; the client callback only records, the work happens in the client
 * task. A device is kept open while attached so its removal arrives as DEV_GONE. */
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "hal/usb_wrap_ll.h"
#include "soc/usb_serial_jtag_struct.h"
#include "soc/usb_wrap_struct.h"
#include "usb/usb_helpers.h"
#include "usb/usb_host.h"

#include "evlog.h"
#include "usb_host_port.h"

static const char *TAG = "usb_host";

#define MAX_IFACES 8

typedef struct {
    uint8_t num, cls, sub, proto;
} iface_t;

static usbh_status_t s_st;
static iface_t s_if[MAX_IFACES];
static unsigned s_if_n;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static usb_host_client_handle_t s_client;
static usb_device_handle_t s_dev;
static volatile uint8_t s_new_addr;
static volatile bool s_gone;

/* Chip and brand makers whose vendor-class (0xFF) devices are, in practice, Wi-Fi adapters. */
static const struct { uint16_t vid; const char *name; } WIFI_VENDORS[] = {
    { 0x0BDA, "Realtek" }, { 0x148F, "Ralink/MediaTek" }, { 0x0E8D, "MediaTek" }, { 0x0CF3, "Atheros" },
    { 0x2357, "TP-Link" }, { 0x7392, "Edimax" }, { 0x2001, "D-Link" }, { 0x0846, "Netgear" },
    { 0x13B1, "Linksys" }, { 0x0B05, "ASUS" }, { 0x2604, "Tenda" }, { 0x2C4E, "Mercusys" },
    { 0x0411, "Buffalo" }, { 0x050D, "Belkin" }, { 0x7A69, "Wi-Fi (no-name)" }, { 0x8086, "Intel" },
};

const char *usb_host_port_kind_str(usbh_kind_t k)
{
    switch (k) {
    case USBH_KIND_NET_ECM:     return "USB network (CDC-ECM)";
    case USBH_KIND_NET_NCM:     return "USB network (CDC-NCM)";
    case USBH_KIND_NET_RNDIS:   return "USB network (RNDIS)";
    case USBH_KIND_WIFI_VENDOR: return "Wi-Fi chip, vendor driver only";
    case USBH_KIND_STORAGE:     return "storage (driver-CD mode?)";
    case USBH_KIND_HUB:         return "hub";
    case USBH_KIND_OTHER:       return "other";
    default:                    return "none";
    }
}

bool usb_host_port_kind_is_net(usbh_kind_t k)
{
    return k == USBH_KIND_NET_ECM || k == USBH_KIND_NET_NCM || k == USBH_KIND_NET_RNDIS;
}

static const char *wifi_vendor(uint16_t vid)
{
    for (size_t i = 0; i < sizeof(WIFI_VENDORS) / sizeof(WIFI_VENDORS[0]); i++) {
        if (WIFI_VENDORS[i].vid == vid) {
            return WIFI_VENDORS[i].name;
        }
    }
    return NULL;
}

/* string descriptors are UTF-16; keep printable ASCII (journal, JSON and LVGL safe) */
static void narrow(char *dst, size_t cap, const usb_str_desc_t *s)
{
    size_t n = 0;
    if (s != NULL) {
        size_t chars = (s->bLength > 2) ? (size_t)(s->bLength - 2) / 2 : 0;
        for (size_t i = 0; i < chars && n + 1 < cap; i++) {
            uint16_t c = s->wData[i];
            dst[n++] = (c >= 0x20 && c < 0x7F) ? (char)c : '.';
        }
    }
    dst[n] = '\0';
}

/* The device's kind from its interfaces (the device class is often 0 or 0xEF "see interfaces"). */
static usbh_kind_t classify(uint16_t vid, uint8_t dev_class, const iface_t *ifs, unsigned n)
{
    if (dev_class == USB_CLASS_HUB) {
        return USBH_KIND_HUB;
    }
    bool vendor = dev_class == 0xFF, storage = false;
    for (unsigned i = 0; i < n; i++) {
        const iface_t *f = &ifs[i];
        if (f->cls == 0x02 && f->sub == 0x06) {
            return USBH_KIND_NET_ECM;
        }
        if (f->cls == 0x02 && f->sub == 0x0D) {
            return USBH_KIND_NET_NCM;
        }
        if ((f->cls == 0x02 && f->sub == 0x02 && f->proto == 0xFF) || (f->cls == 0xE0 && f->sub == 0x01 && f->proto == 0x03) ||
            (f->cls == 0xEF && f->sub == 0x04 && f->proto == 0x01)) {
            return USBH_KIND_NET_RNDIS;
        }
        if (f->cls == 0x08) {
            storage = true;
        }
        if (f->cls == 0xFF) {
            vendor = true;
        }
    }
    if (vendor && wifi_vendor(vid) != NULL) {
        return USBH_KIND_WIFI_VENDOR;
    }
    if (storage) {
        return USBH_KIND_STORAGE;
    }
    return USBH_KIND_OTHER;
}

static void survey(uint8_t addr)
{
    if (s_dev != NULL) {
        ESP_LOGW(TAG, "a second device (address %u) is ignored", addr);
        return;
    }
    usb_device_handle_t dev;
    esp_err_t err = usb_host_device_open(s_client, addr, &dev);
    if (err != ESP_OK) {
        evlog_warn(EV_USB, "usb host: device %u not opened: %s", addr, esp_err_to_name(err));
        return;
    }
    const usb_device_desc_t *dd = NULL;
    const usb_config_desc_t *cd = NULL;
    usb_device_info_t info;
    if (usb_host_get_device_descriptor(dev, &dd) != ESP_OK || usb_host_device_info(dev, &info) != ESP_OK) {
        usb_host_device_close(s_client, dev);
        evlog_warn(EV_USB, "usb host: device %u: no descriptor", addr);
        return;
    }
    iface_t ifs[MAX_IFACES];
    unsigned n = 0;
    if (usb_host_get_active_config_descriptor(dev, &cd) == ESP_OK && cd != NULL) {
        int off = 0;
        const usb_standard_desc_t *d = (const usb_standard_desc_t *)cd;
        while ((d = usb_parse_next_descriptor_of_type(d, cd->wTotalLength, USB_B_DESCRIPTOR_TYPE_INTERFACE, &off)) !=
                   NULL &&
               n < MAX_IFACES) {
            const usb_intf_desc_t *in = (const usb_intf_desc_t *)d;
            if (in->bAlternateSetting == 0) {
                ifs[n++] = (iface_t){ in->bInterfaceNumber, in->bInterfaceClass, in->bInterfaceSubClass,
                                      in->bInterfaceProtocol };
            }
        }
    }
    usbh_status_t st = { 0 };
    st.started = true;
    st.present = true;
    st.vid = dd->idVendor;
    st.pid = dd->idProduct;
    st.speed = info.speed == USB_SPEED_LOW ? 0 : (info.speed == USB_SPEED_FULL ? 1 : 2);
    narrow(st.maker, sizeof(st.maker), info.str_desc_manufacturer);
    narrow(st.product, sizeof(st.product), info.str_desc_product);
    if (st.maker[0] == '\0') {
        const char *w = wifi_vendor(st.vid);
        strlcpy(st.maker, w != NULL ? w : "?", sizeof(st.maker));
    }
    st.kind = classify(st.vid, dd->bDeviceClass, ifs, n);
    taskENTER_CRITICAL(&s_mux);
    st.attaches = s_st.attaches + 1;
    s_st = st;
    memcpy(s_if, ifs, sizeof(ifs[0]) * n);
    s_if_n = n;
    taskEXIT_CRITICAL(&s_mux);
    s_dev = dev;   /* kept open: removal arrives as DEV_GONE */

    /* the journal keeps 95 characters */
    evlog(EV_USB, "usb host: %04x:%04x %.14s \"%.18s\": %s", st.vid, st.pid, st.maker, st.product,
          usb_host_port_kind_str(st.kind));
    if (usb_host_port_kind_is_net(st.kind)) {
        evlog_warn(EV_USB, "usb host: a network class this firmware can drive; the uplink is not built yet");
    } else if (st.kind == USBH_KIND_WIFI_VENDOR) {
        evlog_warn(EV_USB, "usb host: no ESP32 driver exists for this Wi-Fi chip; not used");
    }
}

static void client_cb(const usb_host_client_event_msg_t *msg, void *arg)
{
    (void)arg;
    if (msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
        s_new_addr = msg->new_dev.address;
    } else if (msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE) {
        s_gone = true;
    }
}

static void lib_task(void *arg)
{
    (void)arg;
    for (;;) {
        uint32_t flags = 0;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
        if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            usb_host_device_free_all();
        }
    }
}

static void client_task(void *arg)
{
    (void)arg;
    for (;;) {
        usb_host_client_handle_events(s_client, pdMS_TO_TICKS(1000));
        uint8_t addr = s_new_addr;
        if (addr != 0) {
            s_new_addr = 0;
            survey(addr);
        }
        if (s_gone) {
            s_gone = false;
            if (s_dev != NULL) {
                usb_host_device_close(s_client, s_dev);
                s_dev = NULL;
            }
            taskENTER_CRITICAL(&s_mux);
            s_st.present = false;
            s_if_n = 0;
            uint16_t vid = s_st.vid, pid = s_st.pid;
            taskEXIT_CRITICAL(&s_mux);
            evlog(EV_USB, "usb host: %04x:%04x removed", vid, pid);
        }
    }
}

bool usb_host_port_start(void)
{
    if (s_st.started) {
        return true;
    }
    /* Hand FSLS PHY 0 (the spare socket's pins) to the full-speed OTG controller. First take
     * USB-Serial/JTAG off its pads and drop its D+ pull-up, so it does not drive PHY 1's pins
     * after the swap. */
    USB_SERIAL_JTAG.conf0.pad_pull_override = 1;
    USB_SERIAL_JTAG.conf0.dp_pullup = 0;
    USB_SERIAL_JTAG.conf0.usb_pad_enable = 0;
    usb_wrap_ll_phy_select(&USB_WRAP, 0);

    const usb_host_config_t cfg = {
        .intr_flags = ESP_INTR_FLAG_LOWMED,
        .peripheral_map = BIT1,     /* the full-speed controller (OTG 1.1) */
    };
    esp_err_t err = usb_host_install(&cfg);
    if (err != ESP_OK) {
        evlog_warn(EV_USB, "usb host: not started: %s", esp_err_to_name(err));
        return false;
    }
    if (xTaskCreate(lib_task, "usbh_lib", 3072, NULL, 4, NULL) != pdPASS) {
        evlog_warn(EV_USB, "usb host: no task");
        return false;
    }
    const usb_host_client_config_t ccfg = {
        .is_synchronous = false,
        .max_num_event_msg = 5,
        .async = { .client_event_callback = client_cb, .callback_arg = NULL },
    };
    err = usb_host_client_register(&ccfg, &s_client);
    if (err != ESP_OK || xTaskCreate(client_task, "usbh_client", 4096, NULL, 4, NULL) != pdPASS) {
        evlog_warn(EV_USB, "usb host: client not registered: %s", esp_err_to_name(err));
        return false;
    }
    s_st.started = true;
    ESP_LOGI(TAG, "host on the spare full-speed socket");
    return true;
}

void usb_host_port_get(usbh_status_t *out)
{
    taskENTER_CRITICAL(&s_mux);
    *out = s_st;
    taskEXIT_CRITICAL(&s_mux);
}

void usb_host_port_print(void)
{
    usbh_status_t st;
    iface_t ifs[MAX_IFACES];
    unsigned n;
    taskENTER_CRITICAL(&s_mux);
    st = s_st;
    n = s_if_n;
    memcpy(ifs, s_if, sizeof(ifs[0]) * n);
    taskEXIT_CRITICAL(&s_mux);
    if (!st.started) {
        printf("usb host: not started (see the journal)\n");
        return;
    }
    if (!st.present) {
        printf("usb host: nothing attached on the spare socket (%lu attaches since boot)\n", (unsigned long)st.attaches);
        if (st.vid != 0) {
            printf("  last: %04x:%04x %s \"%s\": %s\n", st.vid, st.pid, st.maker, st.product,
                   usb_host_port_kind_str(st.kind));
        }
        return;
    }
    static const char *const SPEED[] = { "low", "full", "high" };
    printf("usb host: %04x:%04x %s \"%s\", %s speed\n  kind: %s%s\n", st.vid, st.pid, st.maker, st.product,
           SPEED[st.speed > 2 ? 2 : st.speed], usb_host_port_kind_str(st.kind),
           usb_host_port_kind_is_net(st.kind) ? " (usable class; uplink not built yet)"
           : st.kind == USBH_KIND_WIFI_VENDOR ? " (no ESP32 driver exists)" : "");
    for (unsigned i = 0; i < n; i++) {
        printf("  interface %u: class %02x subclass %02x protocol %02x\n", ifs[i].num, ifs[i].cls, ifs[i].sub,
               ifs[i].proto);
    }
}
