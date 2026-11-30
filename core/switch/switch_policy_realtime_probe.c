/**
 * @file switch_policy_realtime_probe.c
 * @brief LinkG实时保护附加Probe非阻塞采集
 * @author Dawn
 * @version 1.0.0
 * @date 2026-11-30
 */

#include "switch_policy_realtime_probe.h"

#include <string.h>

#include "linkg_path_probe.h"

/****************************** 模块常量 ******************************/

#define LINKG_SWITCH_REALTIME_PROBE_PENDING_MAX_US 500000ULL // 本地请求最长等待

/****************************** 探测接口 ******************************/

/**
 * @brief 释放本调用方持有的句柄及质量历史。
 */
void linkg_switch_realtime_probe_reset(linkg_switch_realtime_probe_t *probe)
{
    if (probe->handle != 0U)
    {
        (void)linkg_path_probe_async_cancel(probe->handle);
    }

    memset(probe, 0, sizeof(*probe));
}

/**
 * @brief 消费一次REALTIME网络终态；无在途请求且窗口允许时提交下一包。
 *
 * 调用方负责绑定Peer/Generation/Link/Plan和阈值，身份变化必须reset。
 * 只消费真实网络终态，PENDING和本地错误不作为网络异常。
 */
linkg_switch_realtime_probe_result_t linkg_switch_realtime_probe_process(linkg_switch_realtime_probe_t *probe, uint8_t peer_node_id, uint32_t wifi_link_id, uint32_t threshold_us, uint64_t started_us, uint64_t deadline_us, uint64_t now_us)
{
    linkg_path_probe_async_result_t     result;
    linkg_switch_realtime_probe_result_t evidence;
    uint64_t                            reference_us;
    uint64_t                            handle;
    int                                 ret;

    evidence = LINKG_SWITCH_REALTIME_PROBE_NONE;

    if (threshold_us == 0U || now_us < started_us)
    {
        linkg_switch_realtime_probe_reset(probe);
        return evidence;
    }

    if (probe->handle != 0U)
    {
        memset(&result, 0, sizeof(result));
        ret = linkg_path_probe_async_poll(probe->handle, &result);

        if (ret != 0)
        {
            (void)linkg_path_probe_async_cancel(probe->handle);
            probe->handle       = 0U;
            probe->last_good_us = 0U;
        }
        else if (result.state != LINKG_PATH_PROBE_ASYNC_PENDING)
        {
            // poll已消费终态，不能再次使用同一个结果。
            probe->handle       = 0U;
            probe->last_good_us = 0U;

            if (result.traffic_class == LINKG_TRANSPORT_CLASS_REALTIME &&
                result.sent_us != 0U && result.sent_us >= started_us &&
                result.sent_us >= probe->last_submit_us && result.sent_us <= now_us &&
                result.completed_us >= result.sent_us && result.completed_us <= now_us)
            {
                if (result.state == LINKG_PATH_PROBE_ASYNC_ACK &&
                    result.completed_us <= deadline_us &&
                    result.rtt_us <= result.completed_us - result.sent_us &&
                    result.rtt_us <= LINKG_SWITCH_REALTIME_PROBE_TIMEOUT_MS * 1000U)
                {
                    if (result.rtt_us >= threshold_us)
                    {
                        evidence = LINKG_SWITCH_REALTIME_PROBE_BAD;
                    }
                    else
                    {
                        evidence            = LINKG_SWITCH_REALTIME_PROBE_GOOD;
                        probe->last_good_us = result.completed_us;
                    }
                }
                else if (result.state == LINKG_PATH_PROBE_ASYNC_TIMEOUT &&
                         result.completed_us - result.sent_us >= LINKG_SWITCH_REALTIME_PROBE_TIMEOUT_MS * 1000ULL &&
                         result.sent_us <= deadline_us &&
                         deadline_us - result.sent_us >= LINKG_SWITCH_REALTIME_PROBE_TIMEOUT_MS * 1000ULL)
                {
                    evidence = LINKG_SWITCH_REALTIME_PROBE_BAD;
                }
            }
        }
        else
        {
            reference_us = result.sent_us != 0U && result.sent_us <= now_us ? result.sent_us : probe->last_submit_us;
            if (reference_us != 0U && reference_us <= now_us &&
                now_us - reference_us >= LINKG_SWITCH_REALTIME_PROBE_PENDING_MAX_US)
            {
                (void)linkg_path_probe_async_cancel(probe->handle);
                probe->handle       = 0U;
                probe->last_good_us = 0U;
            }
        }
    }

    if (probe->handle == 0U && now_us < deadline_us &&
        deadline_us - now_us > LINKG_SWITCH_REALTIME_PROBE_TIMEOUT_MS * 1000ULL &&
        (probe->last_submit_us == 0U ||
         (now_us >= probe->last_submit_us && now_us - probe->last_submit_us >= LINKG_SWITCH_REALTIME_PROBE_PERIOD_US)))
    {
        handle = 0U;
        ret = linkg_path_probe_async_submit(peer_node_id, wifi_link_id, LINKG_TRANSPORT_CLASS_REALTIME,
                                           LINKG_SWITCH_REALTIME_PROBE_TIMEOUT_MS, &handle);
        if (ret == 0)
        {
            probe->handle         = handle;
            probe->last_submit_us = now_us;
        }
    }

    return evidence;
}
