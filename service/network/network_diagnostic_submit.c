/**
 * @file network_diagnostic_submit.c
 * @brief LinkG维护任务跨入口提交互斥
 * @author Dawn
 * @version 1.0.0
 * @date 2026-12-03
 */

#include "linkg_diagnostic_submit.h"

#include <pthread.h>

#include "linkg_network_scan.h"
#include "linkg_rf_test.h"
#include "linkg_upgrade.h"
#include "linkg_uart_diagnostic.h"
#include "web_speedtest.h"

/****************************** 全局上下文 ******************************/

static pthread_mutex_t g_diagnostic_submit_lock = PTHREAD_MUTEX_INITIALIZER; // 维护任务提交锁

/****************************** 状态查询 ******************************/

/**
 * @brief 检查所有主动诊断及升级任务的活动状态。
 *
 * 准入判断必须与任务提交一起受提交锁保护；各Worker负责发布和清除自己的活动状态。
 */
bool linkg_diagnostic_is_busy(void)
{
    linkg_upgrade_status_t         upgrade;
    linkg_web_speedtest_status_t   speedtest;
    linkg_uart_diagnostic_status_t uart;

    if (linkg_network_scan_active() || linkg_rf_test_active())
    {
        return true;
    }

    if (linkg_upgrade_get_status(&upgrade) == 0 &&
        upgrade.state != LINKG_UPGRADE_STATE_IDLE &&
        upgrade.state != LINKG_UPGRADE_STATE_FAILED)
    {
        return true;
    }

    if (_linkg_web_speedtest_get(0U, &speedtest) == 0 &&
        speedtest.state >= LINKG_WEB_SPEEDTEST_STARTING &&
        speedtest.state <= LINKG_WEB_SPEEDTEST_LISTENING)
    {
        return true;
    }

    if (linkg_uart_diagnostic_get_status(0U, &uart) == 0 &&
        uart.state >= LINKG_UART_DIAGNOSTIC_STATE_STARTING &&
        uart.state <= LINKG_UART_DIAGNOSTIC_STATE_RESTORING)
    {
        return true;
    }

    return false;
}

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
