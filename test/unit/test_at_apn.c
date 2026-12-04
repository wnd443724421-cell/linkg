/**
 * @file test_at_apn.c
 * @brief LinkG AT APN配置及Cellular重启指令测试
 * @author Dawn
 * @version 1.0.0
 * @date 2026-12-01
 */

#include "test_assert.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "at_internal.h"
#include "config_internal.h"
#include "linkg_config.h"
#include "linkg_diagnostic_submit.h"
#include "linkg_lifecycle.h"
#include "linkg_network.h"

/****************************** 测试上下文 ******************************/

static linkg_config_t          g_test_config;          // 模拟当前全局配置
static linkg_config_t          g_test_saved_config;    // 模拟持久化配置
static linkg_cellular_config_t g_test_network_config;  // 模拟Network目标配置

static int g_test_transaction_error;          // 配置事务错误注入
static int g_test_snapshot_error;             // 配置快照错误注入
static int g_test_save_error;                 // 配置保存错误注入
static int g_test_replace_error;              // 运行配置替换错误注入
static int g_test_network_config_error;       // Network配置更新错误注入
static int g_test_restart_error;              // Cellular重启错误注入
static int g_test_transaction_locked;         // 模拟配置事务持有状态
static int g_test_save_count;                 // 配置保存调用次数
static int g_test_replace_count;              // 运行配置替换调用次数
static int g_test_network_config_set_count;   // Network配置更新调用次数
static int g_test_restart_count;              // Cellular重启调用次数
static bool g_test_diagnostic_busy;           // 模拟其他诊断任务活动
static bool g_test_diagnostic_locked;         // 模拟维护任务提交锁
static int g_test_auth_check_count;           // 工厂权限检查调用次数

/****************************** 维护准入替身 ******************************/

/**
 * @brief 模拟获取公共提交锁。
 */
int linkg_diagnostic_submit_begin(void)
{
    if (g_test_diagnostic_locked)
    {
        return -EBUSY;
    }

    g_test_diagnostic_locked = true;

    return 0;
}

/**
 * @brief 模拟释放公共提交锁。
 */
void linkg_diagnostic_submit_end(void)
{
    g_test_diagnostic_locked = false;
}

/**
 * @brief 返回其他维护任务活动状态。
 */
bool linkg_diagnostic_is_busy(void)
{
    return g_test_diagnostic_busy;
}

/**
 * @brief 本测试不执行应用退出。
 */
bool linkg_lifecycle_is_exit_requested(void)
{
    return false;
}

/**
 * @brief 本测试不执行配置导入。
 */
bool linkg_config_import_pending(void)
{
    return false;
}

/****************************** 配置接口替身 ******************************/

/**
 * @brief 模拟获取配置写事务。
 */
int linkg_config_transaction_begin(void)
{
    if (g_test_transaction_error != 0)
    {
        return g_test_transaction_error;
    }

    if (g_test_transaction_locked)
    {
        return -EBUSY;
    }

    g_test_transaction_locked = 1;

    return 0;
}

/**
 * @brief 释放模拟配置写事务。
 */
void linkg_config_transaction_end(void)
{
    g_test_transaction_locked = 0;
}

/**
 * @brief 获取模拟全局配置快照。
 */
int linkg_config_create_snapshot(linkg_config_t *out)
{
    if (out == NULL)
    {
        return -EINVAL;
    }

    if (g_test_snapshot_error != 0)
    {
        return g_test_snapshot_error;
    }

    *out = g_test_config;

    return 0;
}

/**
 * @brief 保存模拟用户配置文件。
 */
int linkg_config_save(const linkg_config_t *config)
{
    if (config == NULL)
    {
        return -EINVAL;
    }

    g_test_save_count++;

    if (g_test_save_error != 0)
    {
        return g_test_save_error;
    }

    g_test_saved_config = *config;

    return 0;
}

/**
 * @brief 替换模拟全局运行配置。
 */
