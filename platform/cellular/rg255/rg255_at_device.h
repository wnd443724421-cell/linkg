/**
 * @file rg255_at_device.h
 * @brief RG255 USB AT接口动态识别
 */

#ifndef RG255_AT_DEVICE_H
#define RG255_AT_DEVICE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/****************************** 设备识别 ******************************/

int rg255_at_device_find(char *device, size_t size);

#ifdef __cplusplus
}
#endif

#endif
