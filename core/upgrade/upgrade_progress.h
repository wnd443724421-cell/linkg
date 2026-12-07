/**
 * @file upgrade_progress.h
 * @brief 升级子阶段进度反馈接口
 */

#ifndef UPGRADE_PROGRESS_H
#define UPGRADE_PROGRESS_H

#include <stdbool.h>

/****************************** 进度反馈 ******************************/

typedef void (*upgrade_progress_t)(unsigned int percent, bool indeterminate, const char *message, void *context);

#endif // UPGRADE_PROGRESS_H