int linkg_config_replace(const linkg_config_t *config)
{
    if (config == NULL)
    {
        return -EINVAL;
    }

    g_test_replace_count++;

    if (g_test_replace_error != 0)
    {
        return g_test_replace_error;
    }

    g_test_config = *config;

    return 0;
}

/**
 * @brief 更新模拟Network目标配置。
 */
int linkg_network_set_cellular_config(const linkg_cellular_config_t *config)
{
    if (config == NULL)
    {
        return -EINVAL;
    }

    g_test_network_config_set_count++;

    if (g_test_network_config_error != 0)
    {
        return g_test_network_config_error;
    }

    g_test_network_config = *config;

    return 0;
}

/**
 * @brief 模拟Cellular异步重启请求。
 */
int linkg_network_restart_cellular(void)
{
    g_test_restart_count++;

    return g_test_restart_error;
}

/**
 * @brief 提供配置JSON错误转换替身。
 */
int config_json_parse_error(int error)
{
    return error;
}

/**
 * @brief 提供配置JSON写入错误转换替身。
 */
int config_json_write_error(int error)
{
    return error;
}

/****************************** AT权限替身 ******************************/

/**
 * @brief 记录工厂权限检查，普通APN命令不应触发此接口。
 */
bool _linkg_at_auth_allowed(const linkg_at_request_context_t *context)
{
    (void)context;

    g_test_auth_check_count++;

    return false;
}

/**
 * @brief 提供工厂授权接口替身。
 */
int _linkg_at_auth_grant(const linkg_at_request_context_t *context, const char *arguments)
{
    (void)context;
    (void)arguments;

    return -EACCES;
}

/**
 * @brief 提供SSH Handler替身，测试不执行SSH维护功能。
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

/**
 * @brief 提供射频测试Handler替身，避免APN测试依赖射频维护模块。
 */
int _linkg_at_handler_rf_test(const linkg_at_request_context_t *context, linkg_at_form_t form, const char *arguments, char *data, size_t data_size)
{
    (void)context;
    (void)form;
    (void)arguments;
    (void)data;
    (void)data_size;

    return -EINVAL;
}

/****************************** 测试辅助 ******************************/

/**
 * @brief 重置配置、错误注入及调用计数。
 */
static void _test_reset(void)
{
    memset(&g_test_config, 0, sizeof(g_test_config));
    memset(&g_test_saved_config, 0, sizeof(g_test_saved_config));
    memset(&g_test_network_config, 0, sizeof(g_test_network_config));

    linkg_cellular_config_set_default(&g_test_config.links.cellular);
    g_test_config.links.cellular.enabled = true;
    g_test_saved_config = g_test_config;

    g_test_transaction_error        = 0;
    g_test_snapshot_error           = 0;
    g_test_save_error               = 0;
    g_test_replace_error            = 0;
    g_test_network_config_error     = 0;
    g_test_restart_error            = 0;
    g_test_transaction_locked       = 0;
    g_test_save_count               = 0;
    g_test_replace_count            = 0;
    g_test_network_config_set_count = 0;
    g_test_restart_count            = 0;
    g_test_diagnostic_busy          = false;
    g_test_diagnostic_locked        = false;
    g_test_auth_check_count         = 0;
}

/**
 * @brief 通过真实AT分发器发送一条测试命令。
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

/****************************** 指令测试 ******************************/

/**
 * @brief 验证ADD、SET、QUERY和LIST的配置流程及权限边界。
 */
