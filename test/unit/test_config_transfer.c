/**
 * @file test_config_transfer.c
 * @brief 配置文件往返、导入故障和应答后重载测试
 * @author Dawn
 * @version 1.0.0
 * @date 2026-11-13
 */

#include "test_assert.h"

#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "config_internal.h"
#include "linkg_config.h"
#include "linkg_device_info.h"
#include "linkg_file.h"
#include "linkg_json.h"
#include "linkg_lifecycle.h"
#include "linkg_node.h"
#include "linkg_wifi_ops.h"
#include "web_internal.h"
#include "uart_internal.h"
#include <pthread.h>

/****************************** 测试状态 ******************************/

static char g_test_file[256];        // 用户配置文件IO重定向到临时目录
static char g_test_factory[256];     // 独立出厂配置文件
static int  g_test_read_fail;        // 单次用户文件读取错误
static unsigned int g_test_factory_reads; // 出厂文件读取次数
static int  g_test_write_fail = 0;   // 单次写失败：1写前，2原子替换后
static char g_test_instance[64] = "transfer-test-instance"; // 测试服务代次
static int  g_test_restart_failures;
static uint64_t g_test_now = 1U;
static int  g_test_restarts = 0;     // 替身生命周期接收到的重载次数
static linkg_node_info_t g_test_local; // Web策略接口使用的实际运行角色
static const char *g_test_serial = "LinkG-2026000530"; // 模拟设备SN
static linkg_device_field_state_t g_test_serial_state = LINKG_DEVICE_FIELD_VALID; // 模拟SN读取状态

/**
 * @brief 提供可控的设备SN及读取状态，避免依赖真实Private分区。
 */
int linkg_device_info_get(linkg_device_info_t *out)
{
    memset(out, 0, sizeof(*out));
    out->serial_state = g_test_serial_state;
    (void)snprintf(out->serial_number, sizeof(out->serial_number), "%s", g_test_serial);

    return 0;
}

const linkg_node_info_t *linkg_node_get_local(void)
{
    return &g_test_local;
}

int __real_linkg_file_write_all_atomic(const char *path, const void *data, size_t length, mode_t mode);
int __real_linkg_file_read_all(const char *path, size_t max_length, char **data, size_t *length);

/**
 * @brief 保持真实原子写实现，仅重定向目标路径并注入持久化错误。
 */
int __wrap_linkg_file_write_all_atomic(const char *path, const void *data, size_t length, mode_t mode)
{
    int fail = g_test_write_fail;
    int ret;

    (void)path;
    g_test_write_fail = 0;
    if (fail == 1)
    {
        return -EIO;
    }

    ret = __real_linkg_file_write_all_atomic(g_test_file, data, length, mode);
    return fail == 2 && ret == 0 ? -EIO : ret;
}

/**
 * @brief 配置加载读取真实测试文件，不访问主机/app。
 */
int __wrap_linkg_file_read_all(const char *path, size_t max_length, char **data, size_t *length)
{
    if (strcmp(path, LINKG_CONFIG_FACTORY_PATH) == 0)
    {
        g_test_factory_reads++;
        return __real_linkg_file_read_all(g_test_factory, max_length, data, length);
    }

    if (g_test_read_fail != 0)
    {
        int ret = g_test_read_fail;

        g_test_read_fail = 0;
        *data = NULL;
        *length = 0U;
        return ret;
    }

    return __real_linkg_file_read_all(g_test_file, max_length, data, length);
}

/**
 * @brief 提供固定服务实例，验证过期页面保护。
 */
const char *_linkg_web_network_basic_instance(void)
{
    return g_test_instance;
}

/**
 * @brief 记录重载请求，不停止测试进程。
 */
int linkg_lifecycle_request_exit(linkg_exit_action_t action)
{
    if (action != LINKG_EXIT_ACTION_RESTART_SERVICES)
    {
        return -EINVAL;
    }
    g_test_restarts++;
    if (g_test_restart_failures > 0)
    {
        g_test_restart_failures--;
        return -EIO;
    }
    return 0;
}

/****************************** 确定性异步调度替身 ******************************/

linkg_uart_manager_context_t g_uart_manager;
static void *(*g_delayed_function)(void *);
static void *g_delayed_argument;
static bool  g_delay_create;
static bool  g_fail_create;

int __real_pthread_create(pthread_t *thread, const pthread_attr_t *attributes, void *(*function)(void *), void *argument);

/**
 * @brief 延迟UART后台执行，精确复现已接受但尚未取得事务锁的窗口。
 */
int __wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attributes, void *(*function)(void *), void *argument)
{
    if (g_fail_create)
    {
        return EAGAIN;
    }
    if (g_delay_create)
    {
        g_delayed_function = function;
        g_delayed_argument = argument;
        return 0;
    }
    return __real_pthread_create(thread, attributes, function, argument);
}

/**
 * @brief 为重载重试提供可控单调时间，不引入秒级测试等待。
 */
uint64_t __wrap_linkg_time_elapsed_ms(void)
{
    return g_test_now;
}

/**
 * @brief 提供UART时间及硬件生命周期替身，仍运行真实配置应用代码。
 */
uint64_t uart_now_ms(void)
{
    return g_test_now;
}

int uart_manager_init(void)
{
    g_uart_manager.state = LINKG_UART_LIFE_STOPPED;
    return 0;
}

int uart_manager_start(bool strict)
{
    (void)strict;
    g_uart_manager.state = LINKG_UART_LIFE_RUNNING;
    return 0;
}

