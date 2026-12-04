/**
 * @file test_web_wifi_role.c
 * @brief Web Wi-Fi运行角色与待重启配置隔离测试
 * @author Dawn
 * @version 1.0.0
 * @date 2026-12-04
 */

#include "test_assert.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "linkg_config.h"
#include "linkg_network.h"
#include "linkg_network_scan.h"
#include "linkg_time.h"
#include "linkg_wifi.h"

#include "web_internal.h"

/****************************** 全局上下文 ******************************/

static linkg_config_t      g_saved;         // 模拟已保存的配置
static linkg_device_role_t g_running_role;  // 模拟Network运行角色
static linkg_wifi_config_t g_applied_wifi;  // 记录提交给Network的无线配置
static unsigned int        g_wifi_restarts; // Wi-Fi局部重启请求次数
static unsigned int        g_scan_starts;   // 热点扫描提交次数

/****************************** 模拟接口 ******************************/

/**
 * @brief 返回已保存配置快照。
 */
int linkg_config_create_snapshot(linkg_config_t *out)
{
    *out = g_saved;
    return 0;
}

/**
 * @brief 模拟配置落盘成功。
 */
int linkg_config_save(const linkg_config_t *config)
{
    (void)config;
    return 0;
}

/**
 * @brief 模拟全局配置替换。
 */
int linkg_config_replace(const linkg_config_t *config)
{
    g_saved = *config;
    return 0;
}

/**
 * @brief 返回本轮服务运行角色。
 */
int linkg_network_get_running_role(linkg_device_role_t *out)
{
    *out = g_running_role;
    return 0;
}

/**
 * @brief 记录提交到Network的无线配置。
 */
int linkg_network_set_wifi_config(const linkg_wifi_config_t *config)
{
    g_applied_wifi = *config;
    return 0;
}

/**
 * @brief 模拟窄带速率更新。
 */
int linkg_network_set_wifi_narrow_config(linkg_wifi_narrow_mode_t mode, uint16_t rate)
{
    g_applied_wifi.wideband.narrow_params.mode = mode;
    g_applied_wifi.wideband.narrow_params.manual_rate = rate;
    return 0;
}

/**
 * @brief 记录Wi-Fi局部重启请求。
 */
int linkg_network_restart_wifi(void)
{
    g_wifi_restarts++;
    return 0;
}

/**
 * @brief 模拟暂时不可用的无线状态快照。
 */
int linkg_wifi_get_status(linkg_wifi_status_snapshot_t *snapshot)
{
    (void)snapshot;
    return -ENODEV;
}

/**
 * @brief 返回固定测试时间。
 */
uint64_t linkg_time_elapsed_ms(void)
{
    return 1000U;
}

/**
 * @brief 返回当前Web实例标识。
 */
const char *_linkg_web_network_basic_instance(void)
{
    return "test-instance";
}

/**
 * @brief 记录热点扫描提交请求。
 */
int linkg_network_scan_start_mode(bool hotspot_only, uint32_t *job_id)
{
    if (!hotspot_only)
    {
        return -EINVAL;
    }

    g_scan_starts++;
    *job_id = 1U;
    return 0;
}

/**
 * @brief 模拟扫描状态查询。
 */
int linkg_network_scan_get(linkg_network_scan_status_t *status)
{
    (void)status;
    return -ENODEV;
}

/**
 * @brief 模拟扫描取消。
 */
int linkg_network_scan_cancel(uint32_t job_id)
{
    (void)job_id;
    return 0;
}

/****************************** 测试辅助 ******************************/

/**
 * @brief 初始化保存角色与运行角色不一致的场景。
 */
static void _test_prepare(linkg_device_role_t running_role, linkg_device_role_t saved_role)
{
    memset(&g_saved, 0, sizeof(g_saved));
    linkg_wifi_config_set_default(&g_saved.links.wifi);
    g_saved.links.wifi.enabled = true;
    g_saved.paths.wifi.enabled = true;
    g_saved.device.role        = saved_role;
    strcpy(g_saved.links.wifi.ap.ssid, "saved-ap");
    strcpy(g_saved.links.wifi.sta.ssid, "saved-sta");

    g_running_role  = running_role;
    g_applied_wifi  = g_saved.links.wifi;
    g_wifi_restarts = 0U;
    g_scan_starts   = 0U;
}

/**
 * @brief 检查Web响应是否包含预期字符串。
 */
static bool _test_response_string(const char *response, const char *key, const char *expected, bool in_data)
{
    cJSON *root;
    cJSON *node;
    bool   matched;

    root = cJSON_Parse(response);
    node = in_data ? cJSON_GetObjectItemCaseSensitive(root, "data") : root;
    node = cJSON_GetObjectItemCaseSensitive(node, key);
    matched = cJSON_IsString(node) && strcmp(node->valuestring, expected) == 0;
    cJSON_Delete(root);
    return matched;
}

/****************************** 测试用例 ******************************/

/**
 * @brief 验证双向角色变更待重启时，配置与状态接口仍返回运行角色。
 */
