/**
 * @file at_handler_rf_test.c
 * @brief LinkG AT工厂射频测试指令处理
 * @author Dawn
 * @version 1.0.0
 * @date 2026-12-03
 */

#include "at_internal.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "linkg_config.h"
#include "linkg_diagnostic_submit.h"
#include "linkg_lifecycle.h"
#include "linkg_rf_test.h"

/****************************** 模块常量 ******************************/

#define LINKG_AT_RF_TEST_DEFAULT_DURATION_SEC 20U      // 默认测试时长
#define LINKG_AT_RF_TEST_MIN_DURATION_SEC     10U      // 最短测试时长
#define LINKG_AT_RF_TEST_MAX_DURATION_SEC     120U     // 最长测试时长
#define LINKG_AT_RF_TEST_RAT                  1U       // LTE
#define LINKG_AT_RF_TEST_BAND                 41U      // LTE B41
#define LINKG_AT_RF_TEST_BANDWIDTH_CODE       5U       // 20MHz
#define LINKG_AT_RF_TEST_FREQUENCY_KHZ        2593000U // 2593MHz

/****************************** 内部辅助 ******************************/

/**
 * @brief 严格解析射频测试时长，只接受十进制整数。
 */
static int _linkg_at_rf_test_parse_duration(const char *arguments, uint32_t *duration_sec)
{
    const char *cursor;
    uint32_t    value;

    if (arguments == NULL || arguments[0] == '\0' || duration_sec == NULL)
    {
        return -EINVAL;
    }

    value = 0U;
    for (cursor = arguments; *cursor != '\0'; cursor++)
    {
        if (*cursor < '0' || *cursor > '9')
        {
            return -EINVAL;
        }

        value = value * 10U + (uint32_t)(*cursor - '0');
        if (value > LINKG_AT_RF_TEST_MAX_DURATION_SEC)
        {
            return -ERANGE;
        }
    }

    if (value < LINKG_AT_RF_TEST_MIN_DURATION_SEC)
    {
        return -ERANGE;
    }

    *duration_sec = value;
    return 0;
}

/****************************** 请求处理 ******************************/

/**
 * @brief 使用固定工厂参数提交一次有限时长的LTE射频强发任务。
 */
int _linkg_at_handler_rf_test(const linkg_at_request_context_t *context, linkg_at_form_t form, const char *arguments, char *data, size_t data_size)
{
    linkg_rf_params_t params;
    uint32_t          duration_sec;
    uint32_t          job_id;
    int               length;
    int               ret;

    if (context == NULL || data == NULL || data_size == 0U)
    {
        return -EINVAL;
    }

    data[0] = '\0';

    if (form == LINKG_AT_FORM_EXEC)
    {
        if (arguments != NULL)
        {
            return -EINVAL;
        }

        duration_sec = LINKG_AT_RF_TEST_DEFAULT_DURATION_SEC;
    }
    else if (form == LINKG_AT_FORM_SET)
    {
        ret = _linkg_at_rf_test_parse_duration(arguments, &duration_sec);
        if (ret != 0)
        {
            return ret;
        }
    }
    else
    {
        return -EINVAL;
    }

    if (linkg_lifecycle_is_exit_requested() || linkg_config_import_pending())
    {
        return -ESHUTDOWN;
    }

    ret = linkg_diagnostic_submit_begin();
    if (ret != 0)
    {
        return ret;
    }

    ret = linkg_config_transaction_begin();
    if (ret != 0)
    {
        linkg_diagnostic_submit_end();
        return ret;
    }

    if (linkg_lifecycle_is_exit_requested() || linkg_config_import_pending())
    {
        ret = -ESHUTDOWN;
    }
    else if (linkg_diagnostic_is_busy())
    {
        ret = -EBUSY;
    }
    else
    {
        memset(&params, 0, sizeof(params));
        params.rat            = LINKG_AT_RF_TEST_RAT;
        params.band           = LINKG_AT_RF_TEST_BAND;
        params.bandwidth_code = LINKG_AT_RF_TEST_BANDWIDTH_CODE;
        params.frequency_khz  = LINKG_AT_RF_TEST_FREQUENCY_KHZ;
        params.duration_sec   = duration_sec;

        ret = linkg_rf_test_start(&params, &job_id);
    }

    if (ret == 0)
    {
        length = snprintf(data, data_size, "accepted,job_id=%" PRIu32 ",duration_sec=%" PRIu32,
                          job_id, duration_sec);
        if (length < 0 || (size_t)length >= data_size)
        {
            data[0] = '\0';
            (void)linkg_rf_test_cancel(job_id);
            ret = -ENOSPC;
        }
    }

    linkg_config_transaction_end();
    linkg_diagnostic_submit_end();

    return ret;
}
