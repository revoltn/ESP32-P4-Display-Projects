/* USB mass-storage drive on the ESP32-P4 high-speed port, esp_tinyusb 3.0.1.
 *
 * Mandatory configuration (technical approach 3.6), all of it set in usb_drive_start()
 * and checked there before anything is installed:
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
 * The component is used unmodified. Three things are added from outside:
 *   - TinyUSB's optional (weak) MSC callbacks that esp_tinyusb leaves undefined are defined
 *     here to watch SCSI traffic: tud_msc_scsi_complete_cb, tud_msc_read10/write10_complete_cb,
 *     tud_msc_request_sense_cb, tud_msc_prevent_allow_medium_removal_cb, tud_msc_inquiry2_cb.
 *     The same technique as devkriter/wifi-usb-drive (Apache-2.0), c-wifi-drive/main/storage.c;
 *     no code was copied from it.
 *   - Four esp_tinyusb callbacks are intercepted at link time (-Wl,--wrap, see
 *     main/CMakeLists.txt) so the "medium not present" and "medium may have changed"
 *     conditions can be produced for spike S2 without ever asking esp_tinyusb to mount the
 *     card to the application. With the test hook idle the wrappers only forward.
 *   - The card's do_transaction pointer is wrapped by sd_trace.c.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "nvs.h"
#include "sdkconfig.h"

#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_msc.h"
#include "tusb.h"
#include "class/msc/msc_device.h"

#include "common.h"
#include "evt.h"
#include "sd_card.h"
#include "sd_test.h"
#include "sd_trace.h"
#include "usb_drive.h"

/* ---- compile-time half of the safety check ---- */
#if !CONFIG_TINYUSB_MSC_ENABLED
#error "CONFIG_TINYUSB_MSC_ENABLED must be y"
#endif
_Static_assert(CONFIG_TINYUSB_MSC_BUFSIZE == 8192,
               "CONFIG_TINYUSB_MSC_BUFSIZE must be 8192 (technical approach 3.6)");
#if !CONFIG_TINYUSB_MSC_ASYNC_IO && !CONFIG_S1_ALLOW_SYNC_MSC_IO
#error "CONFIG_TINYUSB_MSC_ASYNC_IO must be y. The S1 fallback build is sdkconfig.syncio.defaults (sets CONFIG_S1_ALLOW_SYNC_MSC_IO)."
#endif

/* Task placement from technical approach 3.11. */
#define USB_TASK_STACK     4096
#define USB_TASK_PRIO      10
#define USB_TASK_CORE      0
#define USB_IO_TASK_STACK  4096
#define USB_IO_TASK_PRIO   9
#define USB_IO_TASK_CORE   0

#define NVS_KEY_IDENTITY "usb_id"

static const char *TAG = "usb_drive";

static bool s_started;
static tinyusb_msc_storage_handle_t s_storage;
static usb_identity_t s_identity;

static volatile bool s_configured;
static volatile bool s_suspended;
static volatile bool s_soft_disconnected;
static volatile bool s_medium_absent;
static volatile bool s_unit_attention;
static bool s_log_every_tur;

static int64_t s_t_start_us;
static int64_t s_t_connect_us; /* last usb start or soft connect: the reference for "enumeration took" */
static int64_t s_t_attach_us;
static int64_t s_enum_us;
static tusb_speed_t s_attach_speed = TUSB_SPEED_INVALID;
static uint32_t s_n_attach, s_n_detach, s_n_suspend, s_n_resume;
static uint32_t s_tripwire;

static uint32_t s_scsi_count[256];
static uint32_t s_scsi_unsupported;
static uint32_t s_tur_ready, s_tur_not_ready;
static int s_last_tur = -1;
static int64_t s_t_last_tur_us;
static uint32_t s_tur_gap_min_ms = UINT32_MAX, s_tur_gap_max_ms;
static uint8_t s_prevent_removal;

/* ---------------------------------------------------------------- descriptors */

#define S1_CFG_LEN (TUD_CONFIG_DESC_LEN + TUD_MSC_DESC_LEN)
#define S1_EP_MSC  0x01

/* Default identity: esp_tinyusb's own layout (one MSC interface, endpoint 1, interface
 * string 4), declared self-powered and without remote wakeup. The board has its own
 * supply and the cable to the Sync Module carries no 5 V. */