static void test_running_role_queries(void)
{
    char *response = NULL;

    _test_prepare(LINKG_DEVICE_ROLE_AP, LINKG_DEVICE_ROLE_STA);
    TEST_CHECK_EQ(_linkg_web_handler_wifi_config_get(NULL, &response), 0);
    TEST_CHECK(_test_response_string(response, "role", "ap", true));
    free(response);

    TEST_CHECK_EQ(_linkg_web_handler_wifi_status_get(NULL, &response), 0);
    TEST_CHECK(_test_response_string(response, "role", "ap", true));
    free(response);

    _test_prepare(LINKG_DEVICE_ROLE_STA, LINKG_DEVICE_ROLE_AP);
    TEST_CHECK_EQ(_linkg_web_handler_wifi_config_get(NULL, &response), 0);
    TEST_CHECK(_test_response_string(response, "role", "sta", true));
    free(response);

    TEST_CHECK_EQ(_linkg_web_handler_wifi_status_get(NULL, &response), 0);
    TEST_CHECK(_test_response_string(response, "role", "sta", true));
    free(response);
}

/**
 * @brief 验证当前角色配置可以独立更新且保留另一角色配置。
 */
static void test_running_role_updates(void)
{
    linkg_wifi_config_t wifi;
    cJSON              *param;
    char               *response = NULL;

    _test_prepare(LINKG_DEVICE_ROLE_AP, LINKG_DEVICE_ROLE_STA);
    wifi = g_saved.links.wifi;
    strcpy(wifi.ap.ssid, "new-ap");

    param = cJSON_CreateObject();
    TEST_CHECK(param != NULL);
    TEST_CHECK(cJSON_AddBoolToObject(param, "path_enabled", true) != NULL);
    TEST_CHECK_EQ(linkg_wifi_config_to_json(param, "wifi", &wifi), 0);
    cJSON_DeleteItemFromObjectCaseSensitive(cJSON_GetObjectItemCaseSensitive(param, "wifi"), "sta");
    TEST_CHECK_EQ(_linkg_web_handler_wifi_config_set(param, &response), 0);
    TEST_CHECK(_test_response_string(response, "code", "ok", false));
    free(response);
    cJSON_Delete(param);

    TEST_CHECK_EQ(g_saved.device.role, LINKG_DEVICE_ROLE_STA);
    TEST_CHECK(strcmp(g_saved.links.wifi.sta.ssid, "saved-sta") == 0);
    TEST_CHECK(strcmp(g_applied_wifi.ap.ssid, "new-ap") == 0);
    TEST_CHECK_EQ(g_wifi_restarts, 1U);

    _test_prepare(LINKG_DEVICE_ROLE_STA, LINKG_DEVICE_ROLE_AP);
    wifi = g_saved.links.wifi;
    strcpy(wifi.sta.ssid, "new-sta");

    param = cJSON_CreateObject();
    TEST_CHECK(param != NULL);
    TEST_CHECK(cJSON_AddBoolToObject(param, "path_enabled", true) != NULL);
    TEST_CHECK_EQ(linkg_wifi_config_to_json(param, "wifi", &wifi), 0);
    cJSON_DeleteItemFromObjectCaseSensitive(cJSON_GetObjectItemCaseSensitive(param, "wifi"), "ap");
    TEST_CHECK_EQ(_linkg_web_handler_wifi_config_set(param, &response), 0);
    TEST_CHECK(_test_response_string(response, "code", "ok", false));
    free(response);
    cJSON_Delete(param);

    TEST_CHECK_EQ(g_saved.device.role, LINKG_DEVICE_ROLE_AP);
    TEST_CHECK(strcmp(g_saved.links.wifi.ap.ssid, "saved-ap") == 0);
    TEST_CHECK(strcmp(g_applied_wifi.sta.ssid, "new-sta") == 0);
    TEST_CHECK_EQ(g_wifi_restarts, 1U);
}

/**
 * @brief 验证热点扫描权限仅由运行角色决定。
 */
static void test_running_role_scan(void)
{
    cJSON *param;
    char  *response = NULL;

    param = cJSON_Parse("{\"instance\":\"test-instance\",\"confirm\":true,\"hotspot_only\":true}");
    TEST_CHECK(param != NULL);

    _test_prepare(LINKG_DEVICE_ROLE_AP, LINKG_DEVICE_ROLE_STA);
    TEST_CHECK_EQ(_linkg_web_handler_wifi_scan_start(param, &response), 0);
    TEST_CHECK(_test_response_string(response, "code", "error", false));
    TEST_CHECK_EQ(g_scan_starts, 0U);
    free(response);

    _test_prepare(LINKG_DEVICE_ROLE_STA, LINKG_DEVICE_ROLE_AP);
    TEST_CHECK_EQ(_linkg_web_handler_wifi_scan_start(param, &response), 0);
    TEST_CHECK(_test_response_string(response, "code", "ok", false));
    TEST_CHECK_EQ(g_scan_starts, 1U);
    free(response);
    cJSON_Delete(param);
}

/**
 * @brief 执行Web Wi-Fi运行角色回归测试。
 */
int main(void)
{
    TEST_RUN(test_running_role_queries);
    TEST_RUN(test_running_role_updates);
    TEST_RUN(test_running_role_scan);
    return linkg_test_finish("web_wifi_role");
}
