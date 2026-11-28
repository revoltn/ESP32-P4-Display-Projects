/* PC stand-in for <sys/param.h>, which MSVC does not have: ffconf.h wants MIN and MAX.
 * SPDX-License-Identifier: MIT */
#ifndef BLINK_HOST_SYS_PARAM_H
#define BLINK_HOST_SYS_PARAM_H
#ifndef MIN
#define MIN(a, b) (((a) < (b)) ? (a) : (b))
#endif
#ifndef MAX
#define MAX(a, b) (((a) > (b)) ? (a) : (b))
#endif
#endif
