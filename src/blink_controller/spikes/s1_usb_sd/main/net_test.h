/* TCP throughput test against spikes/tools/net_peer.py on a PC. Runs as a background job
 * so card traffic (USB host, or the raw card tests) can run next to it: that is how the
 * contention on the shared SDMMC controller is measured. */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NET_TEST_DEFAULT_PORT 5201

/* tx = true: this device sends. tx = false: the PC sends. */
esp_err_t net_test_start(bool tx, const char *ip, uint16_t port, uint32_t seconds);
void net_test_stop(void);
bool net_test_running(void);

#ifdef __cplusplus
}
#endif
