/**
 * @file test_config.c
 * @brief 配置解析、边界和地址计算逻辑测试
 * @author Dawn
 * @version 1.0.0
 * @date 2026-11-02
 */

#include "test_assert.h"

#include <arpa/inet.h>
#include <stdint.h>
#include <string.h>

#include "cJSON.h"
#include "config_internal.h"
#include "linkg_cellular_config.h"
#include "linkg_device_config.h"
#include "linkg_links_config.h"
#include "linkg_network_config.h"
#include "linkg_paths_config.h"
#include "linkg_switch_policy_config.h"
#include "linkg_uart_config.h"
#include "linkg_wifi_config.h"

static void test_common_and_device(void)
{
    linkg_device_config_t decoded;
    linkg_device_config_t device;
    cJSON                *node;
    cJSON                *root;

    TEST_CHECK(config_string_length_valid("abc", 1U, 3U));
    TEST_CHECK(!config_string_length_valid("abcd", 1U, 3U));
    TEST_CHECK(config_int_range_valid(-1, -1, 1));
    TEST_CHECK(!config_int_range_valid(2, -1, 1));
    TEST_CHECK(config_uint32_range_valid(3U, 1U, 3U));
    TEST_CHECK(!config_uint32_range_valid(0U, 1U, 3U));
    TEST_CHECK(strcmp(config_error_string(CONFIG_ERR_VALIDATE), "配置校验失败") == 0);
    TEST_CHECK(strcmp(config_error_string(-9999), "未知配置错误") == 0);

    linkg_device_config_set_default(&device);
    TEST_CHECK_EQ(device.role, LINKG_DEVICE_ROLE_STA);
    TEST_CHECK_EQ(linkg_device_config_validate(&device), CONFIG_OK);

    root = cJSON_CreateObject();
    TEST_CHECK(root != NULL);
    TEST_CHECK_EQ(linkg_device_config_to_json(root, "device", &device), CONFIG_OK);
    node = cJSON_GetObjectItemCaseSensitive(root, "device");
    TEST_CHECK(node != NULL);
    memset(&decoded, 0, sizeof(decoded));
    TEST_CHECK_EQ(linkg_device_config_parse(node, &decoded), CONFIG_OK);
    TEST_CHECK_EQ(decoded.role, LINKG_DEVICE_ROLE_STA);
    cJSON_Delete(root);

    device.role = LINKG_DEVICE_ROLE_UNKNOWN;
    TEST_CHECK_EQ(linkg_device_config_validate(&device), CONFIG_ERR_VALIDATE);

    root = cJSON_Parse("{\"role\":123}");
    TEST_CHECK(root != NULL);
    TEST_CHECK_EQ(linkg_device_config_parse(root, &decoded), CONFIG_ERR_PARSE);
    cJSON_Delete(root);
}

/**
 * @brief 验证实际Ethernet地址、本机与对端组网地址及固定子网。
 */
