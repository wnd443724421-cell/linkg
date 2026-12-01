/**
 * @file at_handler_cellular.c
 * @brief LinkG AT Cellular生命周期指令处理
 * @author Dawn
 * @version 1.0.0
 * @date 2026-12-01
 */

#include "at_internal.h"

#include <errno.h>
#include <string.h>
#include <strings.h>

#include "linkg_config.h"
#include "linkg_network.h"

/****************************** 请求处理 ******************************/

/**
 * @brief 处理Cellular异步重启指令。
 */
int _linkg_at_handler_cellular(const linkg_at_request_context_t *context, linkg_at_form_t form, const char *arguments, char *data, size_t data_size)
{
    linkg_config_t config;
    int            ret;

    (void)context;

    if (data == NULL || data_size == 0U)
    {
        return -EINVAL;
    }

    data[0] = '\0';

    if (form == LINKG_AT_FORM_TEST)
    {
        if (arguments != NULL)
        {
            return -EINVAL;
        }

        if (data_size < sizeof("(RESTART)"))
        {
            return -ENOSPC;
        }

        memcpy(data, "(RESTART)", sizeof("(RESTART)"));
        return 0;
    }

    if (form != LINKG_AT_FORM_SET || arguments == NULL || strcasecmp(arguments, "RESTART") != 0)
    {
        return -EINVAL;
    }

    if (data_size < sizeof("restart=accepted"))
    {
        return -ENOSPC;
    }

    ret = linkg_config_transaction_begin();
    if (ret != 0)
    {
        return ret;
    }

    ret = linkg_config_create_snapshot(&config);
    if (ret != 0)
    {
        goto finish;
    }

    if (!config.links.cellular.enabled)
    {
        ret = -ENETDOWN;
        goto finish;
    }

    // 先准备成功响应，再提交异步重启请求，避免提交后响应构造失败。
    memcpy(data, "restart=accepted", sizeof("restart=accepted"));

    // Cellular Owner重新初始化时会读取最新全局配置，不在此处更新Network配置副本。
    ret = linkg_network_restart_cellular();

finish:
    linkg_config_transaction_end();

    return ret;
}
