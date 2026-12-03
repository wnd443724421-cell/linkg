/**
 * @file web_dispatch.c
 * @brief LinkG Web请求解析与命令分发实现
 * @author Dawn
 * @version 1.0.0
 * @date 2026-09-13
 */

#include "web_internal.h"

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "linkg_json.h"
#include "linkg_config.h"
#include "linkg_diagnostic_submit.h"
#include "linkg_lifecycle.h"
#include "linkg_network_scan.h"
#include "linkg_rf_test.h"

/****************************** 内部类型 ******************************/

typedef struct
{
    int                 cmd;     // Web命令编号
    linkg_web_handler_t handler; // 命令处理函数
} linkg_web_command_entry_t;

/****************************** 命令映射 ******************************/

static const linkg_web_command_entry_t g_web_commands[] =
{
    {LINKG_WEB_CMD_HEADER_GET,            _linkg_web_handler_header_get},
    {LINKG_WEB_CMD_OVERVIEW_GET,          _linkg_web_handler_overview_get},
    {LINKG_WEB_CMD_SWITCH_STATUS_GET,     _linkg_web_handler_switch_status_get},
    {LINKG_WEB_CMD_SWITCH_POLICY_GET,     _linkg_web_handler_switch_policy_get},
    {LINKG_WEB_CMD_SWITCH_POLICY_SET,     _linkg_web_handler_switch_policy_set},
    {LINKG_WEB_CMD_WIFI_CONFIG_GET,       _linkg_web_handler_wifi_config_get},
    {LINKG_WEB_CMD_WIFI_CONFIG_SET,       _linkg_web_handler_wifi_config_set},
    {LINKG_WEB_CMD_WIFI_STATUS_GET,       _linkg_web_handler_wifi_status_get},
    {LINKG_WEB_CMD_CELLULAR_CONFIG_GET,   _linkg_web_handler_cellular_config_get},
    {LINKG_WEB_CMD_CELLULAR_CONFIG_SET,   _linkg_web_handler_cellular_config_set},
    {LINKG_WEB_CMD_CELLULAR_STATUS_GET,   _linkg_web_handler_cellular_status_get},
    {LINKG_WEB_CMD_TRAFFIC_CONFIG_GET,    _linkg_web_handler_traffic_config_get},
    {LINKG_WEB_CMD_TRAFFIC_CONFIG_SET,    _linkg_web_handler_traffic_config_set},
    {LINKG_WEB_CMD_UART_CONFIG_GET,       _linkg_web_handler_uart_config_get},
    {LINKG_WEB_CMD_UART_CONFIG_SET,       _linkg_web_handler_uart_config_set},
    {LINKG_WEB_CMD_UART_STATUS_GET,       _linkg_web_handler_uart_status_get},
    {LINKG_WEB_CMD_UART_DIAG_START,       _linkg_web_handler_uart_diagnostic_start},
    {LINKG_WEB_CMD_UART_DIAG_GET,         _linkg_web_handler_uart_diagnostic_get},
    {LINKG_WEB_CMD_UART_DIAG_STOP,        _linkg_web_handler_uart_diagnostic_stop},
    {LINKG_WEB_CMD_SPEEDTEST_START,       _linkg_web_handler_speedtest_start},
    {LINKG_WEB_CMD_SPEEDTEST_GET,         _linkg_web_handler_speedtest_get},
    {LINKG_WEB_CMD_SPEEDTEST_STOP,        _linkg_web_handler_speedtest_stop},
    {LINKG_WEB_CMD_NETWORK_BASIC_GET,     _linkg_web_handler_network_basic_get},
    {LINKG_WEB_CMD_NETWORK_BASIC_SET,     _linkg_web_handler_network_basic_set},
    {LINKG_WEB_CMD_NETWORK_BASIC_RESTART, _linkg_web_handler_network_basic_restart},
    {LINKG_WEB_CMD_DEVICE_INFO_GET,       _linkg_web_handler_device_info_get},
    {LINKG_WEB_CMD_DEVICE_ROLE_SET,       _linkg_web_handler_device_role_set},
    {LINKG_WEB_CMD_DEVICE_RESTART,        _linkg_web_handler_device_restart},
    {LINKG_WEB_CMD_UPGRADE_START,         _linkg_web_handler_upgrade_start},
    {LINKG_WEB_CMD_UPGRADE_STATUS_GET,    _linkg_web_handler_upgrade_status_get},
    {LINKG_WEB_CMD_SYSTEM_REBOOT,         _linkg_web_handler_system_reboot},
    {LINKG_WEB_CMD_SYSTEM_FACTORY_RESET,  _linkg_web_handler_system_factory_reset},
    {LINKG_WEB_CMD_CONFIG_EXPORT,        _linkg_web_handler_config_export},
    {LINKG_WEB_CMD_CONFIG_IMPORT,        _linkg_web_handler_config_import},
    {LINKG_WEB_CMD_WIFI_SCAN_START,      _linkg_web_handler_wifi_scan_start},
    {LINKG_WEB_CMD_WIFI_SCAN_GET,        _linkg_web_handler_wifi_scan_get},
    {LINKG_WEB_CMD_WIFI_SCAN_STOP,       _linkg_web_handler_wifi_scan_stop},
    {LINKG_WEB_CMD_INVALID,               NULL}
};