static void test_network_addresses(void)
{
    static const struct
    {
        const char *ethernet_ip; // 实际Ethernet地址
        const char *virtual_ip;  // 本机组网访问地址
        uint8_t     host_id;     // 主机编号
    } cases[] =
    {
        { "192.168.1.1",   "172.28.2.1",   1U },
        { "192.168.1.2",   "172.28.2.2",   2U },
        { "192.168.1.100", "172.28.2.100", 100U },
        { "192.168.1.254", "172.28.2.254", 254U },
    };

    linkg_network_config_t      config;
    linkg_network_ipv4_config_t ethernet;
    linkg_network_ipv4_config_t subnet;
    struct in_addr              address;
    struct in_addr              expected;
    size_t                      index;
    uint8_t                     node_id;

    linkg_network_config_set_default(&config);
    config.node_id = 2U;
    TEST_CHECK_EQ(inet_pton(AF_INET, "172.28.0.0", &config.virtual_network), 1);

    for (index = 0U; index < sizeof(cases) / sizeof(cases[0]); index++)
    {
        TEST_CHECK_EQ(inet_pton(AF_INET, cases[index].ethernet_ip, &config.ethernet_ip), 1);
        TEST_CHECK_EQ(linkg_network_config_validate(&config), CONFIG_OK);
        TEST_CHECK(!linkg_network_config_is_direct_mode(&config));

        TEST_CHECK_EQ(linkg_network_config_get_ethernet(&config, &ethernet), CONFIG_OK);
        TEST_CHECK_EQ(ethernet.ip.s_addr, config.ethernet_ip.s_addr);
        TEST_CHECK_EQ(ntohl(ethernet.netmask.s_addr), 0xFFFFFF00U);
        TEST_CHECK_EQ(ntohl(ethernet.ip.s_addr) & 0xFFU, cases[index].host_id);

        TEST_CHECK_EQ(linkg_network_config_get_ethernet_network(&config, &subnet), CONFIG_OK);
        TEST_CHECK_EQ(ntohl(subnet.ip.s_addr), 0xC0A80100U);
        TEST_CHECK_EQ(subnet.netmask.s_addr, ethernet.netmask.s_addr);

        TEST_CHECK_EQ(linkg_network_config_get_local_virtual_address(&config, &address), CONFIG_OK);
        TEST_CHECK_EQ(inet_pton(AF_INET, cases[index].virtual_ip, &expected), 1);
        TEST_CHECK_EQ(address.s_addr, expected.s_addr);
        TEST_CHECK_EQ(linkg_network_config_get_virtual_node_id(&config, &address, &node_id), CONFIG_OK);
        TEST_CHECK_EQ(node_id, 2U);

        TEST_CHECK_EQ(linkg_network_config_get_local_virtual_subnet(&config, &subnet), CONFIG_OK);
        TEST_CHECK_EQ(ntohl(subnet.ip.s_addr), 0xAC1C0200U);
        TEST_CHECK_EQ(subnet.netmask.s_addr, ethernet.netmask.s_addr);

        TEST_CHECK_EQ(linkg_network_config_get_node_address(&config, 3U, 42U, &address), CONFIG_OK);
        TEST_CHECK_EQ(ntohl(address.s_addr), 0xAC1C032AU);
    }

    TEST_CHECK_EQ(linkg_network_config_get_tun(&config, &subnet), CONFIG_OK);
    TEST_CHECK_EQ(ntohl(subnet.ip.s_addr), 0xAC1F0802U);
    TEST_CHECK_EQ(ntohl(subnet.netmask.s_addr), 0xFFFFFF00U);
    TEST_CHECK_EQ(linkg_network_config_get_node_address(&config, 3U, 0U, &address), CONFIG_ERR_VALIDATE);
    TEST_CHECK_EQ(linkg_network_config_get_node_address(&config, 3U, 255U, &address), CONFIG_ERR_VALIDATE);
}

/**
 * @brief 验证Direct模式、非法主机地址及网段冲突。
 */
static void test_network_address_validation(void)
{
    static const char *const invalid_ips[] = { "192.168.1.0", "192.168.1.255", "8.8.8.2", "172.28.3.2", "172.31.8.2" };
    linkg_network_config_t config;
    struct in_addr         address;
    size_t                 index;

    linkg_network_config_set_default(&config);
    config.node_id = 2U;
    TEST_CHECK_EQ(inet_pton(AF_INET, "172.28.0.0", &config.virtual_network), 1);
    TEST_CHECK_EQ(inet_pton(AF_INET, "172.28.2.100", &config.ethernet_ip), 1);
    TEST_CHECK_EQ(linkg_network_config_validate(&config), CONFIG_OK);
    TEST_CHECK(linkg_network_config_is_direct_mode(&config));
    TEST_CHECK_EQ(linkg_network_config_get_local_virtual_address(&config, &address), CONFIG_OK);
    TEST_CHECK_EQ(address.s_addr, config.ethernet_ip.s_addr);

    for (index = 0U; index < sizeof(invalid_ips) / sizeof(invalid_ips[0]); index++)
    {
        TEST_CHECK_EQ(inet_pton(AF_INET, invalid_ips[index], &config.ethernet_ip), 1);
        TEST_CHECK_EQ(linkg_network_config_validate(&config), CONFIG_ERR_VALIDATE);
        TEST_CHECK(!linkg_network_config_is_direct_mode(&config));
    }

    TEST_CHECK_EQ(inet_pton(AF_INET, "192.168.1.0", &config.ethernet_ip), 1);
    TEST_CHECK_EQ(linkg_network_config_get_local_virtual_address(&config, &address), CONFIG_ERR_VALIDATE);
    TEST_CHECK_EQ(inet_pton(AF_INET, "192.168.1.255", &config.ethernet_ip), 1);
    TEST_CHECK_EQ(linkg_network_config_get_local_virtual_address(&config, &address), CONFIG_ERR_VALIDATE);
}

