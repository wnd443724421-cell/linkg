/**
 * @file web_handler_switch_policy.c
 * @brief LinkG Web链路切换策略配置处理实现
 * @author Dawn
 * @version 1.0.0
 * @date 2026-11-30
 */

#include "web_internal.h"

#include <errno.h>

#include "linkg_config.h"
#include "linkg_json.h"
#include "linkg_log.h"
#include "linkg_node.h"

/****************************** 内部辅助 ******************************/

/**
 * @brief 检查当前运行角色及已保存角色是否均为STA。
 */
static bool _linkg_web_switch_policy_sta(const linkg_config_t *config)
{
    const linkg_node_info_t *local;

    local = linkg_node_get_local();

    return local != NULL &&
           local->role == LINKG_DEVICE_ROLE_STA &&
           config->device.role == LINKG_DEVICE_ROLE_STA;
}

/**
 * @brief 构造当前策略配置及RTT合法范围的响应。
 */
static int _linkg_web_switch_policy_response(int cmd, const linkg_switch_policy_config_t *config, const char *message, char **response)
{
    cJSON *data;
    int    ret;

    data = cJSON_CreateObject();
    if (data == NULL)
    {
        return -ENOMEM;
    }

    ret = linkg_switch_policy_config_to_json(data, "switch_policy", config);
    if (ret != 0)
    {
        cJSON_Delete(data);
        return ret;
    }

    ret = linkg_json_add_uint32(data, "rtt_min_ms", LINKG_REALTIME_PROTECTION_MIN_RTT_MS);
    if (ret == LINKG_JSON_OK)
    {
        ret = linkg_json_add_uint32(data, "rtt_max_ms", LINKG_REALTIME_PROTECTION_MAX_RTT_MS);
    }

    if (ret != LINKG_JSON_OK)
    {
        cJSON_Delete(data);
        return ret == LINKG_JSON_ERR_MEMORY ? -ENOMEM : -EINVAL;
    }

    return _linkg_web_response_success(cmd, data, message, response);
}

/****************************** 请求处理 ******************************/

/**
 * @brief 获取STA当前链路切换策略配置。
 */
int _linkg_web_handler_switch_policy_get(const cJSON *param, char **response)
{
    linkg_config_t config;
    int            ret;

    (void)param;

    if (response == NULL)
    {
        return -EINVAL;
    }

    *response = NULL;

    ret = linkg_config_create_snapshot(&config);
    if (ret != 0)
    {
        return _linkg_web_response_error(LINKG_WEB_CMD_SWITCH_POLICY_GET, "获取当前配置失败", response);
    }

    if (!_linkg_web_switch_policy_sta(&config))
    {
        return _linkg_web_response_error(LINKG_WEB_CMD_SWITCH_POLICY_GET, "仅运行及保存角色均为STA时支持策略配置", response);
    }

    return _linkg_web_switch_policy_response(LINKG_WEB_CMD_SWITCH_POLICY_GET, &config.switch_policy, NULL, response);
}

/**
 * @brief 保存STA实时业务保护配置，不重启服务或修改发送计划。
 *
 * 由Web Dispatch持有配置写事务，SET必须显式提供两个保护参数。
 */
int _linkg_web_handler_switch_policy_set(const cJSON *param, char **response)
{
    linkg_config_t old_config;
    linkg_config_t new_config;
    const cJSON   *protection;
    const char    *error_message;
    char          *success_response;
    int            restore_ret;
    int            ret;

    if (response == NULL)
    {
        return -EINVAL;
    }

    *response = NULL;

    ret = linkg_config_create_snapshot(&old_config);
    if (ret != 0)
    {
        return _linkg_web_response_error(LINKG_WEB_CMD_SWITCH_POLICY_SET, "获取当前配置失败", response);
    }

    if (!_linkg_web_switch_policy_sta(&old_config))
    {
        return _linkg_web_response_error(LINKG_WEB_CMD_SWITCH_POLICY_SET, "仅运行及保存角色均为STA时支持策略配置", response);
    }

    new_config = old_config;
    protection = NULL;

    // SET不使用缺失字段的默认值，防止不完整请求覆盖用户配置。
    if (linkg_json_get_object(param, "realtime_protection", &protection) != LINKG_JSON_OK ||
        linkg_json_get_bool(protection, "enabled", &new_config.switch_policy.realtime_protection.enabled) != LINKG_JSON_OK ||
        linkg_json_get_uint32(protection, "rtt_threshold_ms", &new_config.switch_policy.realtime_protection.rtt_threshold_ms) != LINKG_JSON_OK ||
        linkg_switch_policy_config_validate(&new_config.switch_policy) != 0)
    {
        return _linkg_web_response_error(LINKG_WEB_CMD_SWITCH_POLICY_SET, "实时业务保护参数无效", response);
    }

    // 先构造完整成功响应，避免落盘后因JSON分配失败误报保存失败。
    success_response = NULL;
    ret = _linkg_web_switch_policy_response(LINKG_WEB_CMD_SWITCH_POLICY_SET, &new_config.switch_policy, "策略配置已保存", &success_response);
    if (ret != 0)
    {
        return ret;
    }

    ret = linkg_config_save(&new_config);
    if (ret != 0)
    {
        error_message = "保存策略配置失败";
        goto rollback;
    }

    ret = linkg_config_replace(&new_config);
    if (ret != 0)
    {
        error_message = "更新全局配置失败";
        goto rollback;
    }

    *response = success_response;

    return 0;

rollback:
    linkg_json_string_free(success_response);

    // 原子写可能在rename之后失败；恢复旧文件，失败的replace不改变内存。
    restore_ret = linkg_config_save(&old_config);
    if (restore_ret != 0)
    {
        LINKG_LOG_ERROR("WEB: switch policy save failed=%d, restore=%d", ret, restore_ret);
        return _linkg_web_response_error(LINKG_WEB_CMD_SWITCH_POLICY_SET, "策略配置更新失败，恢复原文件也失败", response);
    }

    return _linkg_web_response_error(LINKG_WEB_CMD_SWITCH_POLICY_SET, error_message, response);
}