int uart_manager_stop(void)
{
    g_uart_manager.state = LINKG_UART_LIFE_STOPPED;
    return 0;
}

int uart_manager_deinit(void)
{
    g_uart_manager.state = LINKG_UART_LIFE_UNINITIALIZED;
    return 0;
}

/**
 * @brief 创建三路串口各十六条转发规则的完整配置。
 */
static void fixture(linkg_config_t *config)
{
    uint32_t i;
    uint32_t j;

    config_set_default(config);
    config->network.node_id = 20;
    (void)inet_pton(AF_INET, "172.28.0.0", &config->network.virtual_network);
    (void)inet_pton(AF_INET, "192.168.1.100", &config->network.ethernet_ip);
    config->links.wifi.enabled = true;
    config->links.cellular.enabled = true;
    config->uart.count = 3;
    for (i = 0; i < 3; i++)
    {
        linkg_uart_item_config_t *uart = &config->uart.items[i];
        uart->uart_num = i;
        uart->port_config.type = LINKG_UART_PORT_TYPE_NORMAL;
        uart->port_config.baudrate = 115200;
        uart->port_config.data_bits = 8;
        uart->port_config.stop_bits = 1;
        uart->port_config.parity = 'n';
        uart->route_count = 16;
        for (j = 0; j < 16; j++)
        {
            linkg_uart_route_config_t *route = &uart->routes[j];
            route->proto = LINKG_UART_ROUTE_PROTO_UDP;
            route->endpoint = LINKG_UART_ROUTE_ENDPOINT_REMOTE;
            route->dir = LINKG_UART_ROUTE_DIR_BOTH;
            route->port = 40000 + i * 100 + j;
            (void)inet_pton(AF_INET, "172.28.1.1", &route->ip);
        }
    }
    config->uart.items[0].port_config.type = LINKG_UART_PORT_TYPE_SBUS;
    config->uart.items[0].port_config.baudrate = 100000;
    config->uart.items[0].port_config.stop_bits = 2;
    config->uart.items[0].port_config.parity = 'e';
}

/**
 * @brief 验证用户读取异常不覆盖原文件，缺失及内容损坏仍可恢复出厂。
 */
static void test_load_recovery(void)
{
    const int errors[] = {-EIO, -EACCES, -EINVAL, -EFBIG, -EOVERFLOW, -ENOMEM};
    const char *invalid[] = {"", "{", "{}", "[]"};
    linkg_config_t user;
    linkg_config_t factory;
    linkg_config_t current;
    cJSON         *root;
    char          *text;
    char          *original;
    char          *actual;
    size_t         original_length;
    size_t         actual_length;
    size_t         index;
    unsigned int   reads;

    fixture(&user);
    factory = user;
    factory.network.node_id = 21U;
    TEST_CHECK_EQ(linkg_config_replace(&user), CONFIG_OK);
    TEST_CHECK_EQ(linkg_config_save(&user), CONFIG_OK);
    TEST_CHECK_EQ(linkg_config_to_json(&factory, &root), CONFIG_OK);
    TEST_CHECK_EQ(linkg_json_print_formatted(root, &text), 0);
    cJSON_Delete(root);
    TEST_CHECK_EQ(__real_linkg_file_write_all_atomic(g_test_factory, text, strlen(text), 0600), 0);
    linkg_json_string_free(text);

    TEST_CHECK_EQ(__real_linkg_file_read_all(g_test_file, 64U * 1024U, &original, &original_length), 0);
    reads = g_test_factory_reads;
    for (index = 0U; index < sizeof(errors) / sizeof(errors[0]); index++)
    {
        g_test_read_fail = errors[index];
        TEST_CHECK(linkg_config_load() != CONFIG_OK);
        TEST_CHECK_EQ(g_test_factory_reads, reads);
        TEST_CHECK_EQ(linkg_config_create_snapshot(&current), CONFIG_OK);
        TEST_CHECK_EQ(current.network.node_id, user.network.node_id);
        TEST_CHECK_EQ(__real_linkg_file_read_all(g_test_file, 64U * 1024U, &actual, &actual_length), 0);
        TEST_CHECK_EQ(actual_length, original_length);
        TEST_CHECK(memcmp(actual, original, original_length) == 0);
        free(actual);
    }
    free(original);

    TEST_CHECK_EQ(linkg_config_load(), CONFIG_OK);
    TEST_CHECK_EQ(g_test_factory_reads, reads);
    TEST_CHECK_EQ(unlink(g_test_file), 0);
    TEST_CHECK_EQ(linkg_config_load(), CONFIG_OK);
    reads++;
    TEST_CHECK_EQ(g_test_factory_reads, reads);
    TEST_CHECK_EQ(linkg_config_create_snapshot(&current), CONFIG_OK);
    TEST_CHECK_EQ(current.network.node_id, factory.network.node_id);
    TEST_CHECK(strcmp(current.links.wifi.ap.ssid, "LinkG-2026000530") == 0);
    TEST_CHECK(strcmp(current.links.wifi.sta.ssid, "LinkG-2026000530") == 0);
    TEST_CHECK_EQ(linkg_config_load(), CONFIG_OK);
    TEST_CHECK_EQ(linkg_config_create_snapshot(&current), CONFIG_OK);
    TEST_CHECK(strcmp(current.links.wifi.ap.ssid, "LinkG-2026000530") == 0);

    for (index = 0U; index < sizeof(invalid) / sizeof(invalid[0]); index++)
    {
        TEST_CHECK_EQ(__real_linkg_file_write_all_atomic(g_test_file, invalid[index], strlen(invalid[index]), 0600), 0);
        TEST_CHECK_EQ(linkg_config_load(), CONFIG_OK);
        reads++;
        TEST_CHECK_EQ(g_test_factory_reads, reads);
        TEST_CHECK_EQ(linkg_config_create_snapshot(&current), CONFIG_OK);
        TEST_CHECK_EQ(current.network.node_id, factory.network.node_id);
    }

    TEST_CHECK_EQ(linkg_config_save(&user), CONFIG_OK);
    TEST_CHECK_EQ(linkg_config_load(), CONFIG_OK);
    TEST_CHECK_EQ(linkg_config_create_snapshot(&current), CONFIG_OK);
    TEST_CHECK_EQ(current.network.node_id, user.network.node_id);
    linkg_config_deinit();
}

