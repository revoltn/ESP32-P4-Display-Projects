/* USB mass-storage drive on the ESP32-P4 high-speed port, esp_tinyusb 3.0.1. See usb_drive.h.
 * SPDX-License-Identifier: MIT
 *
 * Provenance: ported from spikes/s1_usb_sd/main/usb_drive.c in this repository (MIT, same
 * author). The safety configuration, its asserts and the start sequence are unchanged.
 *
 * Mandatory configuration (technical approach 3.6), all of it set in fill_configs() and
 * checked before anything is installed:
 *
 *   storage mount point        USB            the host owns the volume
 *   fat_fs.do_not_format       true           otherwise an unreadable card is reformatted
 *   user_flags.auto_mount_off  1              otherwise a detach or a host eject mounts the
 *                                             card to the application (and may format it)
 *   application mount point    never requested
 *   CONFIG_TINYUSB_MSC_BUFSIZE 8192           bounds each hold of the shared SDMMC lock
 *   CONFIG_TINYUSB_MSC_ASYNC_IO y             (n only in the documented fallback build)
 *   port                       TINYUSB_PORT_HIGH_SPEED_0
 *
 * The component is used unmodified. Added from outside:
 *   - TinyUSB's optional (weak) MSC callbacks that esp_tinyusb leaves undefined, to watch
 *     SCSI traffic and to set the INQUIRY identity (tud_msc_inquiry2_cb). The same technique
 *     as devkriter/wifi-usb-drive (Apache-2.0); no code was copied from it.
 *   - Four esp_tinyusb callbacks intercepted at link time (-Wl,--wrap, main/CMakeLists.txt) for
 *     the "medium not present" / "medium may have changed" conditions of spike S2. With the
 *     hook idle the wrappers only forward.
 *   - The card's do_transaction pointer is wrapped by sd_gate.c. */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "sdkconfig.h"

#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_msc.h"
#include "tusb.h"
#include "class/msc/msc_device.h"

#include "clip_scan.h"
#include "evlog.h"
#include "sd_card.h"
#include "sd_gate.h"
#include "settings.h"
#include "usb_drive.h"

/* ---- compile-time half of the safety check ---- */
#if !CONFIG_TINYUSB_MSC_ENABLED
#error "CONFIG_TINYUSB_MSC_ENABLED must be y"
#endif
_Static_assert(CONFIG_TINYUSB_MSC_BUFSIZE == 8192, "CONFIG_TINYUSB_MSC_BUFSIZE must be 8192 (technical approach 3.6)");
#if !CONFIG_TINYUSB_MSC_ASYNC_IO && !CONFIG_BLINK_ALLOW_SYNC_MSC_IO
#error "CONFIG_TINYUSB_MSC_ASYNC_IO must be y. The fallback build is sdkconfig.syncio.defaults (sets CONFIG_BLINK_ALLOW_SYNC_MSC_IO)."
#endif

/* Task placement from technical approach 3.11. */
#define USB_TASK_STACK     4096
#define USB_TASK_PRIO      10
#define USB_TASK_CORE      0
#define USB_IO_TASK_STACK  4096
#define USB_IO_TASK_PRIO   9
#define USB_IO_TASK_CORE   0

static const char *TAG = "usb_drive";

static bool s_started;
static tinyusb_msc_storage_handle_t s_storage;
static usb_identity_t s_identity;
static bool s_ua_on_attach;

static volatile bool s_configured;
static volatile bool s_suspended;
static volatile bool s_soft_disconnected;
static volatile bool s_medium_absent;
static volatile bool s_unit_attention;
static bool s_log_every_tur;

static int64_t s_t_start_us = -1;
static int64_t s_t_connect_us;
static int64_t s_t_attach_us = -1;
static int64_t s_enum_us = -1;
static tusb_speed_t s_attach_speed = TUSB_SPEED_INVALID;
static uint32_t s_n_attach, s_n_detach, s_n_suspend, s_n_resume;
static uint32_t s_tripwire;

