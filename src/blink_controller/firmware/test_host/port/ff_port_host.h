/*
 * PC port of the pieces FatFs expects from its environment.
 * SPDX-License-Identifier: MIT
 */
#ifndef FF_PORT_HOST_H
#define FF_PORT_HOST_H

#include "ff.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The value get_fattime() returns. f_mkfs() derives the volume serial number
 * from it, so tests set it to get distinct serials. */
void ff_port_set_fattime(DWORD fattime);

/* Pack a UTC date and time into FAT format. */
DWORD ff_port_fattime(unsigned year, unsigned month, unsigned day,
                      unsigned hour, unsigned minute, unsigned second);

#ifdef __cplusplus
}
#endif

#endif