/**
 * @brief 验证历史信道兼容只修改信道，不恢复其他用户配置。
 */
static void test_load_wifi_channel_compatibility(void)
{
    const uint16_t channels[] = {36U, 165U, 153U};
    linkg_config_t config;
    linkg_config_t current;
    cJSON         *root;
    cJSON         *ap;
    cJSON         *item;
    cJSON         *actual;
    char          *text;
    char          *stored;
    size_t         length;
    size_t         index;
    uint16_t       expected;
    unsigned int   reads;

    reads = g_test_factory_reads;

    for (index = 0U; index < sizeof(channels) / sizeof(channels[0]); index++)
    {
        fixture(&config);
        config.device.role = index == 0U ? LINKG_DEVICE_ROLE_STA : LINKG_DEVICE_ROLE_AP;
        config.network.node_id = 37U;
        memcpy(config.links.wifi.ap.ssid, "Custom-AP", sizeof("Custom-AP"));
        memcpy(config.links.wifi.sta.ssid, "Custom-STA", sizeof("Custom-STA"));
        config.switch_policy.realtime_protection.enabled = true;

        if (channels[index] == 165U)
        {
            config.links.wifi.wideband.work_mode = LINKG_WIFI_WORK_MODE_WIDE;
            config.links.wifi.wideband.wide_params.ap_bandwidth = LINKG_WIFI_WIDE_BANDWIDTH_40_MHZ;
        }

        TEST_CHECK_EQ(linkg_config_to_json(&config, &root), CONFIG_OK);
        TEST_CHECK(cJSON_AddStringToObject(root, "future_field", "keep") != NULL);
        ap = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(root, "links"), "wifi"), "ap");
        item = cJSON_GetObjectItemCaseSensitive(ap, "channel");
        TEST_CHECK(cJSON_IsNumber(item));
        cJSON_SetNumberValue(item, channels[index]);

        expected = channels[index];
        if (!linkg_wifi_channel_valid(config.links.wifi.wideband.work_mode, expected) ||
            (config.links.wifi.wideband.work_mode == LINKG_WIFI_WORK_MODE_WIDE &&
             !linkg_wifi_wide_channel_bandwidth_valid(expected, config.links.wifi.wideband.wide_params.ap_bandwidth)))
        {
            expected = 149U;
            // 普通配置解析仍然拒绝不兼容信道，只有启动加载允许修正。
            TEST_CHECK_EQ(linkg_config_parse_json(root, &current), CONFIG_ERR_VALIDATE);
        }

        TEST_CHECK_EQ(linkg_json_print_formatted(root, &text), 0);
        TEST_CHECK_EQ(__real_linkg_file_write_all_atomic(g_test_file, text, strlen(text), 0600), 0);

        if (expected != channels[index])
        {
            // 原子写失败不能被误判为无效配置并恢复出厂。
            g_test_write_fail = 1;
            TEST_CHECK_EQ(linkg_config_load(), CONFIG_ERR_FILE);
            TEST_CHECK_EQ(g_test_factory_reads, reads);
            TEST_CHECK_EQ(__real_linkg_file_read_all(g_test_file, 64U * 1024U, &stored, &length), 0);
            TEST_CHECK_EQ(length, strlen(text));
            TEST_CHECK(memcmp(stored, text, length) == 0);
            free(stored);
        }

        linkg_json_string_free(text);
        TEST_CHECK_EQ(linkg_config_load(), CONFIG_OK);
        TEST_CHECK_EQ(g_test_factory_reads, reads);
        TEST_CHECK_EQ(linkg_config_create_snapshot(&current), CONFIG_OK);
        TEST_CHECK_EQ(current.device.role, config.device.role);
        TEST_CHECK_EQ(current.network.node_id, 37U);
        TEST_CHECK_EQ(current.links.wifi.ap.channel, expected);
        TEST_CHECK(strcmp(current.links.wifi.ap.ssid, "Custom-AP") == 0);
        TEST_CHECK(strcmp(current.links.wifi.sta.ssid, "Custom-STA") == 0);
        TEST_CHECK(linkg_uart_config_equal(&config.uart, &current.uart));
        TEST_CHECK(current.switch_policy.realtime_protection.enabled);

        cJSON_SetNumberValue(item, expected);
        TEST_CHECK_EQ(__real_linkg_file_read_all(g_test_file, 64U * 1024U, &stored, &length), 0);
        TEST_CHECK_EQ(linkg_json_parse(stored, &actual), LINKG_JSON_OK);
        TEST_CHECK(cJSON_Compare(root, actual, true));
        cJSON_Delete(actual);
        cJSON_Delete(root);
        free(stored);

        TEST_CHECK_EQ(linkg_config_load(), CONFIG_OK);
        TEST_CHECK_EQ(g_test_factory_reads, reads);
        linkg_config_deinit();
    }
}