static EXT_RAM_BSS_ATTR uint32_t s_scsi_count[256];
static uint32_t s_scsi_unsupported;
static uint32_t s_tur_ready, s_tur_not_ready;
static int s_last_tur = -1;
static uint8_t s_prevent_removal;

/* ---------------------------------------------------------------- descriptors */

#define BC_CFG_LEN (TUD_CONFIG_DESC_LEN + TUD_MSC_DESC_LEN)
#define BC_EP_MSC  0x01

/* Default identity: esp_tinyusb's layout (one MSC interface, endpoint 1, interface string 4),
 * declared self-powered and without remote wakeup. The board has its own supply and the
 * cable to the Sync Module carries no 5 V. */
static const uint8_t s_cfg_fs_self[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, BC_CFG_LEN, TUSB_DESC_CONFIG_ATT_SELF_POWERED, 100),
    TUD_MSC_DESCRIPTOR(0, 4, BC_EP_MSC, 0x80 | BC_EP_MSC, 64),
};
static const uint8_t s_cfg_hs_self[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, BC_CFG_LEN, TUSB_DESC_CONFIG_ATT_SELF_POWERED, 100),
    TUD_MSC_DESCRIPTOR(0, 4, BC_EP_MSC, 0x80 | BC_EP_MSC, 512),
};

/* Fallback identity for spike S2: what a common bus-powered flash drive reports. */
static const uint8_t s_cfg_fs_stick[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, BC_CFG_LEN, 0, 200),
    TUD_MSC_DESCRIPTOR(0, 0, BC_EP_MSC, 0x80 | BC_EP_MSC, 64),
};
static const uint8_t s_cfg_hs_stick[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, BC_CFG_LEN, 0, 200),
    TUD_MSC_DESCRIPTOR(0, 0, BC_EP_MSC, 0x80 | BC_EP_MSC, 512),
};
static const tusb_desc_device_t s_dev_stick = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = 0x00,
    .bDeviceSubClass = 0x00,
    .bDeviceProtocol = 0x00,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = 0x0781,
    .idProduct = 0x5571,
    .bcdDevice = 0x0100,
    .iManufacturer = 0x01,
    .iProduct = 0x02,
    .iSerialNumber = 0x03,
    .bNumConfigurations = 0x01,
};
static char s_serial_stick[24];
static const char s_langid[] = { 0x09, 0x04, 0x00 };
static const char *s_str_stick[] = { s_langid, "SanDisk", "Cruzer Fit", s_serial_stick };

const char *usb_drive_identity_name(usb_identity_t id)
{
    switch (id) {
    case USB_ID_SANDISK: return "sandisk";
    case USB_ID_STOCK:   return "stock";
    default:             return "default";
    }
}

/* ---------------------------------------------------------------- events */

/* Runs in the TinyUSB task. */
static void usb_event_cb(tinyusb_event_t *event, void *arg)
{
    (void)arg;
    const int64_t now = esp_timer_get_time();
    switch (event->id) {
    case TINYUSB_EVENT_ATTACHED:
        s_configured = true;
        s_suspended = false;
        s_n_attach++;
        s_t_attach_us = now;
        s_enum_us = now - s_t_connect_us;
        s_attach_speed = tud_speed_get();
        s_last_tur = -1;
        if (s_ua_on_attach) {
            s_unit_attention = true;       /* S2 switch: "medium may have changed" once */
        }
        clip_scan_on_usb(BC_USB_ATTACHED);
        evlog(EV_USB, "attached %s, %lld ms after connect", s_attach_speed == TUSB_SPEED_HIGH ? "HIGH" : "not HIGH",
              (long long)(s_enum_us / 1000));
        if (s_attach_speed != TUSB_SPEED_HIGH) {
            ESP_LOGW(TAG, "NOT high speed: wrong socket, a full-speed hub, or a poor cable");
        }
        break;
    case TINYUSB_EVENT_DETACHED:
        s_configured = false;
        s_n_detach++;
        clip_scan_on_usb(BC_USB_DETACHED);
        evlog(EV_USB, "detached by the host");
        break;
    case TINYUSB_EVENT_SUSPENDED:
        s_suspended = true;
        s_n_suspend++;
        clip_scan_on_usb(BC_USB_SUSPENDED);
        break;
    case TINYUSB_EVENT_RESUMED:
        s_suspended = false;
        s_n_resume++;
        clip_scan_on_usb(BC_USB_RESUMED);
        break;
    default:
        break;
    }
}

