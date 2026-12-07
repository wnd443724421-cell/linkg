/**
 * @file upgrade_cellular.h
 * @brief 5G模组可选固件包解析内部接口
 */

#ifndef UPGRADE_CELLULAR_H
#define UPGRADE_CELLULAR_H

#include <stdbool.h>
#include <limits.h>

#include "upgrade_progress.h"

/****************************** 模块常量 ******************************/

#define UPGRADE_CELLULAR_VERSION_MAX 129U // 目标版本容量，包含字符串结束符

/****************************** 固件信息 ******************************/

typedef struct
{
    bool present;                               // 升级包是否包含5G固件
    char firmware_path[PATH_MAX];                // 已校验的临时FBF文件路径
    char version[UPGRADE_CELLULAR_VERSION_MAX]; // 目标ATI Revision
} upgrade_cellular_package_t;

/****************************** 固件包解析 ******************************/

int upgrade_cellular_package_read(const char *upgrade_dir, upgrade_cellular_package_t *package);

/****************************** 固件升级 ******************************/

int upgrade_cellular_install_ex(const char *upgrade_dir, const upgrade_cellular_package_t *package, upgrade_progress_t progress, void *context);
int upgrade_cellular_install(const char *upgrade_dir, const upgrade_cellular_package_t *package);

#endif // UPGRADE_CELLULAR_H