/**
 * @brief 验证无效SN回退到默认名称，合法SN仅在恢复出厂时生效。
 */
static void test_factory_ssid(void)
{
    const char *invalid[] = {"", "LinkG 123", "LinkG/123", "LinkG\\123",
                             "LinkG\"123", "LinkG\n123", "LinkG-序列号",
                             "123456789012345678901234567890123"};
    const char *valid[] = {"LinkG", "linkg", "Other-2026000530", "2026000530",
                           "LinkG-202600053", "LinkG-20260005301", "LinkG-2026ABCDEF",
                           "LinkG-0000000530", "LG261209A001", "A",
                           "12345678901234567890123456789012"};
    linkg_config_t current;
    size_t         index;

    g_test_serial_state = LINKG_DEVICE_FIELD_MISSING;
    TEST_CHECK_EQ(unlink(g_test_file), 0);
    TEST_CHECK_EQ(linkg_config_load(), CONFIG_OK);
    TEST_CHECK_EQ(linkg_config_create_snapshot(&current), CONFIG_OK);
    TEST_CHECK(strcmp(current.links.wifi.ap.ssid, "LinkG") == 0);
    TEST_CHECK(strcmp(current.links.wifi.sta.ssid, "LinkG") == 0);

    g_test_serial_state = LINKG_DEVICE_FIELD_ERROR;
    TEST_CHECK_EQ(unlink(g_test_file), 0);
    TEST_CHECK_EQ(linkg_config_load(), CONFIG_OK);
    TEST_CHECK_EQ(linkg_config_create_snapshot(&current), CONFIG_OK);
    TEST_CHECK(strcmp(current.links.wifi.ap.ssid, "LinkG") == 0);
    TEST_CHECK(strcmp(current.links.wifi.sta.ssid, "LinkG") == 0);

    g_test_serial_state = LINKG_DEVICE_FIELD_VALID;
    for (index = 0U; index < sizeof(invalid) / sizeof(invalid[0]); index++)
    {
        g_test_serial = invalid[index];
        TEST_CHECK_EQ(unlink(g_test_file), 0);
        TEST_CHECK_EQ(linkg_config_load(), CONFIG_OK);
        TEST_CHECK_EQ(linkg_config_create_snapshot(&current), CONFIG_OK);
        TEST_CHECK(strcmp(current.links.wifi.ap.ssid, "LinkG") == 0);
        TEST_CHECK(strcmp(current.links.wifi.sta.ssid, "LinkG") == 0);
    }

    g_test_serial = "LinkG-2027000001";
    TEST_CHECK_EQ(linkg_config_load(), CONFIG_OK);
    TEST_CHECK_EQ(linkg_config_create_snapshot(&current), CONFIG_OK);
    TEST_CHECK(strcmp(current.links.wifi.ap.ssid, "LinkG") == 0);

    TEST_CHECK_EQ(linkg_config_restore_factory(), CONFIG_OK);
    linkg_config_deinit();
    TEST_CHECK_EQ(linkg_config_load(), CONFIG_OK);
    TEST_CHECK_EQ(linkg_config_create_snapshot(&current), CONFIG_OK);
    TEST_CHECK(strcmp(current.links.wifi.ap.ssid, g_test_serial) == 0);
    TEST_CHECK(strcmp(current.links.wifi.sta.ssid, g_test_serial) == 0);

    for (index = 0U; index < sizeof(valid) / sizeof(valid[0]); index++)
    {
        g_test_serial = valid[index];
        TEST_CHECK_EQ(unlink(g_test_file), 0);
        TEST_CHECK_EQ(linkg_config_load(), CONFIG_OK);
        TEST_CHECK_EQ(linkg_config_create_snapshot(&current), CONFIG_OK);
        TEST_CHECK(strcmp(current.links.wifi.ap.ssid, g_test_serial) == 0);
        TEST_CHECK(strcmp(current.links.wifi.sta.ssid, g_test_serial) == 0);
        TEST_CHECK_EQ(linkg_config_restore_factory(), CONFIG_OK);
        linkg_config_deinit();
        TEST_CHECK_EQ(linkg_config_load(), CONFIG_OK);
        TEST_CHECK_EQ(linkg_config_create_snapshot(&current), CONFIG_OK);
        TEST_CHECK(strcmp(current.links.wifi.ap.ssid, g_test_serial) == 0);
        TEST_CHECK(strcmp(current.links.wifi.sta.ssid, g_test_serial) == 0);
    }

    memcpy(current.links.wifi.ap.ssid, "Custom-AP", sizeof("Custom-AP"));
    memcpy(current.links.wifi.sta.ssid, "Custom-STA", sizeof("Custom-STA"));
    TEST_CHECK_EQ(linkg_config_save(&current), CONFIG_OK);
    g_test_serial = "LinkG-2026000530";
    linkg_config_deinit();
    TEST_CHECK_EQ(linkg_config_load(), CONFIG_OK);
    TEST_CHECK_EQ(linkg_config_create_snapshot(&current), CONFIG_OK);
    TEST_CHECK(strcmp(current.links.wifi.ap.ssid, "Custom-AP") == 0);
    TEST_CHECK(strcmp(current.links.wifi.sta.ssid, "Custom-STA") == 0);
    linkg_config_deinit();
}

/**
 * @brief 导出后重新解析，验证全部串口及SBUS参数保留。
 */