/**
 * @brief 验证默认值、配置复制、地址比较及新JSON往返。
 */
static void test_network_json_and_rules(void)
{
    linkg_network_config_t decoded;
    linkg_network_config_t network;
    cJSON                  *ethernet_ip;
    cJSON                  *node;
    cJSON                  *root;

    linkg_network_config_set_default(&network);
    TEST_CHECK_EQ(network.node_id, 0U);
    TEST_CHECK_EQ(network.ethernet_ip.s_addr, 0U);
    TEST_CHECK_EQ(network.virtual_network.s_addr, 0U);
    TEST_CHECK(network.dhcp.enabled);
    TEST_CHECK(!network.dhcp.default_gateway);
    TEST_CHECK(network.direct_snat_enabled);
    TEST_CHECK_EQ(network.traffic.count, 0U);

    network.node_id = 2U;
    TEST_CHECK_EQ(inet_pton(AF_INET, "172.30.0.0", &network.virtual_network), 1);
    TEST_CHECK_EQ(inet_pton(AF_INET, "192.168.10.100", &network.ethernet_ip), 1);
    TEST_CHECK_EQ(linkg_network_config_validate(&network), CONFIG_OK);

    decoded = network;
    TEST_CHECK(linkg_network_config_addresses_equal(&network, &decoded));
    decoded.dhcp.enabled = false;
    TEST_CHECK(linkg_network_config_addresses_equal(&network, &decoded));
    decoded.node_id = 3U;
    TEST_CHECK(!linkg_network_config_addresses_equal(&network, &decoded));
    decoded = network;
    TEST_CHECK_EQ(inet_pton(AF_INET, "172.29.0.0", &decoded.virtual_network), 1);
    TEST_CHECK(!linkg_network_config_addresses_equal(&network, &decoded));
    decoded = network;
    TEST_CHECK_EQ(inet_pton(AF_INET, "192.168.10.2", &decoded.ethernet_ip), 1);
    TEST_CHECK(!linkg_network_config_addresses_equal(&network, &decoded));

    root = cJSON_CreateObject();
    TEST_CHECK(root != NULL);
    TEST_CHECK_EQ(linkg_network_config_to_json(root, "network", &network), CONFIG_OK);
    node = cJSON_GetObjectItemCaseSensitive(root, "network");
    TEST_CHECK(node != NULL);
    ethernet_ip = cJSON_GetObjectItemCaseSensitive(node, "ethernet_ip");
    TEST_CHECK(cJSON_IsString(ethernet_ip));
    TEST_CHECK(strcmp(ethernet_ip->valuestring, "192.168.10.100") == 0);
    TEST_CHECK(cJSON_GetObjectItemCaseSensitive(node, "ethernet_network") == NULL);
    TEST_CHECK_EQ(linkg_network_config_parse(node, &decoded), CONFIG_OK);
    TEST_CHECK(linkg_network_config_addresses_equal(&network, &decoded));

    TEST_CHECK(cJSON_SetValuestring(ethernet_ip, "192.168.10.0") != NULL);
    TEST_CHECK_EQ(linkg_network_config_parse(node, &decoded), CONFIG_ERR_VALIDATE);
    TEST_CHECK(cJSON_SetValuestring(ethernet_ip, "192.168.10.255") != NULL);
    TEST_CHECK_EQ(linkg_network_config_parse(node, &decoded), CONFIG_ERR_VALIDATE);
    cJSON_DeleteItemFromObjectCaseSensitive(node, "ethernet_ip");
    TEST_CHECK(cJSON_AddStringToObject(node, "ethernet_network", "192.168.10.0") != NULL);
    TEST_CHECK(linkg_network_config_parse(node, &decoded) != CONFIG_OK);
    TEST_CHECK(linkg_network_config_addresses_equal(&network, &decoded));
    cJSON_Delete(root);

    network.node_id = 0U;
    TEST_CHECK_EQ(linkg_network_config_validate(&network), CONFIG_ERR_VALIDATE);
    network.node_id = 2U;

    network.traffic.count                  = 2U;
    network.traffic.rules[0].traffic_class = LINKG_NETWORK_TRAFFIC_CLASS_REALTIME;
    network.traffic.rules[0].protocol      = LINKG_NETWORK_PORT_PROTOCOL_UDP;
    network.traffic.rules[0].start_port    = 5000U;
    network.traffic.rules[0].end_port      = 5100U;
    network.traffic.rules[1]               = network.traffic.rules[0];
    network.traffic.rules[1].start_port    = 5050U;
    network.traffic.rules[1].end_port      = 5200U;
    TEST_CHECK_EQ(linkg_network_config_validate(&network), CONFIG_ERR_VALIDATE);
}

