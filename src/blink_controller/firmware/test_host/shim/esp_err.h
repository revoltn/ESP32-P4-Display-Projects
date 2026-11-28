/* PC stand-in for the part of esp_err.h that diskio_impl.h uses. SPDX-License-Identifier: MIT */
#ifndef BLINK_HOST_ESP_ERR_H
#define BLINK_HOST_ESP_ERR_H
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERR_NOT_FOUND 0x105
#endif