static void test_roundtrip(void)
{
    linkg_config_t config;
    linkg_config_t decoded;
    cJSON         *root;
    cJSON         *response;
    char          *text;

    fixture(&config);
    config.switch_policy.realtime_protection.enabled          = true;
    config.switch_policy.realtime_protection.rtt_threshold_ms = 80U;
    TEST_CHECK_EQ(config_validate(&config), 0);
    TEST_CHECK_EQ(linkg_config_replace(&config), 0);
    TEST_CHECK_EQ(_linkg_web_handler_config_export(NULL, &text), 0);
    response = cJSON_Parse(text);
    TEST_CHECK(response != NULL);
    root = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(response, "data"), "config");
    TEST_CHECK(root != NULL);
    TEST_CHECK_EQ(linkg_config_parse_json(root, &decoded), 0);
    TEST_CHECK(linkg_uart_config_equal(&config.uart, &decoded.uart));
    TEST_CHECK_EQ(decoded.network.node_id, 20);
    TEST_CHECK_EQ(decoded.network.ethernet_ip.s_addr, config.network.ethernet_ip.s_addr);
    TEST_CHECK(decoded.switch_policy.realtime_protection.enabled);
    TEST_CHECK_EQ(decoded.switch_policy.realtime_protection.rtt_threshold_ms, 80U);

    // 旧版备份缺少策略域时使用默认值。
    cJSON_DeleteItemFromObjectCaseSensitive(root, "switch_policy");
    TEST_CHECK_EQ(linkg_config_parse_json(root, &decoded), CONFIG_OK);
    TEST_CHECK(!decoded.switch_policy.realtime_protection.enabled);
    TEST_CHECK_EQ(decoded.switch_policy.realtime_protection.rtt_threshold_ms, 50U);
    cJSON_Delete(response);
    linkg_json_string_free(text);
}

/**
 * @brief 验证策略GET/SET的角色限制、参数校验及原子保存回滚。
 */
static void test_switch_policy_web(void)
{
    const char *invalid[] = {"{}", "{\"realtime_protection\":{\"enabled\":true}}",
                             "{\"realtime_protection\":{\"enabled\":1,\"rtt_threshold_ms\":50}}",
                             "{\"realtime_protection\":{\"enabled\":true,\"rtt_threshold_ms\":9}}",
                             "{\"realtime_protection\":{\"enabled\":true,\"rtt_threshold_ms\":201}}",
                             "{\"realtime_protection\":{\"enabled\":true,\"rtt_threshold_ms\":50.5}}"};
    linkg_config_t old;
    linkg_config_t current;
    cJSON         *param;
    cJSON         *root;
    cJSON         *data;
    cJSON         *protection;
    char          *response;
    size_t         index;
    int            fail;

    linkg_config_deinit();
    fixture(&old);
    old.device.role = LINKG_DEVICE_ROLE_STA;
    g_test_local.role = LINKG_DEVICE_ROLE_STA;
    TEST_CHECK_EQ(linkg_config_replace(&old), 0);
    TEST_CHECK_EQ(linkg_config_save(&old), 0);

    TEST_CHECK_EQ(_linkg_web_handler_switch_policy_get(NULL, &response), 0);
    root = cJSON_Parse(response);
    TEST_CHECK(root != NULL);
    data = cJSON_GetObjectItemCaseSensitive(root, "data");
    protection = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(data, "switch_policy"), "realtime_protection");
    TEST_CHECK(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(protection, "enabled")));
    TEST_CHECK_EQ(cJSON_GetObjectItemCaseSensitive(protection, "rtt_threshold_ms")->valueint, 50);
    cJSON_Delete(root);
    linkg_json_string_free(response);

    for (index = 0U; index < sizeof(invalid) / sizeof(invalid[0]); index++)
    {
        param = cJSON_Parse(invalid[index]);
        TEST_CHECK_EQ(_linkg_web_handler_switch_policy_set(param, &response), 0);
        TEST_CHECK(strstr(response, "\"error\"") != NULL);
        linkg_json_string_free(response);
        cJSON_Delete(param);
    }

    param = cJSON_Parse("{\"realtime_protection\":{\"enabled\":true,\"rtt_threshold_ms\":80}}");

    g_test_local.role = LINKG_DEVICE_ROLE_AP;
    TEST_CHECK_EQ(_linkg_web_handler_switch_policy_get(NULL, &response), 0);
    TEST_CHECK(strstr(response, "\"error\"") != NULL);
    linkg_json_string_free(response);
    TEST_CHECK_EQ(_linkg_web_handler_switch_policy_set(param, &response), 0);
    TEST_CHECK(strstr(response, "\"error\"") != NULL);
    linkg_json_string_free(response);
    g_test_local.role = LINKG_DEVICE_ROLE_STA;

    for (fail = 1; fail <= 2; fail++)
    {
        TEST_CHECK_EQ(linkg_config_transaction_begin(), 0);
        g_test_write_fail = fail;
        TEST_CHECK_EQ(_linkg_web_handler_switch_policy_set(param, &response), 0);
        TEST_CHECK(strstr(response, "\"error\"") != NULL);
        linkg_json_string_free(response);
        linkg_config_transaction_end();
        TEST_CHECK_EQ(linkg_config_create_snapshot(&current), 0);
        TEST_CHECK(!current.switch_policy.realtime_protection.enabled);
        TEST_CHECK_EQ(current.switch_policy.realtime_protection.rtt_threshold_ms, 50U);
        TEST_CHECK_EQ(linkg_config_load(), 0);
        TEST_CHECK_EQ(linkg_config_create_snapshot(&current), 0);
        TEST_CHECK(!current.switch_policy.realtime_protection.enabled);
        TEST_CHECK_EQ(current.switch_policy.realtime_protection.rtt_threshold_ms, 50U);
    }

    TEST_CHECK_EQ(linkg_config_transaction_begin(), 0);
    TEST_CHECK_EQ(_linkg_web_handler_switch_policy_set(param, &response), 0);
    TEST_CHECK(strstr(response, "\"code\":\"ok\"") != NULL);
    linkg_json_string_free(response);
    linkg_config_transaction_end();
    cJSON_Delete(param);

    TEST_CHECK_EQ(linkg_config_create_snapshot(&current), 0);
    TEST_CHECK(current.switch_policy.realtime_protection.enabled);
    TEST_CHECK_EQ(current.switch_policy.realtime_protection.rtt_threshold_ms, 80U);
    TEST_CHECK_EQ(current.network.node_id, old.network.node_id);
    TEST_CHECK(linkg_uart_config_equal(&old.uart, &current.uart));
    TEST_CHECK_EQ(linkg_config_load(), 0);
    TEST_CHECK_EQ(linkg_config_create_snapshot(&current), 0);
    TEST_CHECK(current.switch_policy.realtime_protection.enabled);
    TEST_CHECK_EQ(current.switch_policy.realtime_protection.rtt_threshold_ms, 80U);
    TEST_CHECK_EQ(g_test_restarts, 0);

    // 关闭保护仍保留用户阈值，并且不触发任何重载。
    param = cJSON_Parse("{\"realtime_protection\":{\"enabled\":false,\"rtt_threshold_ms\":80}}");
    TEST_CHECK_EQ(linkg_config_transaction_begin(), 0);
    TEST_CHECK_EQ(_linkg_web_handler_switch_policy_set(param, &response), 0);
    TEST_CHECK(strstr(response, "\"code\":\"ok\"") != NULL);
    linkg_json_string_free(response);
    linkg_config_transaction_end();
    cJSON_Delete(param);
    TEST_CHECK_EQ(linkg_config_load(), 0);
    TEST_CHECK_EQ(linkg_config_create_snapshot(&current), 0);
    TEST_CHECK(!current.switch_policy.realtime_protection.enabled);
    TEST_CHECK_EQ(current.switch_policy.realtime_protection.rtt_threshold_ms, 80U);
    TEST_CHECK_EQ(g_test_restarts, 0);

    // 保存角色变为AP但尚未重启时不允许修改策略。
    current.device.role = LINKG_DEVICE_ROLE_AP;
    TEST_CHECK_EQ(linkg_config_replace(&current), 0);
    param = cJSON_Parse("{\"realtime_protection\":{\"enabled\":false,\"rtt_threshold_ms\":50}}");
    TEST_CHECK_EQ(_linkg_web_handler_switch_policy_set(param, &response), 0);
    TEST_CHECK(strstr(response, "\"error\"") != NULL);
    linkg_json_string_free(response);
    cJSON_Delete(param);
    linkg_config_deinit();
}

