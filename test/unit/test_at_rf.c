/**
 * @file test_at_rf.c
 * @brief LinkG AT工厂射频测试指令测试
 * @author Dawn
 * @version 1.0.0
 * @date 2026-12-03
 */

#include "test_assert.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "at_internal.h"
#include "linkg_config.h"
#include "linkg_diagnostic_submit.h"
#include "linkg_lifecycle.h"
#include "linkg_network_scan.h"
#include "linkg_rf_test.h"
#include "linkg_upgrade.h"
#include "linkg_uart_diagnostic.h"
#include "web_speedtest.h"

/****************************** 测试上下文 ******************************/

static bool                          g_test_factory_authorized;      // 模拟工厂授权
static bool                          g_test_exit_requested;          // 模拟应用退出状态
static bool                          g_test_import_pending;          // 模拟配置导入状态
static bool                          g_test_scan_active;             // 模拟信道扫描状态
static bool                          g_test_rf_active;               // 模拟射频任务状态
static bool                          g_test_transaction_locked;      // 模拟配置事务锁
static int                           g_test_transaction_error;       // 配置事务错误注入
static int                           g_test_start_error;             // 射频任务提交错误注入
static uint32_t                      g_test_start_count;             // 射频任务提交次数
static uint32_t                      g_test_auth_check_count;        // 工厂授权检查次数
static uint32_t                      g_test_transaction_begin_count; // 配置事务获取次数
static uint32_t                      g_test_transaction_end_count;   // 配置事务释放次数
static uint32_t                      g_test_job_id;                  // 模拟射频任务编号
static linkg_rf_params_t             g_test_params;                  // 捕获的射频参数
static linkg_upgrade_state_t         g_test_upgrade_state;           // 模拟升级任务状态
static linkg_web_speedtest_state_t   g_test_speedtest_state;         // 模拟测速任务状态
static linkg_uart_diagnostic_state_t g_test_uart_state;              // 模拟串口诊断状态

/****************************** AT处理替身 ******************************/

/**
 * @brief 提供未参与本测试的基础AT Handler替身。
 */
int _linkg_at_handler_basic(const linkg_at_request_context_t *context, linkg_at_form_t form, const char *arguments, char *data, size_t data_size)
{
    (void)context;
    (void)form;
    (void)arguments;
    (void)data;
    (void)data_size;

    return -EINVAL;
}

/**
 * @brief 提供未参与本测试的工厂授权Handler替身。
 */
int _linkg_at_handler_factory(const linkg_at_request_context_t *context, linkg_at_form_t form, const char *arguments, char *data, size_t data_size)
{
    (void)context;
    (void)form;
    (void)arguments;
    (void)data;
    (void)data_size;

    return -EINVAL;
}

/**
 * @brief 提供未参与本测试的APN Handler替身。
 */
int _linkg_at_handler_apn(const linkg_at_request_context_t *context, linkg_at_form_t form, const char *arguments, char *data, size_t data_size)
{
    (void)context;
    (void)form;
    (void)arguments;
    (void)data;
    (void)data_size;

    return -EINVAL;
}

/**
 * @brief 提供未参与本测试的Cellular Handler替身。
 */
int _linkg_at_handler_cellular(const linkg_at_request_context_t *context, linkg_at_form_t form, const char *arguments, char *data, size_t data_size)
{
    (void)context;
    (void)form;
    (void)arguments;
    (void)data;
    (void)data_size;

    return -EINVAL;
}

/**
 * @brief 提供未参与本测试的SSH Handler替身。
 */
int _linkg_at_handler_ssh(const linkg_at_request_context_t *context, linkg_at_form_t form, const char *arguments, char *data, size_t data_size)
{
    (void)context;
    (void)form;
    (void)arguments;
    (void)data;
    (void)data_size;

    return -EINVAL;
}

/****************************** 权限及配置接口替身 ******************************/

/**
 * @brief 返回测试指定的工厂授权状态。
 */
bool _linkg_at_auth_allowed(const linkg_at_request_context_t *context)
{
    (void)context;

    g_test_auth_check_count++;
    return g_test_factory_authorized;
}

/**
 * @brief 模拟获取配置事务。
 */
int linkg_config_transaction_begin(void)
{
    g_test_transaction_begin_count++;
    if (g_test_transaction_error != 0)
    {
        return g_test_transaction_error;
    }

    if (g_test_transaction_locked)
    {
        return -EBUSY;
    }

    g_test_transaction_locked = true;
    return 0;
}

/**
 * @brief 释放模拟配置事务。
 */
