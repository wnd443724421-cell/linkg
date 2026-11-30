/**
 * @file web_internal.h
 * @brief LinkG Web服务内部接口
 */

#ifndef LINKG_WEB_INTERNAL_H
#define LINKG_WEB_INTERNAL_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

#include "cJSON.h"
#include "linkg_system_resources.h"

#ifdef __cplusplus
extern "C" {
#endif

/****************************** 命令定义 ******************************/

typedef enum
{
    LINKG_WEB_CMD_INVALID               = 0,    // 无效命令
    LINKG_WEB_CMD_HEADER_GET            = 1001, // 获取Web固定头部状态
    LINKG_WEB_CMD_OVERVIEW_GET          = 1002, // 获取概览界面的参数
    LINKG_WEB_CMD_SWITCH_STATUS_GET     = 1003, // 获取Switch运行状态
    LINKG_WEB_CMD_WIFI_CONFIG_GET       = 1004, // 获取WiFi配置
    LINKG_WEB_CMD_WIFI_CONFIG_SET       = 1005, // 设置WiFi配置
    LINKG_WEB_CMD_WIFI_STATUS_GET       = 1006, // 获取WiFi运行状态
    LINKG_WEB_CMD_CELLULAR_CONFIG_GET   = 1007, // 获取蜂窝网络配置
    LINKG_WEB_CMD_CELLULAR_CONFIG_SET   = 1008, // 设置蜂窝网络配置
    LINKG_WEB_CMD_CELLULAR_STATUS_GET   = 1009, // 获取蜂窝网络运行状态
    LINKG_WEB_CMD_TRAFFIC_CONFIG_GET    = 1010, // 获取业务流量分类规则
    LINKG_WEB_CMD_UART_CONFIG_GET       = 1012, // 获取串口配置
    LINKG_WEB_CMD_UART_CONFIG_SET       = 1013, // 异步应用串口配置
    LINKG_WEB_CMD_UART_STATUS_GET       = 1014, // 获取串口运行和应用状态
    LINKG_WEB_CMD_TRAFFIC_CONFIG_SET    = 1011, // 设置业务流量分类规则
    LINKG_WEB_CMD_NETWORK_BASIC_GET     = 1015, // 获取运行及已保存基础网络
    LINKG_WEB_CMD_NETWORK_BASIC_SET     = 1016, // 保存基础网络及DHCP配置
    LINKG_WEB_CMD_NETWORK_BASIC_RESTART = 1017, // 确认后异步重启全部服务
    LINKG_WEB_CMD_DEVICE_INFO_GET       = 1018, // 设备信息及角色状态
    LINKG_WEB_CMD_DEVICE_ROLE_SET       = 1019, // 保存AP/STA角色
    LINKG_WEB_CMD_DEVICE_RESTART        = 1020, // 确认重启全部服务
    LINKG_WEB_CMD_UPGRADE_START         = 1021, // 启动升级包校验与安装
    LINKG_WEB_CMD_UPGRADE_STATUS_GET    = 1022, // 获取升级安装状态
    LINKG_WEB_CMD_SYSTEM_REBOOT         = 1023, // 手动重启LinkG服务或整机
    LINKG_WEB_CMD_SYSTEM_FACTORY_RESET  = 1024, // 手动恢复出厂配置并整机重启
    LINKG_WEB_CMD_UART_DIAG_START       = 1025, // 启动UART硬件诊断
    LINKG_WEB_CMD_UART_DIAG_GET         = 1026, // 获取UART硬件诊断状态及结果
    LINKG_WEB_CMD_UART_DIAG_STOP        = 1027, // 请求取消UART硬件诊断
    LINKG_WEB_CMD_SPEEDTEST_START       = 1028, // 启动5G测速任务
    LINKG_WEB_CMD_SPEEDTEST_GET         = 1029, // 查询5G测速任务
    LINKG_WEB_CMD_SPEEDTEST_STOP        = 1030, // 取消5G测速任务
    LINKG_WEB_CMD_CONFIG_EXPORT        = 1031, // 导出完整用户配置快照
    LINKG_WEB_CMD_CONFIG_IMPORT        = 1032, // 导入配置并重载全部服务
    LINKG_WEB_CMD_WIFI_SCAN_START      = 1033, // 启动独占被动信道扫描
    LINKG_WEB_CMD_WIFI_SCAN_GET        = 1034, // 查询扫描与恢复结果
    LINKG_WEB_CMD_WIFI_SCAN_STOP       = 1035, // 取消扫描并恢复Wi-Fi
    LINKG_WEB_CMD_RF_TEST_START         = 1036, // 启动独占蜂窝射频强发
    LINKG_WEB_CMD_RF_TEST_GET           = 1037, // 获取射频测试状态及参数表
    LINKG_WEB_CMD_RF_TEST_STOP          = 1038, // 停止强发并恢复蜂窝模块
    LINKG_WEB_CMD_SWITCH_POLICY_GET     = 1039, // 获取链路切换策略配置
    LINKG_WEB_CMD_SWITCH_POLICY_SET     = 1040  // 设置链路切换策略配置
} linkg_web_cmd_t;

/****************************** 类型定义 ******************************/

typedef int (*linkg_web_handler_t)(const cJSON *param, char **response);

/****************************** 服务接口 ******************************/

int  _linkg_web_server_init(void);
int  _linkg_web_server_start(void);
int  _linkg_web_server_stop(void);
int  _linkg_web_server_deinit(void);
int  _linkg_web_network_basic_init(void);
const char *_linkg_web_network_basic_instance(void);
void _linkg_web_network_response_complete(bool sent);
int  _linkg_web_device_init(void);
void _linkg_web_device_response_complete(bool sent);
void _linkg_web_config_init(void);
void _linkg_web_config_response_complete(bool sent);
void _linkg_web_config_retry_reload(void);
bool _linkg_web_config_reload_pending(void);
void _linkg_web_system_init(void);
void _linkg_web_system_response_complete(bool sent);

/****************************** 请求分发 ******************************/

int  _linkg_web_dispatch_request(const char *request, size_t request_length, char **response, size_t *response_length);

/****************************** 响应构造 ******************************/

int  _linkg_web_response_success(int cmd, cJSON *data, const char *message, char **response);
int  _linkg_web_response_error(int cmd, const char *message, char **response);

/****************************** 请求处理 ******************************/

int  _linkg_web_handler_config_export(const cJSON *param, char **response);
int  _linkg_web_handler_config_import(const cJSON *param, char **response);

int  _linkg_web_handler_header_get(const cJSON *param, char **response);
int  _linkg_web_handler_overview_get(const cJSON *param, char **response);
int  _linkg_web_handler_switch_status_get(const cJSON *param, char **response);
int  _linkg_web_handler_switch_policy_get(const cJSON *param, char **response);
int  _linkg_web_handler_switch_policy_set(const cJSON *param, char **response);

int  _linkg_web_handler_wifi_config_get(const cJSON *param, char **response);
int  _linkg_web_handler_wifi_config_set(const cJSON *param, char **response);
int  _linkg_web_handler_wifi_status_get(const cJSON *param, char **response);
int  _linkg_web_handler_wifi_scan_start(const cJSON *param, char **response);
int  _linkg_web_handler_wifi_scan_get(const cJSON *param, char **response);
int  _linkg_web_handler_wifi_scan_stop(const cJSON *param, char **response);
int  _linkg_web_handler_rf_test_start(const cJSON *param, char **response);
int  _linkg_web_handler_rf_test_get(const cJSON *param, char **response);
int  _linkg_web_handler_rf_test_stop(const cJSON *param, char **response);

int  _linkg_web_handler_cellular_config_get(const cJSON *param, char **response);
int  _linkg_web_handler_cellular_config_set(const cJSON *param, char **response);
int  _linkg_web_handler_cellular_status_get(const cJSON *param, char **response);

int  _linkg_web_handler_uart_config_get(const cJSON *param, char **response);
int  _linkg_web_handler_uart_config_set(const cJSON *param, char **response);
int  _linkg_web_handler_uart_status_get(const cJSON *param, char **response);
int  _linkg_web_handler_uart_diagnostic_start(const cJSON *param, char **response);
int  _linkg_web_handler_uart_diagnostic_get(const cJSON *param, char **response);
int  _linkg_web_handler_uart_diagnostic_stop(const cJSON *param, char **response);
int  _linkg_web_handler_speedtest_start(const cJSON *param, char **response);
int  _linkg_web_handler_speedtest_get(const cJSON *param, char **response);
int  _linkg_web_handler_speedtest_stop(const cJSON *param, char **response);

int  _linkg_web_handler_traffic_config_get(const cJSON *param, char **response);
int  _linkg_web_handler_traffic_config_set(const cJSON *param, char **response);
int  _linkg_web_handler_network_basic_get(const cJSON *param, char **response);
int  _linkg_web_handler_network_basic_set(const cJSON *param, char **response);
int  _linkg_web_handler_network_basic_restart(const cJSON *param, char **response);

int  _linkg_web_handler_device_info_get(const cJSON *param, char **response);
int  _linkg_web_handler_device_role_set(const cJSON *param, char **response);
int  _linkg_web_handler_device_restart(const cJSON *param, char **response);

int  _linkg_web_handler_system_reboot(const cJSON *param, char **response);
int  _linkg_web_handler_system_factory_reset(const cJSON *param, char **response);

int  _linkg_web_handler_upgrade_start(const cJSON *param, char **response);
int  _linkg_web_handler_upgrade_status_get(const cJSON *param, char **response);

#ifdef __cplusplus
}
#endif

#endif
