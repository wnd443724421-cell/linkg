/**
 * @file upgrade.h
 * @brief RG255AA-CN 全量升级入口
 */
#ifndef QDLOADER_UPGRADE_H
#define QDLOADER_UPGRADE_H
#include <stdio.h>

typedef enum
{
    QD_EXIT_SUCCESS = 0,        // 操作完成
    QD_EXIT_FAILURE = 1,        // 常规失败，本次未进入 Flash 写入相关阶段
    QD_EXIT_USAGE = 2,          // 命令行参数错误
    QD_EXIT_FLASH_UNKNOWN = 3,  // 已进入写入相关阶段，尚未确认完成
    QD_EXIT_RECOVERY_FAILED = 4 // 已确认写入完成，之后的恢复或版本校验失败
} qd_exit_code_t;

qd_exit_code_t qd_upgrade(FILE *firmware, const char *port, const char *revision, int check_only, int version_only);

#endif