void linkg_config_transaction_end(void)
{
    g_test_transaction_end_count++;
    g_test_transaction_locked = false;
}

/**
 * @brief 返回测试指定的应用退出状态。
 */
bool linkg_lifecycle_is_exit_requested(void)
{
    return g_test_exit_requested;
}

/**
 * @brief 返回测试指定的配置导入状态。
 */
bool linkg_config_import_pending(void)
{
    return g_test_import_pending;
}

/**
 * @brief 返回测试指定的信道扫描状态。
 */
bool linkg_network_scan_active(void)
{
    return g_test_scan_active;
}

/****************************** 射频及诊断接口替身 ******************************/

/**
 * @brief 返回测试指定的射频任务状态。
 */
bool linkg_rf_test_active(void)
{
    return g_test_rf_active;
}

/**
 * @brief 捕获固定射频参数并模拟提交后台任务。
 */
int linkg_rf_test_start(const linkg_rf_params_t *params, uint32_t *job_id)
{
    if (params == NULL || job_id == NULL)
    {
        return -EINVAL;
    }

    g_test_start_count++;
    g_test_params = *params;
    if (g_test_start_error != 0)
    {
        return g_test_start_error;
    }

    *job_id = g_test_job_id;
    return 0;
}

/**
 * @brief 提供取消接口替身。
 */
int linkg_rf_test_cancel(uint32_t job_id)
{
    (void)job_id;
    return 0;
}

/**
 * @brief 返回测试指定的升级任务状态。
 */
int linkg_upgrade_get_status(linkg_upgrade_status_t *status)
{
    if (status == NULL)
    {
        return -EINVAL;
    }

    memset(status, 0, sizeof(*status));
    status->state = g_test_upgrade_state;
    return 0;
}

/**
 * @brief 返回测试指定的测速任务状态。
 */
int _linkg_web_speedtest_get(uint32_t job_id, linkg_web_speedtest_status_t *status)
{
    (void)job_id;
    if (status == NULL)
    {
        return -EINVAL;
    }

    memset(status, 0, sizeof(*status));
    status->state = g_test_speedtest_state;
    return 0;
}

/**
 * @brief 返回测试指定的串口诊断任务状态。
 */
int linkg_uart_diagnostic_get_status(uint32_t job_id, linkg_uart_diagnostic_status_t *status)
{
    (void)job_id;
    if (status == NULL)
    {
        return -EINVAL;
    }

    memset(status, 0, sizeof(*status));
    status->state = g_test_uart_state;
    return 0;
}

/****************************** 测试辅助 ******************************/

/**
 * @brief 重置授权、互斥状态和射频任务模拟结果。
 */
static void _test_reset(void)
{
    g_test_factory_authorized       = true;
    g_test_exit_requested           = false;
    g_test_import_pending           = false;
    g_test_scan_active              = false;
    g_test_rf_active                = false;
    g_test_transaction_locked       = false;
    g_test_transaction_error        = 0;
    g_test_start_error              = 0;
    g_test_start_count              = 0U;
    g_test_auth_check_count         = 0U;
    g_test_transaction_begin_count  = 0U;
    g_test_transaction_end_count    = 0U;
    g_test_job_id                   = 7U;
    g_test_upgrade_state            = LINKG_UPGRADE_STATE_IDLE;
    g_test_speedtest_state          = LINKG_WEB_SPEEDTEST_IDLE;
    g_test_uart_state               = LINKG_UART_DIAGNOSTIC_STATE_IDLE;
    memset(&g_test_params, 0, sizeof(g_test_params));
}

/**
 * @brief 通过真实AT分发器发送一条指令。
 */
static int _test_dispatch(const char *request, char *response, size_t response_size)
{
    linkg_at_request_context_t context = {0};
    size_t                     response_length;

    return _linkg_at_dispatch_request(&context,
                                      request,
                                      strlen(request),
                                      response,
                                      response_size,
                                      &response_length);
}

/**
 * @brief 检查固定参数及异步受理响应。
 */
static void _test_check_fixed_params(uint32_t duration_sec, const char *response)
{
    TEST_CHECK_EQ(g_test_params.rat, 1U);
    TEST_CHECK_EQ(g_test_params.band, 41U);
    TEST_CHECK_EQ(g_test_params.bandwidth_code, 5U);
    TEST_CHECK_EQ(g_test_params.frequency_khz, 2593000U);
    TEST_CHECK_EQ(g_test_params.duration_sec, duration_sec);
    TEST_CHECK(strstr(response, "accepted,job_id=7") != NULL);
}

/****************************** 指令测试 ******************************/

/**
 * @brief 验证无参数指令使用默认20秒固定配置。
 */
