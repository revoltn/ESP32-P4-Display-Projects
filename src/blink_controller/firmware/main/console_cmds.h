/* Console commands (both serial ports): provisioning, status and the spike S2 switches.
 * SPDX-License-Identifier: MIT
 *
 * bedside_clock's on-screen Wi-Fi form lives inside its 2000-line settings screen and its
 * settings module, so it is not reusable here; provisioning in M1 is by these commands
 * (technical approach 3.10 plans a provisioning screen and the diagnostics web page later). */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

void console_cmds_register(void);

#ifdef __cplusplus
}
#endif
