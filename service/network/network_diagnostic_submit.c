/**
 * @file network_diagnostic_submit.c
 * @brief LinkG维护任务跨入口提交互斥
 * @author Dawn
 * @version 1.0.0
 * @date 2026-12-03
 */

#include "linkg_diagnostic_submit.h"

#include <pthread.h>

/****************************** 全局上下文 ******************************/

static pthread_mutex_t g_diagnostic_submit_lock = PTHREAD_MUTEX_INITIALIZER; // 维护任务提交锁

/****************************** 任务提交 ******************************/

/**
 * @brief 尝试独占维护任务的状态检查及提交阶段。
 *
 * 不跨线程移交，不持有至后台任务结束。
 */
int linkg_diagnostic_submit_begin(void)
{
    int ret;

    ret = pthread_mutex_trylock(&g_diagnostic_submit_lock);

    return ret == 0 ? 0 : -ret;
}

/**
 * @brief 由提交线程释放维护任务提交锁。
 */
void linkg_diagnostic_submit_end(void)
{
    pthread_mutex_unlock(&g_diagnostic_submit_lock);
}