static const uint8_t s_cfg_fs_self[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, S1_CFG_LEN, TUSB_DESC_CONFIG_ATT_SELF_POWERED, 100),
    TUD_MSC_DESCRIPTOR(0, 4, S1_EP_MSC, 0x80 | S1_EP_MSC, 64),
};
static const uint8_t s_cfg_hs_self[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, S1_CFG_LEN, TUSB_DESC_CONFIG_ATT_SELF_POWERED, 100),
    TUD_MSC_DESCRIPTOR(0, 4, S1_EP_MSC, 0x80 | S1_EP_MSC, 512),
};

/* Fallback identity for spike S2: what a common bus-powered flash drive reports. */
static const uint8_t s_cfg_fs_stick[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, S1_CFG_LEN, 0, 200),
    TUD_MSC_DESCRIPTOR(0, 0, S1_EP_MSC, 0x80 | S1_EP_MSC, 64),
};
static const uint8_t s_cfg_hs_stick[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, S1_CFG_LEN, 0, 200),
    TUD_MSC_DESCRIPTOR(0, 0, S1_EP_MSC, 0x80 | S1_EP_MSC, 512),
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

static const char *speed_name(tusb_speed_t s)
{
    switch (s) {
    case TUSB_SPEED_HIGH: return "HIGH (480 Mbit/s)";
    case TUSB_SPEED_FULL: return "FULL (12 Mbit/s)";
    case TUSB_SPEED_LOW:  return "LOW (1.5 Mbit/s)";
    default:              return "unknown";
    }
}