static void test_link_path_and_radio_config(void)
{
    linkg_cellular_config_t cellular;
    linkg_links_config_t    decoded_links;
    linkg_links_config_t    links;
    linkg_paths_config_t    decoded_paths;
    linkg_paths_config_t    paths;
    linkg_wifi_config_t     wifi;
    cJSON                  *node;
    cJSON                  *root;

    linkg_paths_config_set_default(&paths);
    TEST_CHECK_EQ(linkg_paths_config_validate(&paths), CONFIG_OK);
    root = cJSON_CreateObject();
    TEST_CHECK(root != NULL);
    TEST_CHECK_EQ(linkg_paths_config_to_json(root, "paths", &paths), CONFIG_OK);
    node = cJSON_GetObjectItemCaseSensitive(root, "paths");
    TEST_CHECK_EQ(linkg_paths_config_parse(node, &decoded_paths), CONFIG_OK);
    TEST_CHECK_EQ(decoded_paths.wifi.enabled, paths.wifi.enabled);
    TEST_CHECK_EQ(decoded_paths.cellular.priority, paths.cellular.priority);
    cJSON_Delete(root);

    paths.wifi.enabled     = false;
    paths.cellular.enabled = false;
    TEST_CHECK_EQ(linkg_paths_config_validate(&paths), CONFIG_ERR_VALIDATE);
    linkg_paths_config_set_default(&paths);
    paths.cellular.enabled  = true;
    paths.cellular.priority = paths.wifi.priority;
    TEST_CHECK_EQ(linkg_paths_config_validate(&paths), CONFIG_ERR_VALIDATE);

    linkg_wifi_config_set_default(&wifi);
    TEST_CHECK_EQ(linkg_wifi_config_validate(&wifi), CONFIG_OK);
    wifi.ap.security = LINKG_WIFI_SECURITY_WPA2_PSK;
    strcpy(wifi.ap.password, "short");
    TEST_CHECK_EQ(linkg_wifi_config_validate(&wifi), CONFIG_ERR_VALIDATE);
    linkg_wifi_config_set_default(&wifi);
    wifi.wideband.work_mode                = LINKG_WIFI_WORK_MODE_WIDE;
    wifi.wideband.wide_params.protocol_mode = LINKG_WIFI_PROTOCOL_N;
    wifi.wideband.wide_params.ap_bandwidth  = LINKG_WIFI_WIDE_BANDWIDTH_80_MHZ;
    TEST_CHECK_EQ(linkg_wifi_config_validate(&wifi), CONFIG_ERR_VALIDATE);

    linkg_cellular_config_set_default(&cellular);
    TEST_CHECK_EQ(linkg_cellular_config_validate(&cellular), CONFIG_OK);
    strcpy(cellular.pin, "12");
    TEST_CHECK_EQ(linkg_cellular_config_validate(&cellular), CONFIG_ERR_VALIDATE);

    linkg_links_config_set_default(&links);
    TEST_CHECK_EQ(linkg_links_config_validate(&links), CONFIG_OK);
    root = cJSON_CreateObject();
    TEST_CHECK(root != NULL);
    TEST_CHECK_EQ(linkg_links_config_to_json(root, "links", &links), CONFIG_OK);
    node = cJSON_GetObjectItemCaseSensitive(root, "links");
    TEST_CHECK_EQ(linkg_links_config_parse(LINKG_DEVICE_ROLE_AP, node, &decoded_links), CONFIG_OK);
    TEST_CHECK_EQ(decoded_links.wifi.enabled, links.wifi.enabled);
    TEST_CHECK_EQ(decoded_links.cellular.network_mode, links.cellular.network_mode);
    cJSON_Delete(root);
}

