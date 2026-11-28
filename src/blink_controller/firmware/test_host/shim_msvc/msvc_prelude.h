/*
 * Force-included (/FI) into every file of the PC test build under MSVC.
 * SPDX-License-Identifier: MIT
 *
 * FatFs's ff.h has a branch for "_WIN32" that includes <windows.h> and types DWORD as
 * unsigned long. The ESP32-P4 build takes the C99 branch instead (DWORD = uint32_t), and so must
 * the tests, or they would test a different FatFs. The C runtime headers are included here first,
 * while _WIN32 is still defined (they need it); their include guards make every later #include of
 * them a no-op. Then _WIN32 is removed so that ff.h sees what the target compiler sees.
 */
#ifndef BLINK_HOST_MSVC_PRELUDE_H
#define BLINK_HOST_MSVC_PRELUDE_H

#include <ctype.h>
#include <errno.h>
#include <float.h>
#include <inttypes.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#undef _WIN32

#endif
