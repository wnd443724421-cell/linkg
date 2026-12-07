/**
 * @file std_c.h
 * @brief QDloader 通用类型、日志与进度接口
 */
#ifndef QDLOADER_STD_C_H
#define QDLOADER_STD_C_H

#include <endian.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void qd_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
void set_transfer_allbytes(long long bytes);
void update_transfer_bytes(long long bytes);

#define dprintf qd_log

#endif