static void test_uart_config(void)
{
    linkg_uart_config_t decoded;
    linkg_uart_config_t uart;
    cJSON              *node;
    cJSON              *root;

    linkg_uart_config_set_default(&uart);
    TEST_CHECK_EQ(linkg_uart_config_validate(&uart), CONFIG_OK);
    TEST_CHECK(linkg_uart_config_reserved_port(LINKG_UART_ROUTE_PROTO_UDP, 29600U));
    TEST_CHECK(linkg_uart_config_reserved_port(LINKG_UART_ROUTE_PROTO_TCP, 29608U));
    TEST_CHECK(!linkg_uart_config_reserved_port(LINKG_UART_ROUTE_PROTO_UDP, 5600U));

    uart.count                          = 1U;
    uart.items[0].uart_num              = 0U;
    uart.items[0].port_config.type      = LINKG_UART_PORT_TYPE_NORMAL;
    uart.items[0].port_config.baudrate  = 115200U;
    uart.items[0].port_config.data_bits = 8U;
    uart.items[0].port_config.stop_bits = 1U;
    uart.items[0].port_config.parity    = 'n';
    uart.items[0].route_count           = 1U;
    uart.items[0].routes[0].proto       = LINKG_UART_ROUTE_PROTO_UDP;
    uart.items[0].routes[0].endpoint    = LINKG_UART_ROUTE_ENDPOINT_REMOTE;
    uart.items[0].routes[0].dir         = LINKG_UART_ROUTE_DIR_BOTH;
    uart.items[0].routes[0].port        = 5600U;
    TEST_CHECK_EQ(inet_pton(AF_INET, "172.30.2.1", &uart.items[0].routes[0].ip), 1);
    TEST_CHECK_EQ(linkg_uart_config_validate(&uart), CONFIG_OK);

    root = cJSON_CreateObject();
    TEST_CHECK(root != NULL);
    TEST_CHECK_EQ(linkg_uart_config_to_json(root, "uart", &uart), CONFIG_OK);
    node = cJSON_GetObjectItemCaseSensitive(root, "uart");
    TEST_CHECK(node != NULL);
    TEST_CHECK_EQ(linkg_uart_config_parse(node, &decoded), CONFIG_OK);
    TEST_CHECK(linkg_uart_config_equal(&uart, &decoded));
    cJSON_Delete(root);

    uart.items[0].routes[0].port = 29600U;
    uart.items[0].routes[0].endpoint = LINKG_UART_ROUTE_ENDPOINT_LOCAL;
    TEST_CHECK_EQ(linkg_uart_config_validate(&uart), CONFIG_ERR_VALIDATE);

    linkg_uart_config_set_default(&uart);
    uart.count                          = 1U;
    uart.items[0].uart_num              = 0U;
    uart.items[0].port_config.type      = LINKG_UART_PORT_TYPE_SBUS;
    uart.items[0].port_config.baudrate  = 115200U;
    uart.items[0].port_config.data_bits = 8U;
    uart.items[0].port_config.stop_bits = 2U;
    uart.items[0].port_config.parity    = 'e';
    TEST_CHECK_EQ(linkg_uart_config_validate(&uart), CONFIG_ERR_VALIDATE);
}

/**
 * @brief 验证切换策略默认值、边界及JSON往返转换。
 */