/* esp_tinyusb reports storage mount activity here. With auto_mount_off set and no
 * application mount ever requested, this callback must never run. */
static void msc_event_cb(tinyusb_msc_storage_handle_t handle, tinyusb_msc_event_t *event, void *arg)
{
    (void)handle;
    (void)arg;
    s_tripwire++;
    evlog_err(EV_USB, "TRIPWIRE storage event %d mp %d", (int)event->id, (int)event->mount_point);
    ESP_LOGE(TAG, "TRIPWIRE: esp_tinyusb storage event %d (mount point %d). The application mount "
             "path ran although it is disabled.", (int)event->id, (int)event->mount_point);
}

/* ---------------------------------------------------------------- SCSI observers
 * TinyUSB declares these weak; esp_tinyusb 3.0.1 does not define them. All run in the
 * TinyUSB task. */

static bool scsi_is_handled(uint8_t op)
{
    switch (op) {
    case SCSI_CMD_TEST_UNIT_READY:
    case SCSI_CMD_REQUEST_SENSE:
    case SCSI_CMD_INQUIRY:
    case SCSI_CMD_MODE_SENSE_6:
    case SCSI_CMD_START_STOP_UNIT:
    case SCSI_CMD_PREVENT_ALLOW_MEDIUM_REMOVAL:
    case SCSI_CMD_READ_FORMAT_CAPACITY:
    case SCSI_CMD_READ_CAPACITY_10:
    case SCSI_CMD_READ_10:
    case SCSI_CMD_WRITE_10:
        return true;
#if CONFIG_TINYUSB_MSC_ASYNC_IO
    case 0x35: /* SYNCHRONIZE CACHE (10): handled by esp_tinyusb in the async build only */
        return true;
#endif
    default:
        return false;
    }
}

void tud_msc_scsi_complete_cb(uint8_t lun, uint8_t const scsi_cmd[16])
{
    (void)lun;
    const uint8_t op = scsi_cmd[0];
    if (op == SCSI_CMD_TEST_UNIT_READY || op == SCSI_CMD_REQUEST_SENSE) {
        return; /* counted where their result is known */
    }
    s_scsi_count[op]++;
    if (!scsi_is_handled(op)) {
        s_scsi_unsupported++;
        if (s_scsi_unsupported <= 5) {
            evlog_warn(EV_USB, "SCSI %02x not supported", op);
        }
    }
    if (op == SCSI_CMD_START_STOP_UNIT && (scsi_cmd[4] & 3) == 2) {
        evlog_warn(EV_USB, "host sent EJECT (START STOP UNIT)");
    } else if (op == SCSI_CMD_PREVENT_ALLOW_MEDIUM_REMOVAL) {
        s_prevent_removal = scsi_cmd[4] & 3;
    }
}

void tud_msc_read10_complete_cb(uint8_t lun)
{
    (void)lun;
    s_scsi_count[SCSI_CMD_READ_10]++;
}

void tud_msc_write10_complete_cb(uint8_t lun)
{
    (void)lun;
    s_scsi_count[SCSI_CMD_WRITE_10]++;
}

bool tud_msc_prevent_allow_medium_removal_cb(uint8_t lun, uint8_t prohibit_removal, uint8_t control)
{
    (void)lun;
    (void)control;
    s_prevent_removal = prohibit_removal;
    return true;
}

