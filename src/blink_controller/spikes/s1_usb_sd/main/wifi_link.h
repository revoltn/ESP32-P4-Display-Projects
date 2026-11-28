/* Wi-Fi through the ESP32-C6 coprocessor (esp_wifi_remote over esp_hosted SDIO, slot 1).
 * Credentials live in NVS, never in a file. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Create the RPC lock and register for coprocessor events. Call once at boot. This does
 * not touch the coprocessor. */
void wifi_link_boot(void);

esp_err_t wifi_link_set_credentials(const char *ssid, const char *pass);
esp_err_t wifi_link_forget(void);
bool wifi_link_have_credentials(void);

/* Bring up the coprocessor link (esp_wifi_init + start), no association. With `hold_sd`
 * the card is kept off the shared SDMMC controller while that happens. */
bool wifi_link_up(bool hold_sd);
/* Blocking: link up if needed, then associate with the stored credentials. */
bool wifi_link_join(void);
void wifi_link_leave(void);
bool wifi_link_is_connected(void);
void wifi_link_ip(char *out, size_t cap);

void wifi_link_scan_print(void);
void wifi_link_print_status(void);
void wifi_link_print_brief(void);

#ifdef __cplusplus
}
#endif