static void test_apn_configuration_flow(void)
{
    char response[512];

    _test_reset();

    TEST_CHECK_EQ(_test_dispatch("AT+APN=ADD,\"telecom\",\"drone.private\"", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "status=ADDED") != NULL);
    TEST_CHECK_EQ(g_test_config.links.cellular.custom_apns[LINKG_CELLULAR_OPERATOR_TELECOM].apn_count, 1U);
    TEST_CHECK(strcmp(g_test_config.links.cellular.custom_apns[LINKG_CELLULAR_OPERATOR_TELECOM].apns[0], "drone.private") == 0);
    TEST_CHECK_EQ(g_test_save_count, 1);
    TEST_CHECK_EQ(g_test_network_config_set_count, 0);
    TEST_CHECK_EQ(g_test_restart_count, 0);

    TEST_CHECK_EQ(_test_dispatch("AT+APN=ADD,\"TELECOM\",\"DRONE.PRIVATE\"", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "status=EXISTS") != NULL);
    TEST_CHECK_EQ(g_test_config.links.cellular.custom_apns[LINKG_CELLULAR_OPERATOR_TELECOM].apn_count, 1U);
    TEST_CHECK_EQ(g_test_save_count, 1);

    TEST_CHECK_EQ(_test_dispatch("AT+APN=LIST,\"telecom\"", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "operator=telecom,count=1,apns=drone.private") != NULL);

    TEST_CHECK_EQ(_test_dispatch("AT+APN=SET,\"unlisted.private\"", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "status=SAVED,restart_required=YES") != NULL);
    TEST_CHECK(strcmp(g_test_config.links.cellular.apn, "unlisted.private") == 0);
    TEST_CHECK(strcmp(g_test_saved_config.links.cellular.apn, "unlisted.private") == 0);
    TEST_CHECK_EQ(g_test_restart_count, 0);

    TEST_CHECK_EQ(_test_dispatch("AT+APN=SET,\"unlisted.private\"", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "status=UNCHANGED,restart_required=YES") != NULL);
    TEST_CHECK_EQ(g_test_save_count, 2);
    TEST_CHECK_EQ(g_test_restart_count, 0);

    TEST_CHECK_EQ(_test_dispatch("AT+APN?", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "apn=unlisted.private") != NULL);

    TEST_CHECK_EQ(_test_dispatch("AT+APN=SET,\"\"", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "apn=AUTO,status=SAVED") != NULL);
    TEST_CHECK_EQ(g_test_config.links.cellular.apn[0], '\0');
    TEST_CHECK_EQ(g_test_restart_count, 0);
    TEST_CHECK_EQ(g_test_network_config_set_count, 0);
    TEST_CHECK_EQ(g_test_auth_check_count, 0);
    TEST_CHECK_EQ(g_test_transaction_locked, 0);
}

/**
 * @brief 验证非法参数、列表容量及事务冲突不会修改配置。
 */
static void test_apn_invalid_and_capacity(void)
{
    linkg_cellular_custom_apn_list_t *list;
    char                              response[512];
    size_t                            index;

    _test_reset();

    TEST_CHECK_EQ(_test_dispatch("AT+APN=ADD,\"unknown\",\"valid.private\"", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "ERROR") != NULL);
    TEST_CHECK_EQ(g_test_save_count, 0);

    TEST_CHECK_EQ(_test_dispatch("AT+APN=ADD,\"telecom\",\"bad_apn\"", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "ERROR") != NULL);
    TEST_CHECK_EQ(g_test_save_count, 0);

    list = &g_test_config.links.cellular.custom_apns[LINKG_CELLULAR_OPERATOR_TELECOM];
    list->apn_count = LINKG_CELLULAR_CUSTOM_APN_COUNT_MAX;
    for (index = 0U; index < LINKG_CELLULAR_CUSTOM_APN_COUNT_MAX; index++)
    {
        snprintf(list->apns[index], sizeof(list->apns[index]), "apn%u.private", (unsigned int)index);
    }
    g_test_saved_config = g_test_config;

    TEST_CHECK_EQ(_test_dispatch("AT+APN=ADD,\"telecom\",\"next.private\"", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "ERROR") != NULL);
    TEST_CHECK_EQ(list->apn_count, LINKG_CELLULAR_CUSTOM_APN_COUNT_MAX);
    TEST_CHECK_EQ(g_test_save_count, 0);

    _test_reset();
    g_test_transaction_error = -EBUSY;
    TEST_CHECK_EQ(_test_dispatch("AT+APN=SET,\"drone.private\"", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "ERROR") != NULL);
    TEST_CHECK_EQ(g_test_save_count, 0);
    TEST_CHECK_EQ(g_test_transaction_locked, 0);
}

