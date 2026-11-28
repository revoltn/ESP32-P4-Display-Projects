/* Serial console that accepts commands on BOTH serial ports of the board:
 *
 *   - UART0 through the CH340 (socket USB1), the primary console, 115200 baud;
 *   - the chip's USB-Serial/JTAG port, which IDF only uses as an output-only secondary console.
 *
 * Provenance: copied from spikes/s1_usb_sd/main/console_io.h (MIT, same author); only the
 * prompt changed. Output goes to both ports. Input from either port is collected by a small
 * line reader per port and run by one executor task, one command at a time.
 *
 * Line editing: printable characters, Backspace, Ctrl+U (clear the line), Ctrl+C (drop the
 * line). Typed characters are echoed, passwords included: clear the terminal afterwards. */
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CONSOLE_PROMPT "bc> "

/* esp_console_init() and the command lock. Call before registering commands. */
esp_err_t console_io_init(void);

/* Run one command line under the command lock, as if it had been typed. */
int console_io_run(const char *line);

/* Start the executor and the two port readers, then print the first prompt. */
esp_err_t console_io_start(void);

#ifdef __cplusplus
}
#endif
