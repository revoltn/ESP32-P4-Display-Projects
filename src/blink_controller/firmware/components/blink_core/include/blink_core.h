/*
 * blink_core: hardware-independent core of the blink_controller firmware.
 * SPDX-License-Identifier: MIT
 *
 * Include this for everything except the FatFs binding, which needs FatFs's
 * headers and is included separately as "bc_fatfs.h".
 */
#ifndef BLINK_CORE_H
#define BLINK_CORE_H

#include "bc_config.h"
#include "bc_types.h"
#include "bc_crc32.h"
#include "bc_json.h"
#include "bc_blkdev.h"
#include "bc_sm2path.h"
#include "bc_mp4.h"
#include "bc_journal.h"
#include "bc_gate.h"
#include "bc_drive.h"
#include "bc_fs.h"
#include "bc_clips.h"
#include "bc_scan.h"
#include "bc_upload.h"
#include "bc_hubmsg.h"
#include "bc_alert.h"
#include "bc_chime.h"
#include "bc_live.h"
#include "bc_hublink.h"
#include "bc_boot.h"

#define BLINK_CORE_VERSION "0.3.0"

#endif /* BLINK_CORE_H */