/* The buffer already holds the fixed-format sense data TinyUSB is about to send. */
int32_t tud_msc_request_sense_cb(uint8_t lun, void *buffer, uint16_t bufsize)
{
    (void)lun;
    s_scsi_count[SCSI_CMD_REQUEST_SENSE]++;
    if (bufsize >= sizeof(scsi_sense_fixed_resp_t)) {
        const scsi_sense_fixed_resp_t *s = buffer;
        if (s->sense_key == SCSI_SENSE_MEDIUM_ERROR) {
            evlog_warn(EV_USB, "sense: medium error asc %02x", s->add_sense_code);
        }
    }
    return sizeof(scsi_sense_fixed_resp_t);
}

static void put_padded(uint8_t *dst, size_t len, const char *src)
{
    memset(dst, ' ', len);
    memcpy(dst, src, strnlen(src, len));
}

/* INQUIRY strings. Returning 0 makes TinyUSB fall back to esp_tinyusb's own callback. */
uint32_t tud_msc_inquiry2_cb(uint8_t lun, scsi_inquiry_resp_t *inquiry_resp, uint32_t bufsize)
{
    (void)lun;
    if (s_identity == USB_ID_STOCK || bufsize < sizeof(scsi_inquiry_resp_t)) {
        return 0;
    }
    if (s_identity == USB_ID_SANDISK) {
        put_padded(inquiry_resp->vendor_id, sizeof(inquiry_resp->vendor_id), "SanDisk");
        put_padded(inquiry_resp->product_id, sizeof(inquiry_resp->product_id), "Cruzer Fit");
        put_padded(inquiry_resp->product_rev, sizeof(inquiry_resp->product_rev), "1.00");
    } else {
        put_padded(inquiry_resp->vendor_id, sizeof(inquiry_resp->vendor_id), "ESP32-P4");
        put_padded(inquiry_resp->product_id, sizeof(inquiry_resp->product_id), "USB SD Drive");
        put_padded(inquiry_resp->product_rev, sizeof(inquiry_resp->product_rev), "0.10");
    }
    return sizeof(scsi_inquiry_resp_t);
}

/* ---------------------------------------------------------------- link-time wrappers
 * __real_* is esp_tinyusb's implementation in tinyusb_msc.c. */

bool __real_tud_msc_test_unit_ready_cb(uint8_t lun);
void __real_tud_msc_capacity_cb(uint8_t lun, uint32_t *block_count, uint16_t *block_size);
int32_t __real_tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void *buffer, uint32_t bufsize);
int32_t __real_tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset, uint8_t *buffer, uint32_t bufsize);
bool __wrap_tud_msc_test_unit_ready_cb(uint8_t lun);
void __wrap_tud_msc_capacity_cb(uint8_t lun, uint32_t *block_count, uint16_t *block_size);
int32_t __wrap_tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void *buffer, uint32_t bufsize);
int32_t __wrap_tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset, uint8_t *buffer, uint32_t bufsize);

bool __wrap_tud_msc_test_unit_ready_cb(uint8_t lun)
{
    bool ready;
    if (s_medium_absent) {
        tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, 0x3A, 0x00);
        ready = false;
    } else if (s_unit_attention) {
        s_unit_attention = false;
        tud_msc_set_sense(lun, SCSI_SENSE_UNIT_ATTENTION, 0x28, 0x00);
        ready = false;
    } else {
        ready = __real_tud_msc_test_unit_ready_cb(lun);
    }
    s_scsi_count[SCSI_CMD_TEST_UNIT_READY]++;
    if (ready) {
        s_tur_ready++;
    } else {
        s_tur_not_ready++;
    }
    /* hosts poll this every second or so: journal changes only, unless debugging */
    if ((int)ready != s_last_tur || s_log_every_tur) {
        s_last_tur = ready;
        ESP_LOGI(TAG, "TEST UNIT READY -> %s", ready ? "ready" : "NOT READY");
    }
    return ready;
}

void __wrap_tud_msc_capacity_cb(uint8_t lun, uint32_t *block_count, uint16_t *block_size)
{
    if (s_medium_absent) {
        *block_count = 0;   /* zero capacity makes TinyUSB answer "medium not present" */
        *block_size = 0;
        return;
    }
    __real_tud_msc_capacity_cb(lun, block_count, block_size);
}