/**
 * @brief 构造导入请求，保留原始文件文本给后端校验。
 */
static cJSON *request(const char *content)
{
    cJSON *param = cJSON_CreateObject();

    cJSON_AddStringToObject(param, "content", content);
    cJSON_AddStringToObject(param, "instance", "transfer-test-instance");
    cJSON_AddBoolToObject(param, "confirm", true);
    return param;
}

/**
 * @brief 非法文件、重复键、未确认与过期实例均不得保存或重启。
 */
static void test_invalid_import(void)
{
    const char *invalid[] = {"{}", "{", "[]", "{\"device\":{},\"device\":{}}", "{} trailing"};
    cJSON      *param;
    char       *response;
    size_t      i;

    _linkg_web_config_init();
    for (i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++)
    {
        param = request(invalid[i]);
        TEST_CHECK_EQ(_linkg_web_handler_config_import(param, &response), 0);
        TEST_CHECK(strstr(response, "\"error\"") != NULL);
        linkg_json_string_free(response);
        cJSON_Delete(param);
        _linkg_web_config_response_complete(true);
        TEST_CHECK_EQ(g_test_restarts, 0);
        TEST_CHECK(!linkg_config_import_pending());
    }
    param = request("{}");
    cJSON_ReplaceItemInObject(param, "confirm", cJSON_CreateFalse());
    TEST_CHECK_EQ(_linkg_web_handler_config_import(param, &response), 0);
    TEST_CHECK(strstr(response, "\"error\"") != NULL);
    linkg_json_string_free(response);
    cJSON_ReplaceItemInObject(param, "confirm", cJSON_CreateTrue());
    cJSON_ReplaceItemInObject(param, "instance", cJSON_CreateString("stale-instance"));
    TEST_CHECK_EQ(_linkg_web_handler_config_import(param, &response), 0);
    TEST_CHECK(strstr(response, "\"error\"") != NULL);
    linkg_json_string_free(response);
    cJSON_Delete(param);
}

/**
 * @brief 验证原子写失败后的恢复，以及成功后旧配置不可覆盖。
 */
