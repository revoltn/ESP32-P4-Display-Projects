/* Raw card tests that run as a background job, so the console stays usable and Wi-Fi load
 * can be started next to them. */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The word the destructive test insists on. */
#define SD_TEST_CONFIRM_WORD "ERASE-THIS-CARD"

typedef enum {
    SD_TEST_READ,         /* sequential read, counts I/O errors; changes nothing */
    SD_TEST_VERIFY,       /* read and compare against the pattern a write test left; changes nothing */
    SD_TEST_WRITE_VERIFY, /* DESTRUCTIVE: overwrite with the pattern, then read back and compare */
} sd_test_mode_t;

typedef struct {
    sd_test_mode_t mode;
    uint32_t megabytes;
    uint32_t start_mb;
    uint32_t chunk_kb; /* transfer size per command; 8 matches the USB path */
} sd_test_args_t;

/* Starts the job. The destructive mode is refused unless USB is stopped; the caller has
 * already checked the confirmation word. */
esp_err_t sd_test_start(const sd_test_args_t *args);
void sd_test_stop(void);
bool sd_test_running(void);

#ifdef __cplusplus
}
#endif