static void test_rf_test_default_duration(void)
{
    char response[512];

    _test_reset();

    TEST_CHECK_EQ(_test_dispatch("AT+RFTEST", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "duration_sec=20") != NULL);
    TEST_CHECK_EQ(g_test_start_count, 1U);
    _test_check_fixed_params(20U, response);
    TEST_CHECK_EQ(g_test_transaction_begin_count, 1U);
    TEST_CHECK_EQ(g_test_transaction_end_count, 1U);
    TEST_CHECK(!g_test_transaction_locked);
}

/**
 * @brief 验证自定义时长及允许的上下边界。
 */
static void test_rf_test_custom_duration(void)
{
    char response[512];

    _test_reset();
    TEST_CHECK_EQ(_test_dispatch("AT+RFTEST=30", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "duration_sec=30") != NULL);
    _test_check_fixed_params(30U, response);

    _test_reset();
    TEST_CHECK_EQ(_test_dispatch("AT+RFTEST=10", response, sizeof(response)), 0);
    _test_check_fixed_params(10U, response);

    _test_reset();
    TEST_CHECK_EQ(_test_dispatch("AT+RFTEST=120", response, sizeof(response)), 0);
    _test_check_fixed_params(120U, response);
}

/**
 * @brief 验证非法时长和未开放的请求形式不会提交任务。
 */
static void test_rf_test_invalid_requests(void)
{
    static const char *const requests[] =
    {
        "AT+RFTEST=",
        "AT+RFTEST=9",
        "AT+RFTEST=121",
        "AT+RFTEST=abc",
        "AT+RFTEST=30s",
        "AT+RFTEST=1.5",
        "AT+RFTEST?",
        "AT+RFTEST=?"
    };
    char   response[512];
    size_t index;

    _test_reset();

    for (index = 0U; index < sizeof(requests) / sizeof(requests[0]); index++)
    {
        TEST_CHECK_EQ(_test_dispatch(requests[index], response, sizeof(response)), 0);
        TEST_CHECK(strstr(response, "ERROR") != NULL);
    }

    TEST_CHECK_EQ(g_test_start_count, 0U);
    TEST_CHECK_EQ(g_test_transaction_begin_count, 0U);
}

/**
 * @brief 验证射频测试必须通过工厂授权。
 */
static void test_rf_test_factory_authorization(void)
{
    char response[512];

    _test_reset();
    g_test_factory_authorized = false;

    TEST_CHECK_EQ(_test_dispatch("AT+RFTEST", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "ERROR") != NULL);
    TEST_CHECK_EQ(g_test_auth_check_count, 1U);
    TEST_CHECK_EQ(g_test_start_count, 0U);
    TEST_CHECK_EQ(g_test_transaction_begin_count, 0U);
}

/**
 * @brief 验证其他维护任务、扫描及退出期间拒绝启动。
 */
static void test_rf_test_task_conflicts(void)
{
    char response[512];

    _test_reset();
    g_test_upgrade_state = LINKG_UPGRADE_STATE_INSTALLING;
    TEST_CHECK_EQ(_test_dispatch("AT+RFTEST", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "ERROR") != NULL);
    TEST_CHECK_EQ(g_test_start_count, 0U);

    _test_reset();
    g_test_speedtest_state = LINKG_WEB_SPEEDTEST_RUNNING;
    TEST_CHECK_EQ(_test_dispatch("AT+RFTEST", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "ERROR") != NULL);
    TEST_CHECK_EQ(g_test_start_count, 0U);

    _test_reset();
    g_test_uart_state = LINKG_UART_DIAGNOSTIC_STATE_RUNNING;
    TEST_CHECK_EQ(_test_dispatch("AT+RFTEST", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "ERROR") != NULL);
    TEST_CHECK_EQ(g_test_start_count, 0U);

    _test_reset();
    g_test_scan_active = true;
    TEST_CHECK_EQ(_test_dispatch("AT+RFTEST", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "ERROR") != NULL);
    TEST_CHECK_EQ(g_test_start_count, 0U);

    _test_reset();
    g_test_rf_active = true;
    TEST_CHECK_EQ(_test_dispatch("AT+RFTEST", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "ERROR") != NULL);
    TEST_CHECK_EQ(g_test_start_count, 0U);

    _test_reset();
    g_test_exit_requested = true;
    TEST_CHECK_EQ(_test_dispatch("AT+RFTEST", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "ERROR") != NULL);
    TEST_CHECK_EQ(g_test_start_count, 0U);
    TEST_CHECK_EQ(g_test_transaction_begin_count, 0U);
}

