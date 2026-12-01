/**
 * @file at_handler_apn.c
 * @brief LinkG AT APN配置指令处理
 * @author Dawn
 * @version 1.0.0
 * @date 2026-12-01
 */

#include "at_internal.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "linkg_cellular_config.h"
#include "linkg_config.h"
#include "linkg_log.h"

/****************************** 内部辅助 ******************************/

/**
 * @brief 解析一个双引号包围的参数。
 */
static int _linkg_at_apn_parse_quoted(const char **cursor, char *value, size_t value_size, bool allow_empty)
{
    const char *end;
    size_t      length;

    if (cursor == NULL || *cursor == NULL || value == NULL || value_size == 0U)
    {
        return -EINVAL;
    }

    if (**cursor != '"')
    {
        return -EINVAL;
    }

    (*cursor)++;
    end = strchr(*cursor, '"');
    if (end == NULL)
    {
        return -EINVAL;
    }

    length = (size_t)(end - *cursor);
    if ((!allow_empty && length == 0U) || length >= value_size)
    {
        return -EINVAL;
    }

    memcpy(value, *cursor, length);
    value[length] = '\0';
    *cursor = end + 1U;

    return 0;
}

/**
 * @brief 将运营商名称转换为配置枚举。
 */
static int _linkg_at_apn_operator_parse(const char *name, linkg_cellular_operator_t *operator_id)
{
    if (name == NULL || operator_id == NULL)
    {
        return -EINVAL;
    }

    if (strcasecmp(name, "mobile") == 0)
    {
        *operator_id = LINKG_CELLULAR_OPERATOR_MOBILE;
        return 0;
    }

    if (strcasecmp(name, "unicom") == 0)
    {
        *operator_id = LINKG_CELLULAR_OPERATOR_UNICOM;
        return 0;
    }

    if (strcasecmp(name, "telecom") == 0)
    {
        *operator_id = LINKG_CELLULAR_OPERATOR_TELECOM;
        return 0;
    }

    if (strcasecmp(name, "broadnet") == 0)
    {
        *operator_id = LINKG_CELLULAR_OPERATOR_BROADNET;
        return 0;
    }

    return -EINVAL;
}

/**
 * @brief 获取运营商配置名称。
 */
static const char *_linkg_at_apn_operator_name(linkg_cellular_operator_t operator_id)
{
    switch (operator_id)
    {
        case LINKG_CELLULAR_OPERATOR_MOBILE:
            return "mobile";

        case LINKG_CELLULAR_OPERATOR_UNICOM:
            return "unicom";

        case LINKG_CELLULAR_OPERATOR_TELECOM:
            return "telecom";

        case LINKG_CELLULAR_OPERATOR_BROADNET:
            return "broadnet";

        default:
            return NULL;
    }
}

/**
 * @brief 保存并替换全局配置，替换失败时恢复原持久配置。
 */
static int _linkg_at_apn_commit(const linkg_config_t *old_config, const linkg_config_t *new_config)
{
    int rollback_ret;
    int ret;

    ret = linkg_config_save(new_config);
    if (ret != 0)
    {
        return ret;
    }

    ret = linkg_config_replace(new_config);
    if (ret == 0)
    {
        return 0;
    }

    rollback_ret = linkg_config_save(old_config);
    if (rollback_ret != 0)
    {
        LINKG_LOG_ERROR("AT APN: configuration replace failed, rollback save failed, replace=%d rollback=%d",
                        ret,
                        rollback_ret);
        return -EIO;
    }

    return ret;
}

/**
 * @brief 格式化运营商动态APN列表。
 */
static int _linkg_at_apn_format_list(const linkg_cellular_config_t *config, linkg_cellular_operator_t operator_id, char *data, size_t data_size)
{
    const linkg_cellular_custom_apn_list_t *list;
    const char                            *operator_name;
    size_t                                 used;
    size_t                                 index;
    int                                    length;

    if (config == NULL || data == NULL || data_size == 0U)
    {
        return -EINVAL;
    }

    if ((unsigned int)operator_id >= (unsigned int)LINKG_CELLULAR_OPERATOR_COUNT)
    {
        return -EINVAL;
    }

    operator_name = _linkg_at_apn_operator_name(operator_id);
    if (operator_name == NULL)
    {
        return -EINVAL;
    }

    list = &config->custom_apns[operator_id];
    if (list->apn_count > LINKG_CELLULAR_CUSTOM_APN_COUNT_MAX)
    {
        return -EBADMSG;
    }

    length = snprintf(data,
                      data_size,
                      "operator=%s,count=%u,apns=",
                      operator_name,
                      (unsigned int)list->apn_count);
    if (length < 0 || (size_t)length >= data_size)
    {
        return -ENOSPC;
    }

    used = (size_t)length;

    for (index = 0U; index < (size_t)list->apn_count; index++)
    {
        if (memchr(list->apns[index], '\0', sizeof(list->apns[index])) == NULL)
        {
            return -EBADMSG;
        }

        length = snprintf(data + used,
                          data_size - used,
                          "%s%s",
                          index == 0U ? "" : ";",
                          list->apns[index]);
        if (length < 0 || (size_t)length >= data_size - used)
        {
            return -ENOSPC;
        }

        used += (size_t)length;
    }

    return 0;
}