int32_t __wrap_tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void *buffer, uint32_t bufsize)
{
    if (s_medium_absent) {
        return TUD_MSC_RET_ERROR;
    }
    return __real_tud_msc_read10_cb(lun, lba, offset, buffer, bufsize);
}

int32_t __wrap_tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset, uint8_t *buffer, uint32_t bufsize)
{
    if (s_medium_absent) {
        return TUD_MSC_RET_ERROR;
    }
    return __real_tud_msc_write10_cb(lun, lba, offset, buffer, bufsize);
}

/* ---------------------------------------------------------------- start / stop */

void usb_drive_init(void)
{
    settings_t s;
    settings_get(&s);
#if CONFIG_BLINK_USB_IDENTITY_SANDISK
    s_identity = USB_ID_SANDISK;
#elif CONFIG_BLINK_USB_IDENTITY_STOCK
    s_identity = USB_ID_STOCK;
#else
    s_identity = USB_ID_DEFAULT;
#endif
    if (s.usb_identity >= 0 && s.usb_identity <= USB_ID_STOCK) {
        s_identity = (usb_identity_t)s.usb_identity;
    }
#if CONFIG_BLINK_USB_UA_ON_ATTACH
    s_ua_on_attach = true;
#else
    s_ua_on_attach = false;
#endif
    if (s.usb_ua_on_attach >= 0) {
        s_ua_on_attach = s.usb_ua_on_attach != 0;
    }
}

/* The safety check on the exact structures handed to esp_tinyusb. Runs at boot (with no card
 * yet: need_card false) and again in usb_drive_start() just before the card is exposed. Any
 * mismatch stops the firmware. */