static void test_switch_policy_config(void)
{
    const char *invalid[] = {"[]", "{\"realtime_protection\":null}",
                             "{\"realtime_protection\":{\"enabled\":1}}",
                             "{\"realtime_protection\":{\"rtt_threshold_ms\":\"50\"}}",
                             "{\"realtime_protection\":{\"rtt_threshold_ms\":50.5}}",
                             "{\"realtime_protection\":{\"rtt_threshold_ms\":9}}",
                             "{\"realtime_protection\":{\"rtt_threshold_ms\":201}}"};
    linkg_switch_policy_config_t config;
    linkg_switch_policy_config_t decoded;
    cJSON                       *root;
    cJSON                       *node;
    size_t                       index;

    linkg_switch_policy_config_set_default(&config);

    TEST_CHECK(!config.realtime_protection.enabled);
    TEST_CHECK_EQ(config.realtime_protection.rtt_threshold_ms, 50U);
    TEST_CHECK_EQ(linkg_switch_policy_config_validate(&config), CONFIG_OK);

    node = cJSON_CreateObject();
    TEST_CHECK_EQ(linkg_switch_policy_config_parse(node, &decoded), CONFIG_OK);
    TEST_CHECK(!decoded.realtime_protection.enabled);
    TEST_CHECK_EQ(decoded.realtime_protection.rtt_threshold_ms, 50U);
    cJSON_Delete(node);

    node = cJSON_Parse("{\"realtime_protection\":{\"enabled\":true}}");
    TEST_CHECK_EQ(linkg_switch_policy_config_parse(node, &decoded), CONFIG_OK);
    TEST_CHECK(decoded.realtime_protection.enabled);
    TEST_CHECK_EQ(decoded.realtime_protection.rtt_threshold_ms, 50U);
    cJSON_Delete(node);

    config.realtime_protection.rtt_threshold_ms = 9U;
    TEST_CHECK_EQ(linkg_switch_policy_config_validate(&config), CONFIG_ERR_VALIDATE);
    config.realtime_protection.rtt_threshold_ms = 10U;
    TEST_CHECK_EQ(linkg_switch_policy_config_validate(&config), CONFIG_OK);
    config.realtime_protection.rtt_threshold_ms = 200U;
    TEST_CHECK_EQ(linkg_switch_policy_config_validate(&config), CONFIG_OK);
    config.realtime_protection.rtt_threshold_ms = 201U;
    TEST_CHECK_EQ(linkg_switch_policy_config_validate(&config), CONFIG_ERR_VALIDATE);

    config.realtime_protection.enabled          = true;
    config.realtime_protection.rtt_threshold_ms = 80U;

    root = cJSON_CreateObject();
    TEST_CHECK_EQ(linkg_switch_policy_config_to_json(root, "switch_policy", &config), CONFIG_OK);
    node = cJSON_GetObjectItemCaseSensitive(root, "switch_policy");
    TEST_CHECK_EQ(linkg_switch_policy_config_parse(node, &decoded), CONFIG_OK);
    TEST_CHECK(decoded.realtime_protection.enabled);
    TEST_CHECK_EQ(decoded.realtime_protection.rtt_threshold_ms, 80U);
    cJSON_Delete(root);

    // 非法字段不得修改上一次成功解析的配置。
    for (index = 0U; index < sizeof(invalid) / sizeof(invalid[0]); index++)
    {
        node = cJSON_Parse(invalid[index]);
        TEST_CHECK(node != NULL);
        TEST_CHECK(linkg_switch_policy_config_parse(node, &decoded) != CONFIG_OK);
        TEST_CHECK(decoded.realtime_protection.enabled);
        TEST_CHECK_EQ(decoded.realtime_protection.rtt_threshold_ms, 80U);
        cJSON_Delete(node);
    }
}

int main(void)
{
    TEST_RUN(test_common_and_device);
    TEST_RUN(test_network_addresses);
    TEST_RUN(test_network_address_validation);
    TEST_RUN(test_network_json_and_rules);
    TEST_RUN(test_link_path_and_radio_config);
    TEST_RUN(test_uart_config);
    TEST_RUN(test_switch_policy_config);

    return linkg_test_finish("config");
}
