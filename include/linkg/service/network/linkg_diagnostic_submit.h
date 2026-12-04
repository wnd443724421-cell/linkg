/**
 * @file linkg_diagnostic_submit.h
 * @brief LinkG维护任务提交互斥接口
 */

#ifndef LINKG_DIAGNOSTIC_SUBMIT_H
#define LINKG_DIAGNOSTIC_SUBMIT_H

#include <stdbool.h>

/****************************** 状态查询 ******************************/

bool linkg_diagnostic_is_busy(void);

/****************************** 任务提交 ******************************/

int  linkg_diagnostic_submit_begin(void);
void linkg_diagnostic_submit_end(void);

#endif // LINKG_DIAGNOSTIC_SUBMIT_H