static void test_commit_and_reload(void)
{
    linkg_config_t old;
    linkg_config_t imported;
    linkg_config_t current;
    struct stat    info;
    cJSON         *root;
    cJSON         *param;
    char          *text;
    char          *response;
    int            fail;

    fixture(&old);
    TEST_CHECK_EQ(linkg_config_replace(&old), 0);
    TEST_CHECK_EQ(linkg_config_save(&old), 0);
    imported = old;
    imported.network.node_id = 21;
    imported.switch_policy.realtime_protection.enabled          = true;
    imported.switch_policy.realtime_protection.rtt_threshold_ms = 80U;
    TEST_CHECK_EQ(linkg_config_to_json(&imported, &root), 0);
    TEST_CHECK_EQ(linkg_json_print_formatted(root, &text), 0);
    cJSON_Delete(root);
    param = request(text);
    linkg_json_string_free(text);
    for (fail = 1; fail <= 2; fail++)
    {
        g_test_write_fail = fail;
        TEST_CHECK_EQ(_linkg_web_handler_config_import(param, &response), 0);
        TEST_CHECK(strstr(response, "\"error\"") != NULL);
        linkg_json_string_free(response);
        TEST_CHECK(!linkg_config_import_pending());
        TEST_CHECK_EQ(linkg_config_load(), 0);
        TEST_CHECK_EQ(linkg_config_create_snapshot(&current), 0);
        TEST_CHECK_EQ(current.network.node_id, 20);
    }
    TEST_CHECK_EQ(_linkg_web_handler_config_import(param, &response), 0);
    TEST_CHECK(strstr(response, "\"restarting\"") != NULL);
    linkg_json_string_free(response);
    cJSON_Delete(param);
    TEST_CHECK_EQ(stat(g_test_file, &info), 0);
    TEST_CHECK_EQ(info.st_mode & 0777, 0600);
    TEST_CHECK_EQ(linkg_config_create_snapshot(&current), 0);
    TEST_CHECK_EQ(current.network.node_id, 20);
    TEST_CHECK(linkg_config_import_pending());
    TEST_CHECK(linkg_config_save(&old) != 0);
    TEST_CHECK(linkg_config_restore_factory() != 0);
    TEST_CHECK_EQ(g_test_restarts, 0);
    _linkg_web_config_response_complete(false);
    TEST_CHECK_EQ(g_test_restarts, 1);
    _linkg_web_config_response_complete(true);
    TEST_CHECK_EQ(g_test_restarts, 1);
    linkg_config_deinit();
    TEST_CHECK_EQ(linkg_config_load(), 0);
    TEST_CHECK_EQ(linkg_config_create_snapshot(&current), 0);
    TEST_CHECK_EQ(current.network.node_id, 21);
    TEST_CHECK(current.switch_policy.realtime_protection.enabled);
    TEST_CHECK_EQ(current.switch_policy.realtime_protection.rtt_threshold_ms, 80U);
    TEST_CHECK(linkg_uart_config_equal(&imported.uart, &current.uart));
    TEST_CHECK(!linkg_config_import_pending());
}

/**
 * @brief 导入落盘后重载失败保持文件保护，周期重试成功后才撤销待提交状态。
 */
static void test_reload_retry(void)
{
    linkg_config_t old;
    linkg_config_t imported;
    cJSON *root;
    cJSON *param;
    char *text;
    char *response;
    int attempts;

    linkg_config_deinit();
    _linkg_web_config_init();
    fixture(&old);
    TEST_CHECK_EQ(linkg_config_replace(&old), 0);
    TEST_CHECK_EQ(linkg_config_save(&old), 0);
    imported = old;
    imported.network.node_id = 22;
    TEST_CHECK_EQ(linkg_config_to_json(&imported, &root), 0);
    // 使用旧版五域备份验证原导入和重载流程。
    cJSON_DeleteItemFromObjectCaseSensitive(root, "switch_policy");
    TEST_CHECK_EQ(linkg_json_print_formatted(root, &text), 0);
    cJSON_Delete(root);
    param = request(text);
    linkg_json_string_free(text);
    TEST_CHECK_EQ(_linkg_web_handler_config_import(param, &response), 0);
    linkg_json_string_free(response);
    cJSON_Delete(param);
    attempts = g_test_restarts;
    g_test_restart_failures = 2;
    _linkg_web_config_response_complete(false);
    TEST_CHECK(_linkg_web_config_reload_pending());
    TEST_CHECK(linkg_config_import_pending());
    TEST_CHECK(linkg_config_save(&old) != 0);
    _linkg_web_config_retry_reload();
    TEST_CHECK_EQ(g_test_restarts, attempts + 1);
    g_test_now += 1000U;
    _linkg_web_config_retry_reload();
    TEST_CHECK(_linkg_web_config_reload_pending());
    g_test_now += 1000U;
    _linkg_web_config_retry_reload();
    TEST_CHECK(!_linkg_web_config_reload_pending());
    TEST_CHECK_EQ(g_test_restarts, attempts + 3);
    TEST_CHECK(linkg_config_import_pending());
    TEST_CHECK(linkg_config_save(&old) != 0);
    linkg_config_deinit();
}

/**
 * @brief 真实UART接受任务立即阻止其他事务，创建失败撤销预留，跨线程领取后正常应用。
 */