/**
 * @brief 验证运行配置替换失败时恢复原持久配置。
 */
static void test_apn_replace_rollback(void)
{
    char response[512];

    _test_reset();
    g_test_replace_error = -EIO;

    TEST_CHECK_EQ(_test_dispatch("AT+APN=ADD,\"telecom\",\"drone.private\"", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "ERROR") != NULL);
    TEST_CHECK_EQ(g_test_save_count, 2);
    TEST_CHECK_EQ(g_test_saved_config.links.cellular.custom_apns[LINKG_CELLULAR_OPERATOR_TELECOM].apn_count, 0U);
    TEST_CHECK_EQ(g_test_config.links.cellular.custom_apns[LINKG_CELLULAR_OPERATOR_TELECOM].apn_count, 0U);
    TEST_CHECK_EQ(g_test_transaction_locked, 0);
}

/**
 * @brief 验证Cellular重启只提交异步请求且不要求工厂授权。
 */
static void test_cellular_restart(void)
{
    char response[512];

    _test_reset();
    strcpy(g_test_config.links.cellular.apn, "drone.private");
    g_test_saved_config = g_test_config;

    TEST_CHECK_EQ(_test_dispatch("AT+CELLULAR=RESTART", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "restart=accepted") != NULL);
    TEST_CHECK_EQ(g_test_network_config_set_count, 1);
    TEST_CHECK(strcmp(g_test_network_config.apn, "drone.private") == 0);
    TEST_CHECK_EQ(g_test_restart_count, 1);
    TEST_CHECK_EQ(g_test_auth_check_count, 0);
    TEST_CHECK_EQ(g_test_transaction_locked, 0);

    _test_reset();
    g_test_diagnostic_busy = true;

    TEST_CHECK_EQ(_test_dispatch("AT+CELLULAR=RESTART", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "ERROR") != NULL);
    TEST_CHECK_EQ(g_test_network_config_set_count, 0);
    TEST_CHECK_EQ(g_test_restart_count, 0);
    TEST_CHECK(!g_test_diagnostic_locked);

    _test_reset();
    g_test_config.links.cellular.enabled = false;

    TEST_CHECK_EQ(_test_dispatch("AT+CELLULAR=RESTART", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "ERROR") != NULL);
    TEST_CHECK_EQ(g_test_network_config_set_count, 0);
    TEST_CHECK_EQ(g_test_restart_count, 0);

    _test_reset();
    g_test_network_config_error = -EBUSY;

    TEST_CHECK_EQ(_test_dispatch("AT+CELLULAR=RESTART", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "ERROR") != NULL);
    TEST_CHECK_EQ(g_test_network_config_set_count, 1);
    TEST_CHECK_EQ(g_test_restart_count, 0);

    _test_reset();
    g_test_restart_error = -EBUSY;

    TEST_CHECK_EQ(_test_dispatch("AT+CELLULAR=RESTART", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "ERROR") != NULL);
    TEST_CHECK_EQ(g_test_network_config_set_count, 1);
    TEST_CHECK_EQ(g_test_restart_count, 1);
}

/**
 * @brief 验证命令测试形式输出支持的语法。
 */
static void test_command_test_forms(void)
{
    char response[512];

    _test_reset();

    TEST_CHECK_EQ(_test_dispatch("AT+APN=?", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "ADD") != NULL);
    TEST_CHECK(strstr(response, "LIST") != NULL);

    TEST_CHECK_EQ(_test_dispatch("AT+CELLULAR=?", response, sizeof(response)), 0);
    TEST_CHECK(strstr(response, "RESTART") != NULL);
}

/****************************** 测试入口 ******************************/

/**
 * @brief 执行AT APN及Cellular重启指令测试。
 */
int main(void)
{
    TEST_RUN(test_apn_configuration_flow);
    TEST_RUN(test_apn_invalid_and_capacity);
    TEST_RUN(test_apn_replace_rollback);
    TEST_RUN(test_cellular_restart);
    TEST_RUN(test_command_test_forms);

    return linkg_test_finish("at_apn");
}