/* Runs in the TinyUSB task. */
static void usb_event_cb(tinyusb_event_t *event, void *arg)
{
    (void)arg;
    const int64_t now = s1_now_us();
    switch (event->id) {
    case TINYUSB_EVENT_ATTACHED:
        s_configured = true;
        s_suspended = false;
        s_n_attach++;
        s_t_attach_us = now;
        s_enum_us = now - s_t_connect_us;
        s_attach_speed = tud_speed_get();
        s_last_tur = -1;
        sd_trace_note_attach();
        evt_log("USB", "ATTACHED configured speed=%s %lld ms after connect",
                s_attach_speed == TUSB_SPEED_HIGH ? "HIGH" : (s_attach_speed == TUSB_SPEED_FULL ? "FULL" : "?"),
                (long long)(s_enum_us / 1000));
        ESP_LOGI(TAG, "host configured the drive: %s, %lld ms after connect", speed_name(s_attach_speed),
                 (long long)(s_enum_us / 1000));
        if (s_attach_speed != TUSB_SPEED_HIGH) {
            ESP_LOGW(TAG, "NOT high speed: wrong socket, a full-speed hub, or a poor cable");
        }
        break;
    case TINYUSB_EVENT_DETACHED:
        s_configured = false;
        s_n_detach++;
        evt_log("USB", "DETACHED (deconfigured)");
        ESP_LOGI(TAG, "host deconfigured the drive");
        break;
    case TINYUSB_EVENT_SUSPENDED:
        s_suspended = true;
        s_n_suspend++;
        evt_log("USB", "SUSPENDED remote_wakeup=%d", event->suspended.remote_wakeup);
        break;
    case TINYUSB_EVENT_RESUMED:
        s_suspended = false;
        s_n_resume++;
        evt_log("USB", "RESUMED");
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
    evt_log("USB", "TRIPWIRE storage event %d mount_point %d", (int)event->id, (int)event->mount_point);
    ESP_LOGE(TAG, "TRIPWIRE: esp_tinyusb storage event %d (mount point %d). The application mount "
             "path ran although it is disabled. Stop and investigate before using a card with data.",
             (int)event->id, (int)event->mount_point);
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

static const char *scsi_name(uint8_t op)
{
    switch (op) {
    case 0x00: return "TEST UNIT READY";
    case 0x03: return "REQUEST SENSE";
    case 0x12: return "INQUIRY";
    case 0x15: return "MODE SELECT(6)";
    case 0x1A: return "MODE SENSE(6)";
    case 0x1B: return "START STOP UNIT";
    case 0x1E: return "PREVENT ALLOW REMOVAL";
    case 0x23: return "READ FORMAT CAPACITIES";
    case 0x25: return "READ CAPACITY(10)";
    case 0x28: return "READ(10)";
    case 0x2A: return "WRITE(10)";
    case 0x2F: return "VERIFY(10)";
    case 0x35: return "SYNCHRONIZE CACHE(10)";
    case 0x5A: return "MODE SENSE(10)";
    case 0x88: return "READ(16)";
    case 0x8A: return "WRITE(16)";
    case 0x9E: return "SERVICE ACTION IN(16)";
    case 0xA0: return "REPORT LUNS";
    case 0xA1: return "ATA PASS-THROUGH(12)";
    case 0x85: return "ATA PASS-THROUGH(16)";
    default:   return "?";
    }
}

void tud_msc_scsi_complete_cb(uint8_t lun, uint8_t const scsi_cmd[16])
{
    (void)lun;
    const uint8_t op = scsi_cmd[0];
    if (op == SCSI_CMD_TEST_UNIT_READY || op == SCSI_CMD_REQUEST_SENSE) {
        return; /* counted and journalled where their result is known */
    }
    s_scsi_count[op]++;
    const bool handled = scsi_is_handled(op);
    if (!handled) {
        s_scsi_unsupported++;
    }
    if (op == SCSI_CMD_START_STOP_UNIT) {
        evt_log("SCSI", "1b START STOP UNIT start=%d loej=%d power=%d%s", scsi_cmd[4] & 1,
                (scsi_cmd[4] >> 1) & 1, scsi_cmd[4] >> 4,
                ((scsi_cmd[4] & 3) == 2) ? " = EJECT" : "");
    } else if (op == SCSI_CMD_PREVENT_ALLOW_MEDIUM_REMOVAL) {
        evt_log("SCSI", "1e PREVENT ALLOW REMOVAL prevent=%d", scsi_cmd[4] & 3);
    } else {
        evt_log("SCSI", "%02x %s cdb %02x %02x %02x %02x %02x %02x %02x %02x %02x%s", op, scsi_name(op),
                scsi_cmd[1], scsi_cmd[2], scsi_cmd[3], scsi_cmd[4], scsi_cmd[5], scsi_cmd[6],
                scsi_cmd[7], scsi_cmd[8], scsi_cmd[9], handled ? "" : " UNSUPPORTED");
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
        if (s->sense_key != 0) {
            const char *what = "";
            if (s->sense_key == SCSI_SENSE_NOT_READY && s->add_sense_code == 0x3A) {
                what = " medium not present";
            } else if (s->sense_key == SCSI_SENSE_UNIT_ATTENTION && s->add_sense_code == 0x28) {
                what = " medium may have changed";
            } else if (s->sense_key == SCSI_SENSE_ILLEGAL_REQUEST && s->add_sense_code == 0x20) {
                what = " invalid command";
            } else if (s->sense_key == SCSI_SENSE_MEDIUM_ERROR) {
                what = " medium error";
            } else if (s->sense_key == SCSI_SENSE_DATA_PROTECT) {
                what = " write protected";
            }
            evt_log("SENSE", "key %x asc %02x ascq %02x%s", s->sense_key, s->add_sense_code,
                    s->add_sense_qualifier, what);
        }
    }
    return sizeof(scsi_sense_fixed_resp_t);
}

static void put_padded(uint8_t *dst, size_t len, const char *src)
{
    memset(dst, ' ', len);
    memcpy(dst, src, strnlen(src, len));
}

/* INQUIRY strings. Returning 0 makes TinyUSB fall back to esp_tinyusb's own callback
 * ("TinyUSB" / "TEST MSC Storage" / "0.1"). */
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

bool __wrap_tud_msc_test_unit_ready_cb(uint8_t lun)
{
    bool ready;
    const char *why = "";
    if (s_medium_absent) {
        tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, 0x3A, 0x00);
        ready = false;
        why = " (simulated: medium not present)";
    } else if (s_unit_attention) {
        s_unit_attention = false;
        tud_msc_set_sense(lun, SCSI_SENSE_UNIT_ATTENTION, 0x28, 0x00);
        ready = false;
        why = " (simulated: unit attention, medium may have changed)";
    } else {
        ready = __real_tud_msc_test_unit_ready_cb(lun);
    }

    const int64_t now = s1_now_us();
    if (s_t_last_tur_us != 0) {
        const uint32_t gap = (uint32_t)((now - s_t_last_tur_us) / 1000);
        if (gap < s_tur_gap_min_ms) {
            s_tur_gap_min_ms = gap;
        }
        if (gap > s_tur_gap_max_ms) {
            s_tur_gap_max_ms = gap;
        }
    }
    s_t_last_tur_us = now;
    s_scsi_count[SCSI_CMD_TEST_UNIT_READY]++;
    if (ready) {
        s_tur_ready++;
    } else {
        s_tur_not_ready++;
    }
    /* hosts poll this every second or so: journal changes only, unless debugging */
    if ((int)ready != s_last_tur || s_log_every_tur) {
        s_last_tur = ready;
        evt_log("SCSI", "00 TEST UNIT READY -> %s%s", ready ? "ready" : "NOT READY", why);
    }
    return ready;
}

void __wrap_tud_msc_capacity_cb(uint8_t lun, uint32_t *block_count, uint16_t *block_size)
{
    if (s_medium_absent) {
        /* zero capacity makes TinyUSB answer "not ready, medium not present" */
        *block_count = 0;
        *block_size = 0;
        return;
    }
    __real_tud_msc_capacity_cb(lun, block_count, block_size);
}

int32_t __wrap_tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void *buffer, uint32_t bufsize)
{
    if (s_medium_absent) {
        return TUD_MSC_RET_ERROR; /* TinyUSB sets "medium not present" for a failed read */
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
    nvs_handle_t h;
    if (nvs_open(S1_NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        uint8_t v = 0;
        if (nvs_get_u8(h, NVS_KEY_IDENTITY, &v) == ESP_OK && v <= USB_ID_STOCK) {
            s_identity = (usb_identity_t)v;
        }
        nvs_close(h);
    }
}

/* The safety check on the exact structures handed to esp_tinyusb. Runs at boot (with no
 * card yet: need_card false) and again in usb_drive_start() just before the card is
 * exposed. Any mismatch stops the firmware. */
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
    /* only reachable with CONFIG_S1_ALLOW_SYNC_MSC_IO, see the #error at the top */
    if (verbose) {
        printf("  NOTE  CONFIG_TINYUSB_MSC_ASYNC_IO = n: the S1 fallback build (sdkconfig.syncio.defaults)\n");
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

/* Every esp_tinyusb setting this firmware uses, in one place, so the boot check and
 * "usb start" look at the same values. `card` may be NULL for the boot check. */
static void fill_configs(sdmmc_card_t *card, tinyusb_msc_driver_config_t *drv, tinyusb_msc_storage_config_t *st,
                         tinyusb_config_t *tusb);

void usb_drive_boot_selfcheck(void)
{
    tinyusb_msc_driver_config_t drv;
    tinyusb_msc_storage_config_t st;
    tinyusb_config_t tusb;
    fill_configs(NULL, &drv, &st, &tusb);

    printf("USB drive safety settings (technical approach 3.6), esp_tinyusb 3.0.1 with TinyUSB %s:\n",
           TUSB_VERSION_STRING);
    assert_safe_config(&drv, &st, &tusb, false, true);
    printf("  application mount point: never requested by this firmware; a storage event would be\n"
           "  reported as TRIPWIRE. USB is NOT started: only the command \"usb start\" (typed, or in a\n"
           "  stored autorun list) exposes the backing store. Identity for that start: \"%s\".\n",
           usb_drive_identity_name(s_identity));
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
    /* esp_tinyusb's "self_powered" switches on VBUS monitoring through a GPIO. This board
     * has no VBUS-sense GPIO (all three sockets share one 5 V net), so it stays off and
     * attach/detach are inferred from bus events. Self-powered is declared in the
     * configuration descriptor instead. */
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

static void build_stick_serial(void)
{
    uint8_t mac[6] = { 0 };
    esp_read_mac(mac, ESP_MAC_BASE);
    /* 20 hex digits, the length SanDisk uses; the last 12 are this chip's MAC */
    snprintf(s_serial_stick, sizeof(s_serial_stick), "4C530001%02X%02X%02X%02X%02X%02X", mac[0], mac[1],
             mac[2], mac[3], mac[4], mac[5]);
}

esp_err_t usb_drive_start(void)
{
    if (s_started) {
        printf("USB is already started\n");
        return ESP_ERR_INVALID_STATE;
    }
    sdmmc_card_t *card = backing_card();
    if (card == NULL) {
        printf("no backing store: \"sd init\" (card) or \"ram on\" (RAM disk) first\n");
        return ESP_ERR_INVALID_STATE;
    }
    if (sd_test_running()) {
        printf("a card test is running: \"sd stop\" first\n");
        return ESP_ERR_INVALID_STATE;
    }
    const int64_t t0 = s1_now_us();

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
        printf("tinyusb_msc_install_driver failed: %s (0x%x)\n", esp_err_to_name(err), err);
        return err;
    }
    err = tinyusb_msc_new_storage_sdmmc(&st_cfg, &s_storage);
    if (err != ESP_OK) {
        printf("tinyusb_msc_new_storage_sdmmc failed: %s (0x%x)\n", esp_err_to_name(err), err);
        tinyusb_msc_uninstall_driver();
        return err;
    }
    tinyusb_msc_mount_point_t mp = TINYUSB_MSC_STORAGE_MOUNT_APP;
    err = tinyusb_msc_get_storage_mount_point(s_storage, &mp);
    if (err != ESP_OK || mp != TINYUSB_MSC_STORAGE_MOUNT_USB) {
        printf("SAFETY ASSERT FAILED: storage mount point is not USB (err 0x%x, mp %d)\n", err, (int)mp);
        abort();
    }

    /* Open the write gate for the task that performs host writes, before the host can
     * reach the drive. */
#if CONFIG_TINYUSB_MSC_ASYNC_IO
    TaskHandle_t io_task = xTaskGetHandle("msc_async_io");
    if (io_task == NULL) {
        printf("the esp_tinyusb worker task \"msc_async_io\" was not found: host writes would be refused\n");
        tinyusb_msc_delete_storage(s_storage);
        tinyusb_msc_uninstall_driver();
        s_storage = NULL;
        return ESP_ERR_NOT_FOUND;
    }
    sd_trace_gate_set_usb_tasks(io_task, NULL);
#endif

    s_medium_absent = false;
    s_unit_attention = false;
    s_soft_disconnected = false;
    s_configured = false;
    s_suspended = false;
    s_attach_speed = TUSB_SPEED_INVALID;
    s_t_connect_us = s1_now_us();

    err = tinyusb_driver_install(&tusb_cfg);
    if (err != ESP_OK) {
        printf("tinyusb_driver_install failed: %s (0x%x)\n", esp_err_to_name(err), err);
        sd_trace_gate_set_usb_tasks(NULL, NULL);
        tinyusb_msc_delete_storage(s_storage);
        tinyusb_msc_uninstall_driver();
        s_storage = NULL;
        return err;
    }
#if !CONFIG_TINYUSB_MSC_ASYNC_IO
    /* synchronous build: reads and the deferred writes run in the TinyUSB task itself */
    TaskHandle_t usb_task = xTaskGetHandle("TinyUSB");
    if (usb_task == NULL) {
        printf("the TinyUSB task was not found: host writes will be refused\n");
    }
    sd_trace_gate_set_usb_tasks(usb_task, NULL);
#endif

    s_started = true;
    s_t_start_us = s1_now_us();
    evt_log("USB", "started %s id=%s %lld ms", backing_name(), usb_drive_identity_name(s_identity),
            (long long)((s_t_start_us - t0) / 1000));
    printf("USB drive started in %lld ms (at %lld ms after boot): %s, %llu sectors, identity \"%s\"\n",
           (long long)((s_t_start_us - t0) / 1000), (long long)(s_t_start_us / 1000), backing_name(),
           (unsigned long long)backing_sectors(), usb_drive_identity_name(s_identity));
    return ESP_OK;
}

esp_err_t usb_drive_stop(void)
{
    if (!s_started) {
        printf("USB is not started\n");
        return ESP_ERR_INVALID_STATE;
    }
    /* Leave the bus first so no request is in flight when the stack goes away. */
    tud_disconnect();
    s_soft_disconnected = true;
    vTaskDelay(pdMS_TO_TICKS(500));

    esp_err_t first_err = ESP_OK;
    esp_err_t err = tinyusb_driver_uninstall();
    if (err != ESP_OK) {
        printf("tinyusb_driver_uninstall: %s (0x%x)\n", esp_err_to_name(err), err);
        first_err = err;
    }
    err = tinyusb_msc_delete_storage(s_storage);
    if (err != ESP_OK) {
        printf("tinyusb_msc_delete_storage: %s (0x%x)\n", esp_err_to_name(err), err);
        first_err = first_err != ESP_OK ? first_err : err;
    }
    err = tinyusb_msc_uninstall_driver();
    if (err != ESP_OK) {
        printf("tinyusb_msc_uninstall_driver: %s (0x%x)\n", esp_err_to_name(err), err);
        first_err = first_err != ESP_OK ? first_err : err;
    }
    sd_trace_gate_set_usb_tasks(NULL, NULL);
    s_storage = NULL;
    s_started = false;
    s_configured = false;
    s_suspended = false;
    evt_log("USB", "stopped err=0x%x", first_err);
    if (first_err != ESP_OK) {
        printf("USB stop was not clean: reboot before starting it again\n");
    } else {
        printf("USB stopped\n");
    }
    return first_err;
}

bool usb_drive_started(void)
{
    return s_started;
}

bool usb_drive_configured(void)
{
    return s_started && s_configured;
}

int64_t usb_drive_last_attach_us(void)
{
    return s_n_attach > 0 ? s_t_attach_us : 0;
}

esp_err_t usb_drive_soft_disconnect(void)
{
    if (!s_started) {
        printf("USB is not started\n");
        return ESP_ERR_INVALID_STATE;
    }
    const int64_t idle = sd_trace_ms_since_host_write();
    if (idle >= 0 && idle < 5000) {
        printf("note: the host wrote %lld ms ago; disconnecting during a write is what the code\n"
               "study warns about (rule A23). Carrying on because you asked.\n", (long long)idle);
    }
    const bool ok = tud_disconnect();
    s_soft_disconnected = true;
    evt_log("USB", "tud_disconnect() ok=%d host_write_idle_ms=%lld", ok, (long long)idle);
    printf("tud_disconnect() %s at %lld ms\n", ok ? "done" : "FAILED", (long long)(s1_now_us() / 1000));
    return ok ? ESP_OK : ESP_FAIL;
}

esp_err_t usb_drive_soft_connect(void)
{
    if (!s_started) {
        printf("USB is not started\n");
        return ESP_ERR_INVALID_STATE;
    }
    s_t_connect_us = s1_now_us();
    const bool ok = tud_connect();
    s_soft_disconnected = false;
    evt_log("USB", "tud_connect() ok=%d", ok);
    printf("tud_connect() %s at %lld ms; watch for the ATTACHED event\n", ok ? "done" : "FAILED",
           (long long)(s_t_connect_us / 1000));
    return ok ? ESP_OK : ESP_FAIL;
}

void usb_drive_set_medium(bool present, bool unit_attention)
{
    if (!present) {
        s_unit_attention = false;
        s_medium_absent = true;
        evt_log("USB", "medium OFF (simulated)");
    } else {
        s_unit_attention = unit_attention;
        s_medium_absent = false;
        evt_log("USB", "medium ON (simulated) unit_attention=%d", unit_attention);
    }
}

usb_identity_t usb_drive_get_identity(void)
{
    return s_identity;
}

esp_err_t usb_drive_set_identity(usb_identity_t id)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(S1_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u8(h, NVS_KEY_IDENTITY, (uint8_t)id);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err == ESP_OK) {
        s_identity = id;
    }
    return err;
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
    evt_log("USB", "debug %s", on ? "on" : "off");
}

/* ---------------------------------------------------------------- status */

void usb_drive_print_brief(void)
{
    if (!s_started) {
        printf("usb: not started (identity \"%s\")\n", usb_drive_identity_name(s_identity));
        return;
    }
    printf("usb: started, %s%s%s, speed %s, attach events %lu%s%s\n",
           s_configured ? "CONFIGURED by a host" : "not configured",
           s_suspended ? ", suspended" : "", s_soft_disconnected ? ", SOFT-DISCONNECTED" : "",
           s_configured ? speed_name(tud_speed_get()) : "-", (unsigned long)s_n_attach,
           s_medium_absent ? ", medium simulated ABSENT" : "",
           s_tripwire ? ", TRIPWIRE HIT" : "");
}

void usb_drive_print_status(void)
{
    const int64_t now = s1_now_us();
    if (!s_started) {
        printf("USB drive: not started. Identity for the next start: \"%s\"\n",
               usb_drive_identity_name(s_identity));
        return;
    }
    tinyusb_msc_mount_point_t mp = TINYUSB_MSC_STORAGE_MOUNT_APP;
    tinyusb_msc_get_storage_mount_point(s_storage, &mp);
    sdt_stats_t st;
    sd_trace_get_stats(&st);

    printf("USB drive: started %lld s ago on the high-speed controller, backing %s, identity \"%s\"\n",
           (long long)((now - s_t_start_us) / 1000000), backing_name(), usb_drive_identity_name(s_identity));
    printf("  bus now : configured=%s  suspended=%s  addressed=%s  speed=%s\n",
           tud_mounted() ? "yes" : "no", tud_suspended() ? "yes" : "no", tud_connected() ? "yes" : "no",
           tud_mounted() ? speed_name(tud_speed_get()) : "-");
    printf("  events  : attached %lu, detached %lu, suspended %lu, resumed %lu\n", (unsigned long)s_n_attach,
           (unsigned long)s_n_detach, (unsigned long)s_n_suspend, (unsigned long)s_n_resume);
    if (s_n_attach > 0) {
        printf("  last attach: %lld ms ago at %s; enumeration took %lld ms after start/connect\n",
               (long long)((now - s_t_attach_us) / 1000), speed_name(s_attach_speed),
               (long long)(s_enum_us / 1000));
        if (st.first_host_read_us != 0) {
            printf("  first host read %lld ms after that attach", (long long)((st.first_host_read_us - s_t_attach_us) / 1000));
        } else {
            printf("  no host read since that attach");
        }
        if (st.first_host_write_us != 0) {
            printf("; first host write %lld ms after it\n", (long long)((st.first_host_write_us - s_t_attach_us) / 1000));
        } else {
            printf("; no host write since\n");
        }
    } else {
        printf("  no host has configured the drive yet (%lld ms since start/connect)\n",
               (long long)((now - s_t_connect_us) / 1000));
    }
    printf("  soft-disconnected: %s   simulated medium: %s%s   host \"prevent removal\": %u\n",
           s_soft_disconnected ? "YES" : "no", s_medium_absent ? "ABSENT" : "present",
           s_unit_attention ? " (unit attention pending)" : "", s_prevent_removal);
    printf("  storage owner (esp_tinyusb mount point): %s   tripwire hits: %lu\n",
           mp == TINYUSB_MSC_STORAGE_MOUNT_USB ? "USB" : "APPLICATION  <-- WRONG", (unsigned long)s_tripwire);
    const int64_t idle = sd_trace_ms_since_host_write();
    if (idle >= 0) {
        printf("  host write idle: %lld ms\n", (long long)idle);
    } else {
        printf("  host write idle: the host has not written yet\n");
    }
    sd_trace_gate_print();
}

void usb_drive_print_scsi(void)
{
    printf("SCSI commands seen since boot:\n");
    for (int op = 0; op < 256; op++) {
        if (s_scsi_count[op] != 0) {
            printf("  %02x %-24s %10lu%s\n", op, scsi_name((uint8_t)op), (unsigned long)s_scsi_count[op],
                   scsi_is_handled((uint8_t)op) ? "" : "   UNSUPPORTED: answered with a failed status (endpoint stall if data was expected)");
        }
    }
    printf("  TEST UNIT READY: ready %lu, not ready %lu", (unsigned long)s_tur_ready,
           (unsigned long)s_tur_not_ready);
    if (s_tur_gap_max_ms != 0) {
        printf(", interval min %lu ms / max %lu ms", (unsigned long)s_tur_gap_min_ms,
               (unsigned long)s_tur_gap_max_ms);
    }
    printf("\n  unsupported commands in total: %lu\n", (unsigned long)s_scsi_unsupported);
}