static void test_uart_transaction_reservation(void)
{
    linkg_config_t config;
    linkg_uart_apply_status_t status;
    pthread_t worker;
    uint32_t job_id;
    uint64_t reservation;

    fixture(&config);
    TEST_CHECK_EQ(linkg_config_replace(&config), 0);
    TEST_CHECK_EQ(linkg_config_save(&config), 0);
    g_uart_manager.state = LINKG_UART_LIFE_RUNNING;
    config.uart.items[1].port_config.baudrate = 57600U;
    g_delay_create = true;
    TEST_CHECK_EQ(linkg_uart_manager_apply(&config.uart, &job_id), 0);
    TEST_CHECK(job_id != 0U && g_delayed_function != NULL);
    TEST_CHECK_EQ(linkg_config_transaction_begin(), -EBUSY);
    TEST_CHECK_EQ(linkg_config_transaction_reserve(&reservation), -EBUSY);
    TEST_CHECK_EQ(linkg_uart_manager_get_apply_status(&status), 0);
    TEST_CHECK_EQ(status.state, LINKG_UART_APPLY_RUNNING);
    g_delay_create = false;
    TEST_CHECK_EQ(__real_pthread_create(&worker, NULL, g_delayed_function, g_delayed_argument), 0);
    TEST_CHECK_EQ(pthread_join(worker, NULL), 0);
    TEST_CHECK_EQ(linkg_uart_manager_get_apply_status(&status), 0);
    TEST_CHECK_EQ(status.state, LINKG_UART_APPLY_APPLIED);
    TEST_CHECK_EQ(linkg_config_transaction_begin(), 0);
    linkg_config_transaction_end();
    config.uart.items[1].port_config.baudrate = 38400U;
    g_fail_create = true;
    TEST_CHECK_EQ(linkg_uart_manager_apply(&config.uart, &job_id), -EAGAIN);
    g_fail_create = false;
    TEST_CHECK_EQ(linkg_config_transaction_begin(), 0);
    linkg_config_transaction_end();
    TEST_CHECK_EQ(linkg_config_transaction_reserve(&reservation), 0);
    TEST_CHECK_EQ(linkg_config_transaction_begin_reserved(reservation + 1U), -ESTALE);
    TEST_CHECK_EQ(linkg_config_transaction_cancel_reserved(reservation + 1U), -ESTALE);
    TEST_CHECK_EQ(linkg_config_transaction_begin(), -EBUSY);
    TEST_CHECK_EQ(linkg_config_transaction_cancel_reserved(reservation), 0);
    TEST_CHECK_EQ(linkg_config_transaction_begin(), 0);
    linkg_config_transaction_end();
    linkg_config_deinit();
}

/**
 * @brief 浏览器集成测试的JSON行桥，读写真实配置模块但不操作硬件。
 */
static int gateway(void)
{
    linkg_config_t config;
    char          *line = NULL;
    size_t         capacity = 0;
    cJSON         *request_root;
    cJSON         *data;
    const cJSON   *param;
    char          *response;
    int            cmd;
    int            ret;

    fixture(&config);
    if (linkg_config_replace(&config) != 0 || linkg_config_save(&config) != 0)
    {
        return 1;
    }
    _linkg_web_config_init();
    while (getline(&line, &capacity, stdin) > 0)
    {
        request_root = NULL;
        response = NULL;
        cmd = 0;
        ret = linkg_json_parse_buffer(line, strlen(line), &request_root);
        if (ret != 0 || linkg_json_get_int(request_root, "cmd", &cmd) != 0)
        {
            ret = _linkg_web_response_error(0, "invalid request", &response);
        }
        else
        {
            param = cJSON_GetObjectItemCaseSensitive(request_root, "param");
            if (cmd == 1031)
            {
                ret = _linkg_web_handler_config_export(param, &response);
            }
            else if (cmd == 1032)
            {
                ret = linkg_config_transaction_begin();
                if (ret == 0)
                {
                    ret = _linkg_web_handler_config_import(param, &response);
                    linkg_config_transaction_end();
                }
            }
            else if (cmd == 1018 || cmd == 1001)
            {
                data = cJSON_CreateObject();
                cJSON_AddStringToObject(data, "instance", g_test_instance);
                cJSON_AddStringToObject(data, "role", "sta");
                cJSON_AddNumberToObject(data, "node_id", 20);
                ret = _linkg_web_response_success(cmd, data, NULL, &response);
            }
            else
            {
                ret = _linkg_web_response_error(cmd, "unsupported command", &response);
            }
        }
        cJSON_Delete(request_root);
        if (ret != 0 || response == NULL)
        {
            linkg_json_string_free(response);
            break;
        }
        puts(response);
        fflush(stdout);
        linkg_json_string_free(response);
        _linkg_web_config_response_complete(true);
        if (linkg_config_import_pending())
        {
            linkg_config_deinit();
            if (linkg_config_load() != 0)
            {
                break;
            }
            snprintf(g_test_instance, sizeof(g_test_instance), "transfer-test-instance-%d", g_test_restarts);
            _linkg_web_config_init();
        }
    }
    free(line);
    return 0;
}

/**
 * @brief 在独立临时目录执行全部配置导入导出用例。
 */
int main(int argc, char **argv)
{
    char directory[] = "/tmp/linkg-config-transfer-XXXXXX";
    int  ret;

    if (mkdtemp(directory) == NULL)
    {
        return 1;
    }
    snprintf(g_test_file, sizeof(g_test_file), "%s/user.json", directory);
    snprintf(g_test_factory, sizeof(g_test_factory), "%s/factory.json", directory);
    if (argc == 2 && strcmp(argv[1], "--gateway") == 0)
    {
        ret = gateway();
        linkg_config_deinit();
        unlink(g_test_file);
        rmdir(directory);
        return ret;
    }
    TEST_RUN(test_load_recovery);
    TEST_RUN(test_load_wifi_channel_compatibility);
    TEST_RUN(test_factory_ssid);
    TEST_RUN(test_roundtrip);
    TEST_RUN(test_switch_policy_web);
    TEST_RUN(test_invalid_import);
    TEST_RUN(test_commit_and_reload);
    TEST_RUN(test_reload_retry);
    TEST_RUN(test_uart_transaction_reservation);
    linkg_config_deinit();
    unlink(g_test_file);
    unlink(g_test_factory);
    rmdir(directory);
    ret = linkg_test_finish("config_transfer");
    return ret;
}
