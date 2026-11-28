/* Serial console that accepts commands on BOTH serial ports of the board:
 *
 *   - UART0 through the CH340 (socket USB1), the primary console, 115200 baud;
 *   - the chip's USB-Serial/JTAG port (normally COM4 on the owner's PC), which IDF only
 *     uses as an output-only secondary console.
 *
 * Output (printf, logs) goes to both ports, as IDF does for a secondary console. Input from
 * either port is collected by a small line reader per port and run by one executor task,
 * one command at a time: esp_console_run() works on a single global buffer and is not
 * safe to call from two tasks at once.
 *
 * Line editing is deliberately simple: printable characters, Backspace, Ctrl+U (clear the
 * line), Ctrl+C (drop the line). Cursor keys are ignored. Enter accepts CR, LF or CR LF.
 */
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CONSOLE_PROMPT "s1> "

/* esp_console_init() and the command lock. Call before registering commands. */
esp_err_t console_io_init(void);

/* Run one command line under the command lock, as if it had been typed. Prints a line for
 * an unknown command. Returns the command's own return value (0 = success), or -1 when
 * the command could not be run. */
int console_io_run(const char *line);

/* Start the executor and the two port readers, then print the first prompt. */
esp_err_t console_io_start(void);

#ifdef __cplusplus
}
#endif