/**
 * @brief 验证配置事务冲突及底层提交失败均正确释放事务。
 */
static void test_rf_test_submit_errors(void)
{
    char response[512];

    _test_reset();
    TEST_CHECK_EQ(linkg_diagnostic_submit_begin(), 0);
    TEST_CHECK_EQ(_test_dispatch("AT+RFTEST", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "ERROR") != NULL);
    TEST_CHECK_EQ(g_test_start_count, 0U);
    TEST_CHECK_EQ(g_test_transaction_begin_count, 0U);
    linkg_diagnostic_submit_end();

    _test_reset();
    g_test_transaction_error = -EBUSY;
    TEST_CHECK_EQ(_test_dispatch("AT+RFTEST", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "ERROR") != NULL);
    TEST_CHECK_EQ(g_test_start_count, 0U);
    TEST_CHECK_EQ(g_test_transaction_end_count, 0U);

    _test_reset();
    g_test_start_error = -EINPROGRESS;
    TEST_CHECK_EQ(_test_dispatch("AT+RFTEST", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "ERROR") != NULL);
    TEST_CHECK_EQ(g_test_start_count, 1U);
    TEST_CHECK_EQ(g_test_transaction_end_count, 1U);
    TEST_CHECK(!g_test_transaction_locked);
}

/**
 * @brief 验证统一准入覆盖任务准备、运行、恢复及终态。
 */
static void test_diagnostic_admission(void)
{
    _test_reset();

    TEST_CHECK_EQ(linkg_diagnostic_submit_begin(), 0);
    TEST_CHECK(!linkg_diagnostic_is_busy());

    g_test_upgrade_state = LINKG_UPGRADE_STATE_PENDING;
    TEST_CHECK(linkg_diagnostic_is_busy());
    g_test_upgrade_state = LINKG_UPGRADE_STATE_REBOOT_PENDING;
    TEST_CHECK(linkg_diagnostic_is_busy());
    g_test_upgrade_state = LINKG_UPGRADE_STATE_FAILED;
    TEST_CHECK(!linkg_diagnostic_is_busy());

    g_test_speedtest_state = LINKG_WEB_SPEEDTEST_STARTING;
    TEST_CHECK(linkg_diagnostic_is_busy());
    g_test_speedtest_state = LINKG_WEB_SPEEDTEST_LISTENING;
    TEST_CHECK(linkg_diagnostic_is_busy());
    g_test_speedtest_state = LINKG_WEB_SPEEDTEST_COMPLETED;
    TEST_CHECK(!linkg_diagnostic_is_busy());

    g_test_uart_state = LINKG_UART_DIAGNOSTIC_STATE_STARTING;
    TEST_CHECK(linkg_diagnostic_is_busy());
    g_test_uart_state = LINKG_UART_DIAGNOSTIC_STATE_RESTORING;
    TEST_CHECK(linkg_diagnostic_is_busy());
    g_test_uart_state = LINKG_UART_DIAGNOSTIC_STATE_CANCELLED;
    TEST_CHECK(!linkg_diagnostic_is_busy());

    g_test_scan_active = true;
    TEST_CHECK(linkg_diagnostic_is_busy());
    g_test_scan_active = false;
    g_test_rf_active = true;
    TEST_CHECK(linkg_diagnostic_is_busy());
    g_test_rf_active = false;

    TEST_CHECK(!linkg_diagnostic_is_busy());
    linkg_diagnostic_submit_end();
}

/**
 * @brief 配置导入期间拒绝射频任务，并保持提交锁可再次获取。
 */
static void test_rf_test_import_pending(void)
{
    char response[512];

    _test_reset();
    g_test_import_pending = true;

    TEST_CHECK_EQ(_test_dispatch("AT+RFTEST", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "ERROR") != NULL);
    TEST_CHECK_EQ(g_test_start_count, 0U);
    TEST_CHECK_EQ(linkg_diagnostic_submit_begin(), 0);
    linkg_diagnostic_submit_end();
}

/****************************** 测试入口 ******************************/

/**
 * @brief 执行AT工厂射频测试指令测试。
 */
int main(void)
{
    TEST_RUN(test_rf_test_default_duration);
    TEST_RUN(test_rf_test_custom_duration);
    TEST_RUN(test_rf_test_invalid_requests);
    TEST_RUN(test_rf_test_factory_authorization);
    TEST_RUN(test_rf_test_task_conflicts);
    TEST_RUN(test_rf_test_submit_errors);
    TEST_RUN(test_diagnostic_admission);
    TEST_RUN(test_rf_test_import_pending);

    return linkg_test_finish("at_rf");
}
