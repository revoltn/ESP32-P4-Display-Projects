/* s1_usb_sd: firmware for spikes S1 (socket, cable, SD) and S2 (Sync Module acceptance) of
 * src/blink_controller/docs/technical_approach_v01.md, section 7.1.
 *
 * Board: Guition JC8012P4A1C 10.1" (ESP32-P4 rev v1.3, ESP32-C6 over SDIO). The display is
 * not initialised: everything is driven from the serial console, which accepts commands
 * on both serial ports (console_io.c): UART0 through the CH340 socket at 115200 baud, and
 * the chip's USB-Serial/JTAG port.
 *
 * Nothing starts by itself. After boot the card is unpowered, USB is off and the Wi-Fi
 * coprocessor link is down, so each bring-up order can be tried by hand. The only way
 * anything runs without being typed at that moment is a command list the operator stored
 * with "autorun set ..." (empty by default). The procedure is in README.md next to this
 * project.
 */
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/sdmmc_host.h"
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_event.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "nvs_flash.h"

#include "cmds.h"
#include "common.h"
#include "console_io.h"
#include "diag.h"
#include "evt.h"
#include "sd_trace.h"
#include "usb_drive.h"
#include "wifi_link.h"

static const char *TAG = "s1";

void app_main(void)
{
    diag_boot();

    const esp_app_desc_t *app = esp_app_get_description();
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    printf("\n=== s1_usb_sd: spike S1/S2 firmware (%s %s, ESP-IDF %s) ===\n", app->date, app->time,
           esp_get_idf_version());
    printf("ESP32-P4 revision v%d.%d, %d cores\n", chip.revision / 100, chip.revision % 100, chip.cores);

    /* The NVS partition is shared with bedside_clock's settings (same partition table), so
     * it is never erased here, whatever nvs_flash_init() says. */
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_init: %s. Not erasing (the partition holds bedside_clock's settings); "
                 "stored Wi-Fi credentials, identity and autorun are unavailable.", esp_err_to_name(err));
    }
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    evt_init();
    ESP_ERROR_CHECK(sd_trace_init());
    usb_drive_init();
    wifi_link_boot();
    evt_log("BOOT", "s1_usb_sd up");

    diag_print_boot();
    usb_drive_boot_selfcheck();

    /* esp_hosted initialises the SDMMC host and slot 1 from a constructor, before app_main.
     * Recorded here because it decides what "SD first" and "Wi-Fi first" can mean. */
    sdmmc_host_state_t hs = { 0 };
    sdmmc_host_get_state(&hs);
    printf("SDMMC host at app start: %s, %d slot(s) initialised (esp_hosted claims slot 1 at start-up)\n",
           hs.host_initialized ? "initialised" : "NOT initialised", hs.num_of_init_slots);
    diag_print_heap();

    ESP_ERROR_CHECK(console_io_init());
    cmds_register();

    cmds_autorun();

    printf("Ready at %lld ms after boot. Commands are accepted on the CH340 UART (USB1) and on the\n"
           "USB-Serial/JTAG port. Type \"help\" for the commands, \"status\" for a summary.\n",
           (long long)(s1_now_us() / 1000));
    ESP_ERROR_CHECK(console_io_start());
}
