/**
 * @file linkg_switch_policy_config.c
 * @brief LinkG链路切换策略配置处理实现
 * @author Dawn
 * @version 1.0.0
 * @date 2026-11-30
 */

#include "linkg_switch_policy_config.h"

#include <string.h>

#include "linkg_json.h"

#include "config_internal.h"

/****************************** 子配置处理 ******************************/

/**
 * @brief 解析实时业务保护配置。
 */
static int _switch_policy_realtime_protection_parse(const cJSON *node, linkg_realtime_protection_config_t *out)
{
    bool found;
    int  ret;

    if (node == NULL || out == NULL)
    {
        return CONFIG_ERR_PARAM;
    }

    if (!cJSON_IsObject(node))
    {
        return CONFIG_ERR_PARSE;
    }

    found = false;

    ret = linkg_json_try_get_bool(node, "enabled", &out->enabled, &found);
    if (ret != LINKG_JSON_OK)
    {
        return config_json_parse_error(ret);
    }

    found = false;

    ret = linkg_json_try_get_uint32(node, "rtt_threshold_ms", &out->rtt_threshold_ms, &found);
    if (ret != LINKG_JSON_OK)
    {
        return config_json_parse_error(ret);
    }

    return CONFIG_OK;
}

/**
 * @brief 将实时业务保护配置写入JSON对象。
 */
static int _switch_policy_realtime_protection_to_json(cJSON *parent, const linkg_realtime_protection_config_t *config)
{
    cJSON *object;
    int    ret;

    object = cJSON_CreateObject();
    if (object == NULL)
    {
        return CONFIG_ERR_MEMORY;
    }

    ret = linkg_json_add_bool(object, "enabled", config->enabled);
    if (ret == LINKG_JSON_OK)
    {
        ret = linkg_json_add_uint32(object, "rtt_threshold_ms", config->rtt_threshold_ms);
    }

    if (ret != LINKG_JSON_OK)
    {
        cJSON_Delete(object);
        return config_json_write_error(ret);
    }

    // 添加成功后JSON对象所有权转移给parent。
    ret = linkg_json_add_object(parent, "realtime_protection", object);
    if (ret != LINKG_JSON_OK)
    {
        cJSON_Delete(object);
        return config_json_write_error(ret);
    }

    return CONFIG_OK;
}

/****************************** 配置处理 ******************************/

/**
 * @brief 设置链路切换策略默认配置。
 */
void linkg_switch_policy_config_set_default(linkg_switch_policy_config_t *out)
{
    if (out == NULL)
    {
        return;
    }

    memset(out, 0, sizeof(*out));

    out->realtime_protection.enabled          = LINKG_REALTIME_PROTECTION_DEFAULT_ENABLED;
    out->realtime_protection.rtt_threshold_ms = LINKG_REALTIME_PROTECTION_DEFAULT_RTT_MS;
}

/**
 * @brief 校验链路切换策略配置。
 */
int linkg_switch_policy_config_validate(const linkg_switch_policy_config_t *config)
{
    if (config == NULL)
    {
        return CONFIG_ERR_PARAM;
    }

    if (!config_uint32_range_valid(config->realtime_protection.rtt_threshold_ms,
                                   LINKG_REALTIME_PROTECTION_MIN_RTT_MS,
                                   LINKG_REALTIME_PROTECTION_MAX_RTT_MS))
    {
        return CONFIG_ERR_VALIDATE;
    }

    return CONFIG_OK;
}

/**
 * @brief 解析链路切换策略配置，缺失字段使用默认值。
 */
int linkg_switch_policy_config_parse(const cJSON *node, linkg_switch_policy_config_t *out)
{
    linkg_switch_policy_config_t temp;
    const cJSON                 *child;
    bool                         found;
    int                          ret;

    if (node == NULL || out == NULL)
    {
        return CONFIG_ERR_PARAM;
    }

    if (!cJSON_IsObject(node))
    {
        return CONFIG_ERR_PARSE;
    }

    linkg_switch_policy_config_set_default(&temp);

    child = NULL;
    found = false;

    ret = linkg_json_try_get_object(node, "realtime_protection", &child, &found);
    if (ret != LINKG_JSON_OK)
    {
        return config_json_parse_error(ret);
    }

    if (found)
    {
        ret = _switch_policy_realtime_protection_parse(child, &temp.realtime_protection);
        if (ret != CONFIG_OK)
        {
            return ret;
        }
    }

    ret = linkg_switch_policy_config_validate(&temp);
    if (ret != CONFIG_OK)
    {
        return ret;
    }

    *out = temp;

    return CONFIG_OK;
}

/**
 * @brief 将链路切换策略配置转换为JSON对象。
 */
int linkg_switch_policy_config_to_json(cJSON *parent, const char *key, const linkg_switch_policy_config_t *config)
{
    cJSON *object;
    int    ret;

    if (parent == NULL || key == NULL || config == NULL)
    {
        return CONFIG_ERR_PARAM;
    }

    ret = linkg_switch_policy_config_validate(config);
    if (ret != CONFIG_OK)
    {
        return ret;
    }

    object = cJSON_CreateObject();
    if (object == NULL)
    {
        return CONFIG_ERR_MEMORY;
    }

    ret = _switch_policy_realtime_protection_to_json(object, &config->realtime_protection);
    if (ret != CONFIG_OK)
    {
        cJSON_Delete(object);
        return ret;
    }

    // 添加成功后JSON对象所有权转移给parent。
    ret = linkg_json_add_object(parent, key, object);
    if (ret != LINKG_JSON_OK)
    {
        cJSON_Delete(object);
        return config_json_write_error(ret);
    }

    return CONFIG_OK;
}