/****************************** 内部辅助 ******************************/

/**
 * @brief 根据命令编号查找Web处理函数。
 */
static linkg_web_handler_t _linkg_web_find_handler(int cmd)
{
    size_t index;

    for (index = 0U; g_web_commands[index].handler != NULL; index++)
    {
        if (g_web_commands[index].cmd == cmd)
        {
            return g_web_commands[index].handler;
        }
    }

    return NULL;
}

/****************************** 请求分发 ******************************/

/**
 * @brief 解析并分发一条完整Web请求。
 *
 * request由调用方持有，本函数只借用。
 * 成功返回的response所有权转移给调用方，必须使用linkg_json_string_free释放。
 */
int _linkg_web_dispatch_request(const char *request, size_t request_length, char **response, size_t *response_length)
{
    linkg_web_handler_t handler;
    const cJSON        *param;
    cJSON              *root;
    bool                param_found;
    int                 cmd;
    int                 ret;

    if (request == NULL || request_length == 0U || response == NULL || response_length == NULL)
    {
        return -EINVAL;
    }

    *response        = NULL;
    *response_length = 0U;

    root        = NULL;
    param       = NULL;
    param_found = false;
    cmd         = LINKG_WEB_CMD_INVALID;

    ret = linkg_json_parse_buffer(request, request_length, &root);
    if (ret != LINKG_JSON_OK)
    {
        ret = _linkg_web_response_error(LINKG_WEB_CMD_INVALID, "请求JSON格式无效", response);
        if (ret != 0)
        {
            return ret;
        }

        *response_length = strlen(*response);

        return 0;
    }

    ret = linkg_json_get_int(root, "cmd", &cmd);
    if (ret != LINKG_JSON_OK)
    {
        ret = _linkg_web_response_error(LINKG_WEB_CMD_INVALID, "请求缺少有效的cmd字段", response);

        cJSON_Delete(root);

        if (ret != 0)
        {
            return ret;
        }

        *response_length = strlen(*response);

        return 0;
    }

    ret = linkg_json_try_get_object(root, "param", &param, &param_found);
    if (ret != LINKG_JSON_OK)
    {
        ret = _linkg_web_response_error(cmd, "param字段必须为JSON对象", response);

        cJSON_Delete(root);

        if (ret != 0)
        {
            return ret;
        }

        *response_length = strlen(*response);

        return 0;
    }

    if (!param_found)
    {
        param = NULL;
    }

    handler = _linkg_web_find_handler(cmd);
    if (handler == NULL)
    {
        ret = _linkg_web_response_error(cmd, "不支持的Web命令", response);

        cJSON_Delete(root);

        if (ret != 0)
        {
            return ret;
        }

        *response_length = strlen(*response);

        return 0;
    }

    // 退出已经开始时拒绝新配置和新任务；诊断取消仍允许执行。
    if ((linkg_lifecycle_is_exit_requested() || linkg_config_import_pending()) &&
        (cmd == LINKG_WEB_CMD_WIFI_CONFIG_SET || cmd == LINKG_WEB_CMD_CELLULAR_CONFIG_SET ||
         cmd == LINKG_WEB_CMD_SWITCH_POLICY_SET ||
         cmd == LINKG_WEB_CMD_TRAFFIC_CONFIG_SET || cmd == LINKG_WEB_CMD_UART_CONFIG_SET ||
         cmd == LINKG_WEB_CMD_NETWORK_BASIC_SET || cmd == LINKG_WEB_CMD_NETWORK_BASIC_RESTART ||
         cmd == LINKG_WEB_CMD_DEVICE_ROLE_SET || cmd == LINKG_WEB_CMD_DEVICE_RESTART ||
         cmd == LINKG_WEB_CMD_CONFIG_IMPORT ||
         cmd == LINKG_WEB_CMD_SYSTEM_REBOOT || cmd == LINKG_WEB_CMD_SYSTEM_FACTORY_RESET ||
         cmd == LINKG_WEB_CMD_UART_DIAG_START || cmd == LINKG_WEB_CMD_SPEEDTEST_START ||
         cmd == LINKG_WEB_CMD_WIFI_SCAN_START))
    {
        cJSON_Delete(root);
        ret = _linkg_web_response_error(cmd, "服务正在停止或重启，请稍后重新连接", response);
        if (ret == 0)
        {
            *response_length = strlen(*response);
        }
        return ret;
    }

    // 独占扫描和恢复期间冻结新配置及其他诊断，状态读取和取消继续开放。
    if ((linkg_network_scan_active() || linkg_rf_test_active()) &&
        (cmd == LINKG_WEB_CMD_WIFI_CONFIG_SET || cmd == LINKG_WEB_CMD_CELLULAR_CONFIG_SET ||
         cmd == LINKG_WEB_CMD_SWITCH_POLICY_SET ||
         cmd == LINKG_WEB_CMD_TRAFFIC_CONFIG_SET || cmd == LINKG_WEB_CMD_UART_CONFIG_SET ||
         cmd == LINKG_WEB_CMD_NETWORK_BASIC_SET || cmd == LINKG_WEB_CMD_NETWORK_BASIC_RESTART ||
         cmd == LINKG_WEB_CMD_DEVICE_ROLE_SET || cmd == LINKG_WEB_CMD_DEVICE_RESTART ||
         cmd == LINKG_WEB_CMD_CONFIG_IMPORT || cmd == LINKG_WEB_CMD_UPGRADE_START ||
         cmd == LINKG_WEB_CMD_SYSTEM_REBOOT || cmd == LINKG_WEB_CMD_SYSTEM_FACTORY_RESET ||
         cmd == LINKG_WEB_CMD_UART_DIAG_START || cmd == LINKG_WEB_CMD_SPEEDTEST_START ||
         cmd == LINKG_WEB_CMD_WIFI_SCAN_START))
    {
        cJSON_Delete(root);
        ret = _linkg_web_response_error(cmd, "无线诊断或恢复中，请等待任务结束", response);
        if (ret == 0)
        {
            *response_length = strlen(*response);
        }
        return ret;
    }

    // UART后台事务与其他Web写请求互斥；状态读取无需等待重载完成。
    if (cmd == LINKG_WEB_CMD_WIFI_CONFIG_SET || cmd == LINKG_WEB_CMD_CELLULAR_CONFIG_SET ||
        cmd == LINKG_WEB_CMD_SWITCH_POLICY_SET ||
        cmd == LINKG_WEB_CMD_TRAFFIC_CONFIG_SET || cmd == LINKG_WEB_CMD_NETWORK_BASIC_SET ||
        cmd == LINKG_WEB_CMD_NETWORK_BASIC_RESTART ||
        cmd == LINKG_WEB_CMD_DEVICE_ROLE_SET || cmd == LINKG_WEB_CMD_DEVICE_RESTART ||
        cmd == LINKG_WEB_CMD_CONFIG_IMPORT || cmd == LINKG_WEB_CMD_WIFI_SCAN_START ||
        cmd == LINKG_WEB_CMD_SYSTEM_REBOOT || cmd == LINKG_WEB_CMD_SYSTEM_FACTORY_RESET)
    {
        ret = linkg_config_transaction_begin();
        if (ret == 0)
        {
            // 获取事务后再次检查，防止等待期间其他请求刚刚提交射频任务。
            if (linkg_rf_test_active())
            {
                ret = _linkg_web_response_error(cmd, "射频诊断正在执行，请等待恢复", response);
            }
            else
            {
                ret = handler(param, response);
            }
            linkg_config_transaction_end();
        }
        else
        {
            ret = _linkg_web_response_error(cmd, "配置正在应用，请稍后再保存", response);
        }
    }
    else if (cmd == LINKG_WEB_CMD_UPGRADE_START || cmd == LINKG_WEB_CMD_UART_DIAG_START ||
             cmd == LINKG_WEB_CMD_SPEEDTEST_START)
    {
        // 与AT射频任务串行提交，不持有UART后台需要的配置事务锁。
        ret = linkg_diagnostic_submit_begin();
        if (ret == 0)
        {
            if (linkg_lifecycle_is_exit_requested() || linkg_config_import_pending())
            {
                ret = _linkg_web_response_error(cmd, "服务正在停止或重启，请稍后重新连接", response);
            }
            else if (linkg_network_scan_active() || linkg_rf_test_active())
            {
                ret = _linkg_web_response_error(cmd, "无线诊断或恢复中，请等待任务结束", response);
            }
            else
            {
                ret = handler(param, response);
            }

            linkg_diagnostic_submit_end();
        }
        else
        {
            ret = _linkg_web_response_error(cmd, "设备正在提交维护任务，请稍后重试", response);
        }
    }
    else
    {
        ret = handler(param, response);
    }

    cJSON_Delete(root);

    if (ret != 0)
    {
        return ret;
    }

    if (*response == NULL)
    {
        return -EPROTO;
    }

    *response_length = strlen(*response);

    return 0;
}