/****************************** APN配置 ******************************/

/**
 * @brief 添加指定运营商的动态APN。
 */
static int _linkg_at_apn_add(const char *arguments, char *data, size_t data_size)
{
    linkg_config_t                    old_config;
    linkg_config_t                    new_config;
    linkg_cellular_custom_apn_list_t *list;
    linkg_cellular_operator_t         operator_id;
    const char                       *cursor;
    const char                       *operator_name;
    char                              operator_text[16];
    char                              apn[LINKG_CELLULAR_APN_MAX + 1U];
    size_t                            index;
    int                               length;
    int                               ret;

    cursor = arguments + sizeof("ADD,") - 1U;

    ret = _linkg_at_apn_parse_quoted(&cursor, operator_text, sizeof(operator_text), false);
    if (ret != 0 || *cursor != ',')
    {
        return -EINVAL;
    }

    cursor++;

    ret = _linkg_at_apn_parse_quoted(&cursor, apn, sizeof(apn), false);
    if (ret != 0 || *cursor != '\0')
    {
        return -EINVAL;
    }

    ret = _linkg_at_apn_operator_parse(operator_text, &operator_id);
    if (ret != 0)
    {
        return ret;
    }

    operator_name = _linkg_at_apn_operator_name(operator_id);
    if (operator_name == NULL)
    {
        return -EINVAL;
    }

    ret = linkg_config_transaction_begin();
    if (ret != 0)
    {
        return ret;
    }

    ret = linkg_config_create_snapshot(&old_config);
    if (ret != 0)
    {
        goto finish;
    }

    new_config = old_config;
    list = &new_config.links.cellular.custom_apns[operator_id];

    if (list->apn_count > LINKG_CELLULAR_CUSTOM_APN_COUNT_MAX)
    {
        ret = -EBADMSG;
        goto finish;
    }

    for (index = 0U; index < (size_t)list->apn_count; index++)
    {
        if (memchr(list->apns[index], '\0', sizeof(list->apns[index])) == NULL)
        {
            ret = -EBADMSG;
            goto finish;
        }

        if (strcasecmp(list->apns[index], apn) == 0)
        {
            length = snprintf(data,
                              data_size,
                              "operator=%s,apn=%s,status=EXISTS,restart_required=YES",
                              operator_name,
                              apn);
            ret = length < 0 || (size_t)length >= data_size ? -ENOSPC : 0;
            goto finish;
        }
    }

    if (list->apn_count >= LINKG_CELLULAR_CUSTOM_APN_COUNT_MAX)
    {
        ret = -ENOSPC;
        goto finish;
    }

    memcpy(list->apns[list->apn_count], apn, strlen(apn) + 1U);
    list->apn_count++;

    ret = linkg_cellular_config_validate(&new_config.links.cellular);
    if (ret != 0)
    {
        goto finish;
    }

    length = snprintf(data,
                      data_size,
                      "operator=%s,apn=%s,status=ADDED,restart_required=YES",
                      operator_name,
                      apn);
    if (length < 0 || (size_t)length >= data_size)
    {
        ret = -ENOSPC;
        goto finish;
    }

    ret = _linkg_at_apn_commit(&old_config, &new_config);

finish:
    linkg_config_transaction_end();

    return ret;
}

/**
 * @brief 设置用户指定APN，空字符串表示恢复自动选择。
 */
