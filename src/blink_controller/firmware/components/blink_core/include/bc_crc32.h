/*
 * blink_core: CRC-32 (IEEE 802.3), the checksum sent with every clip upload.
 * SPDX-License-Identifier: MIT
 */
#ifndef BC_CRC32_H
#define BC_CRC32_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Running CRC-32. Start with crc = 0; pass the previous result to continue.
 * bc_crc32_update(0, "123456789", 9) == 0xCBF43926. */
uint32_t bc_crc32_update(uint32_t crc, const void *data, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* BC_CRC32_H */