static void assert_safe_config(const tinyusb_msc_driver_config_t *drv, const tinyusb_msc_storage_config_t *st,
                               const tinyusb_config_t *tusb, bool need_card, bool verbose)
{
    bool ok = true;
#define SAFETY(cond)                                                     \
    do {                                                                 \
        const bool pass_ = (cond);                                       \
        if (!pass_) {                                                    \
            printf("  SAFETY ASSERT FAILED: %s\n", #cond);               \
            ok = false;                                                  \
        } else if (verbose) {                                            \
            printf("  PASS  %s\n", #cond);                               \
        }                                                                \
    } while (0)
    SAFETY(st->mount_point == TINYUSB_MSC_STORAGE_MOUNT_USB);
    SAFETY(st->fat_fs.do_not_format == true);
    SAFETY(st->fat_fs.config.format_if_mount_failed == false);
    SAFETY(drv->user_flags.auto_mount_off == 1);
    SAFETY(CONFIG_TINYUSB_MSC_BUFSIZE == 8192);
#if CONFIG_TINYUSB_MSC_ASYNC_IO
    SAFETY(CONFIG_TINYUSB_MSC_ASYNC_IO == 1);
#else
    if (verbose) {
        printf("  NOTE  CONFIG_TINYUSB_MSC_ASYNC_IO = n: the fallback build (sdkconfig.syncio.defaults)\n");
    }
#endif
    SAFETY(tusb->port == TINYUSB_PORT_HIGH_SPEED_0);
    if (need_card) {
        SAFETY(st->medium.card != NULL);
    }
#undef SAFETY
    if (!ok) {
        printf("refusing to expose the card; halting\n");
        fflush(stdout);
        abort();
    }
}

static void fill_configs(sdmmc_card_t *card, tinyusb_msc_driver_config_t *drv, tinyusb_msc_storage_config_t *st,
                         tinyusb_config_t *tusb)
{
    *drv = (tinyusb_msc_driver_config_t) {
        .user_flags.auto_mount_off = 1,
        .callback = msc_event_cb,
        .callback_arg = NULL,
        .async_io_task = {
            .size = USB_IO_TASK_STACK,
            .priority = USB_IO_TASK_PRIO,
            .xCoreID = USB_IO_TASK_CORE,
        },
    };
    *st = (tinyusb_msc_storage_config_t) {
        .medium.card = card,
        .fat_fs = {
            .base_path = NULL,
            .config = {
                .format_if_mount_failed = false,
                .max_files = 1,
            },
            .do_not_format = true,
            .format_flags = 0,
        },
        .mount_point = TINYUSB_MSC_STORAGE_MOUNT_USB,
    };
    *tusb = TINYUSB_DEFAULT_CONFIG(usb_event_cb);
    tusb->port = TINYUSB_PORT_HIGH_SPEED_0;
    tusb->task = TINYUSB_TASK_CUSTOM(USB_TASK_STACK, USB_TASK_PRIO, USB_TASK_CORE);
    /* esp_tinyusb's "self_powered" switches on VBUS monitoring through a GPIO. This board has
     * no VBUS-sense GPIO (all three sockets share one 5 V net), so it stays off and attach and
     * detach are inferred from bus events. Self-powered is declared in the descriptor. */
    tusb->phy.self_powered = false;
    tusb->phy.vbus_monitor_io = -1;
    switch (s_identity) {
    case USB_ID_SANDISK:
        tusb->descriptor.device = &s_dev_stick;
        tusb->descriptor.string = s_str_stick;
        tusb->descriptor.string_count = sizeof(s_str_stick) / sizeof(s_str_stick[0]);
        tusb->descriptor.full_speed_config = s_cfg_fs_stick;
        tusb->descriptor.high_speed_config = s_cfg_hs_stick;
        break;
    case USB_ID_STOCK:
        break; /* everything NULL: esp_tinyusb's defaults */
    default:
        tusb->descriptor.full_speed_config = s_cfg_fs_self;
        tusb->descriptor.high_speed_config = s_cfg_hs_self;
        break;
    }
}

void usb_drive_boot_selfcheck(void)
{
    tinyusb_msc_driver_config_t drv;
    tinyusb_msc_storage_config_t st;
    tinyusb_config_t tusb;
    fill_configs(NULL, &drv, &st, &tusb);

    printf("USB drive safety settings (technical approach 3.6), esp_tinyusb 3.0.1 with TinyUSB %s:\n",
           TUSB_VERSION_STRING);
    assert_safe_config(&drv, &st, &tusb, false, true);
    printf("  application mount point: never requested; a storage event is reported as TRIPWIRE.\n"
           "  identity \"%s\", \"medium may have changed\" after attach: %s\n", usb_drive_identity_name(s_identity),
           s_ua_on_attach ? "on" : "off");
}

static void build_stick_serial(void)
{
    uint8_t mac[6] = { 0 };
    esp_read_mac(mac, ESP_MAC_BASE);
    /* 20 hex digits, the length SanDisk uses; the last 12 are this chip's MAC */
    snprintf(s_serial_stick, sizeof(s_serial_stick), "4C530001%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2],
             mac[3], mac[4], mac[5]);
}

esp_err_t usb_drive_start(void)
{
    if (s_started) {
        return ESP_OK;
    }
    sdmmc_card_t *card = sd_card_handle();
    if (card == NULL || !sd_card_ready()) {
        return ESP_ERR_INVALID_STATE;
    }
    const int64_t t0 = esp_timer_get_time();

    tinyusb_msc_driver_config_t drv_cfg;
    tinyusb_msc_storage_config_t st_cfg;
    tinyusb_config_t tusb_cfg;
    fill_configs(card, &drv_cfg, &st_cfg, &tusb_cfg);
    if (s_identity == USB_ID_SANDISK) {
        build_stick_serial();
    }
    assert_safe_config(&drv_cfg, &st_cfg, &tusb_cfg, true, false);

    /* The MSC driver must be installed explicitly and first: tinyusb_msc_new_storage_sdmmc()
     * would otherwise install it itself with auto_mount_off = 0. */
    esp_err_t err = tinyusb_msc_install_driver(&drv_cfg);
    if (err != ESP_OK) {
        evlog_err(EV_USB, "MSC driver install failed 0x%x", err);
        return err;
    }
    err = tinyusb_msc_new_storage_sdmmc(&st_cfg, &s_storage);
    if (err != ESP_OK) {
        evlog_err(EV_USB, "MSC storage failed 0x%x", err);
        tinyusb_msc_uninstall_driver();
        return err;
    }
    tinyusb_msc_mount_point_t mp = TINYUSB_MSC_STORAGE_MOUNT_APP;
    err = tinyusb_msc_get_storage_mount_point(s_storage, &mp);
    if (err != ESP_OK || mp != TINYUSB_MSC_STORAGE_MOUNT_USB) {
        printf("SAFETY ASSERT FAILED: storage mount point is not USB (err 0x%x, mp %d)\n", err, (int)mp);
        fflush(stdout);
        abort();
    }

    /* Open the write gate for the task that performs host writes, before the host can reach
     * the drive. */
#if CONFIG_TINYUSB_MSC_ASYNC_IO
    TaskHandle_t io_task = xTaskGetHandle("msc_async_io");
    if (io_task == NULL) {
        evlog_err(EV_USB, "msc_async_io task not found");
        tinyusb_msc_delete_storage(s_storage);
        tinyusb_msc_uninstall_driver();
        s_storage = NULL;
        return ESP_ERR_NOT_FOUND;
    }
    sd_gate_set_usb_task(io_task);
#endif

    s_medium_absent = false;
    s_unit_attention = false;
    s_soft_disconnected = false;
    s_configured = false;
    s_suspended = false;
    s_attach_speed = TUSB_SPEED_INVALID;
    s_t_connect_us = esp_timer_get_time();

    err = tinyusb_driver_install(&tusb_cfg);
    if (err != ESP_OK) {
        evlog_err(EV_USB, "TinyUSB install failed 0x%x", err);
        sd_gate_set_usb_task(NULL);
        tinyusb_msc_delete_storage(s_storage);
        tinyusb_msc_uninstall_driver();
        s_storage = NULL;
        return err;
    }
#if !CONFIG_TINYUSB_MSC_ASYNC_IO
    /* synchronous build: reads and the deferred writes run in the TinyUSB task itself */
    sd_gate_set_usb_task(xTaskGetHandle("TinyUSB"));
#endif

    s_started = true;
    s_t_start_us = esp_timer_get_time();
    evlog(EV_USB, "drive exported at %lld ms (id %s)", (long long)(s_t_start_us / 1000),
          usb_drive_identity_name(s_identity));
    ESP_LOGI(TAG, "USB drive started in %lld ms: %llu sectors, identity \"%s\"", (long long)((s_t_start_us - t0) / 1000),
             (unsigned long long)(uint32_t)card->csd.capacity, usb_drive_identity_name(s_identity));
    return ESP_OK;
}

bool usb_drive_started(void)
{
    return s_started;
}

esp_err_t usb_drive_soft_disconnect(void)
{
    if (!s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    const bool ok = tud_disconnect();
    s_soft_disconnected = true;
    s_configured = false;
    clip_scan_on_usb(BC_USB_DETACHED);
    evlog(EV_USB, "soft disconnect%s", ok ? "" : " FAILED");
    return ok ? ESP_OK : ESP_FAIL;
}

esp_err_t usb_drive_soft_connect(void)
{
    if (!s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    s_t_connect_us = esp_timer_get_time();
    const bool ok = tud_connect();
    s_soft_disconnected = false;
    evlog(EV_USB, "soft connect%s", ok ? "" : " FAILED");
    return ok ? ESP_OK : ESP_FAIL;
}

void usb_drive_set_medium(bool present, bool unit_attention)
{
    if (!present) {
        s_unit_attention = false;
        s_medium_absent = true;
        evlog(EV_USB, "medium OFF (test hook)");
    } else {
        s_unit_attention = unit_attention;
        s_medium_absent = false;
        evlog(EV_USB, "medium ON (test hook) ua=%d", unit_attention);
    }
}

void usb_drive_set_debug(bool on)
{
    const esp_log_level_t lvl = on ? ESP_LOG_DEBUG : ESP_LOG_INFO;
    esp_log_level_set("tinyusb_msc_storage", lvl);
    esp_log_level_set("storage_sdmmc", lvl);
    esp_log_level_set("TinyUSB", lvl);
    esp_log_level_set("tinyusb_task", lvl);
    esp_log_level_set("tusb_desc", lvl);
    s_log_every_tur = on;
}

/* ---------------------------------------------------------------- status */

void usb_drive_get_status(usb_drive_status_t *out)
{
    memset(out, 0, sizeof(*out));
    out->started = s_started;
    out->configured = s_started && s_configured;
    out->suspended = s_suspended;
    out->soft_disconnected = s_soft_disconnected;
    out->high_speed = s_attach_speed == TUSB_SPEED_HIGH;
    out->identity = s_identity;
    out->ua_on_attach = s_ua_on_attach;
    out->attaches = s_n_attach;
    out->detaches = s_n_detach;
    out->suspends = s_n_suspend;
    out->resumes = s_n_resume;
    out->tripwire = s_tripwire;
    out->start_ms = s_t_start_us >= 0 ? s_t_start_us / 1000 : -1;
    out->last_attach_ms = s_t_attach_us >= 0 ? s_t_attach_us / 1000 : -1;
    out->enum_ms = s_enum_us >= 0 ? s_enum_us / 1000 : -1;
    out->scsi_reads = s_scsi_count[SCSI_CMD_READ_10];
    out->scsi_writes = s_scsi_count[SCSI_CMD_WRITE_10];
    out->tur_ready = s_tur_ready;
    out->tur_not_ready = s_tur_not_ready;
    out->unsupported = s_scsi_unsupported;
    out->prevent_removal = s_prevent_removal;
}

void usb_drive_print_status(void)
{
    usb_drive_status_t s;
    usb_drive_get_status(&s);
    if (!s.started) {
        printf("USB drive: not started (no card yet?). Identity \"%s\"\n", usb_drive_identity_name(s.identity));
        return;
    }
    tinyusb_msc_mount_point_t mp = TINYUSB_MSC_STORAGE_MOUNT_APP;
    tinyusb_msc_get_storage_mount_point(s_storage, &mp);
    printf("USB drive: exported at %lld ms after reset, identity \"%s\", UA after attach %s\n", (long long)s.start_ms,
           usb_drive_identity_name(s.identity), s.ua_on_attach ? "on" : "off");
    printf("  bus now : configured=%s suspended=%s soft-disconnected=%s speed of last attach=%s\n",
           tud_mounted() ? "yes" : "no", tud_suspended() ? "yes" : "no", s.soft_disconnected ? "YES" : "no",
           s.attaches ? (s.high_speed ? "HIGH" : "not HIGH") : "-");
    printf("  events  : attached %lu, detached %lu, suspended %lu, resumed %lu; last enumeration %lld ms\n",
           (unsigned long)s.attaches, (unsigned long)s.detaches, (unsigned long)s.suspends, (unsigned long)s.resumes,
           (long long)s.enum_ms);
    printf("  storage owner (esp_tinyusb mount point): %s   tripwire hits: %lu   prevent removal: %u\n",
           mp == TINYUSB_MSC_STORAGE_MOUNT_USB ? "USB" : "APPLICATION  <-- WRONG", (unsigned long)s.tripwire,
           s.prevent_removal);
}

void usb_drive_print_scsi(void)
{
    printf("SCSI commands seen since boot:\n");
    for (int op = 0; op < 256; op++) {
        if (s_scsi_count[op] != 0) {
            printf("  %02x %10lu%s\n", op, (unsigned long)s_scsi_count[op],
                   scsi_is_handled((uint8_t)op) ? "" : "   UNSUPPORTED");
        }
    }
    printf("  TEST UNIT READY: ready %lu, not ready %lu; unsupported commands %lu\n", (unsigned long)s_tur_ready,
           (unsigned long)s_tur_not_ready, (unsigned long)s_scsi_unsupported);
}