static int _linkg_at_apn_set(const char *arguments, char *data, size_t data_size)
{
    linkg_config_t old_config;
    linkg_config_t new_config;
    const char    *cursor;
    const char    *display_apn;
    char           apn[LINKG_CELLULAR_APN_MAX + 1U];
    int            length;
    int            ret;

    cursor = arguments + sizeof("SET,") - 1U;

    ret = _linkg_at_apn_parse_quoted(&cursor, apn, sizeof(apn), true);
    if (ret != 0 || *cursor != '\0')
    {
        return -EINVAL;
    }

    ret = linkg_config_transaction_begin();
    if (ret != 0)
    {
        return ret;
    }

    ret = linkg_config_create_snapshot(&old_config);
    if (ret != 0)
    {
        linkg_config_transaction_end();
        return ret;
    }

    new_config = old_config;

    if (strcasecmp(old_config.links.cellular.apn, apn) == 0)
    {
        display_apn = apn[0] == '\0' ? "AUTO" : old_config.links.cellular.apn;
        length = snprintf(data,
                          data_size,
                          "apn=%s,status=UNCHANGED,restart_required=YES",
                          display_apn);
        ret = length < 0 || (size_t)length >= data_size ? -ENOSPC : 0;
        linkg_config_transaction_end();
        return ret;
    }

    memcpy(new_config.links.cellular.apn, apn, strlen(apn) + 1U);

    ret = linkg_cellular_config_validate(&new_config.links.cellular);
    if (ret != 0)
    {
        linkg_config_transaction_end();
        return ret;
    }

    display_apn = apn[0] == '\0' ? "AUTO" : apn;
    length = snprintf(data,
                      data_size,
                      "apn=%s,status=SAVED,restart_required=YES",
                      display_apn);
    if (length < 0 || (size_t)length >= data_size)
    {
        linkg_config_transaction_end();
        return -ENOSPC;
    }

    ret = _linkg_at_apn_commit(&old_config, &new_config);
    linkg_config_transaction_end();

    return ret;
}

/****************************** 请求处理 ******************************/

/**
 * @brief 处理APN查询、列表查询及配置指令。
 */
int _linkg_at_handler_apn(const linkg_at_request_context_t *context, linkg_at_form_t form, const char *arguments, char *data, size_t data_size)
{
    linkg_config_t            config;
    linkg_cellular_operator_t operator_id;
    const char               *cursor;
    char                      operator_text[16];
    int                       ret;
    int                       length;

    (void)context;

    if (data == NULL || data_size == 0U)
    {
        return -EINVAL;
    }

    data[0] = '\0';

    switch (form)
    {
        case LINKG_AT_FORM_QUERY:
            if (arguments != NULL)
            {
                return -EINVAL;
            }

            ret = linkg_config_create_snapshot(&config);
            if (ret != 0)
            {
                return ret;
            }

            length = snprintf(data,
                              data_size,
                              "apn=%s",
                              config.links.cellular.apn[0] == '\0' ? "AUTO" : config.links.cellular.apn);
            return length < 0 || (size_t)length >= data_size ? -ENOSPC : 0;

        case LINKG_AT_FORM_TEST:
            if (arguments != NULL)
            {
                return -EINVAL;
            }

            if (data_size < sizeof("(ADD,\"operator\",\"apn\";SET,\"apn\";LIST,\"operator\")"))
            {
                return -ENOSPC;
            }

            memcpy(data,
                   "(ADD,\"operator\",\"apn\";SET,\"apn\";LIST,\"operator\")",
                   sizeof("(ADD,\"operator\",\"apn\";SET,\"apn\";LIST,\"operator\")"));
            return 0;

        case LINKG_AT_FORM_SET:
            if (arguments == NULL)
            {
                return -EINVAL;
            }

            if (strncasecmp(arguments, "ADD,", sizeof("ADD,") - 1U) == 0)
            {
                return _linkg_at_apn_add(arguments, data, data_size);
            }

            if (strncasecmp(arguments, "SET,", sizeof("SET,") - 1U) == 0)
            {
                return _linkg_at_apn_set(arguments, data, data_size);
            }

            if (strncasecmp(arguments, "LIST,", sizeof("LIST,") - 1U) == 0)
            {
                cursor = arguments + sizeof("LIST,") - 1U;

                ret = _linkg_at_apn_parse_quoted(&cursor, operator_text, sizeof(operator_text), false);
                if (ret != 0 || *cursor != '\0')
                {
                    return -EINVAL;
                }

                ret = _linkg_at_apn_operator_parse(operator_text, &operator_id);
                if (ret != 0)
                {
                    return ret;
                }

                ret = linkg_config_create_snapshot(&config);
                if (ret != 0)
                {
                    return ret;
                }

                return _linkg_at_apn_format_list(&config.links.cellular, operator_id, data, data_size);
            }

            return -EINVAL;

        default:
            return -EINVAL;
    }
}
