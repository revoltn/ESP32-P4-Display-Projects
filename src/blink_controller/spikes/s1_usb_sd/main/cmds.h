/* Console commands of the S1/S2 spike firmware. */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Register every command with esp_console and start the live-trace printer task. */
void cmds_register(void);

/* Run the command list stored with "autorun set ...", if any. Skipped after a crash. */
void cmds_autorun(void);

#ifdef __cplusplus
}
#endif
