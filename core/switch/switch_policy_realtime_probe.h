/**
 * @file switch_policy_realtime_probe.h
 * @brief LinkG实时保护附加Probe内部接口
 */

#ifndef SWITCH_POLICY_REALTIME_PROBE_H
#define SWITCH_POLICY_REALTIME_PROBE_H

#include <stdint.h>

/****************************** 探测状态 ******************************/

#define LINKG_SWITCH_REALTIME_PROBE_PERIOD_US  250000ULL // 最短提交间隔
#define LINKG_SWITCH_REALTIME_PROBE_TIMEOUT_MS 200U      // 固定网络响应超时
#define LINKG_SWITCH_REALTIME_PROBE_ACK_AGE_US 1000000ULL // 最近合格ACK最大年龄

typedef enum
{
    LINKG_SWITCH_REALTIME_PROBE_NONE = 0, // 本轮无有效网络终态
    LINKG_SWITCH_REALTIME_PROBE_GOOD,     // RTT低于保护阈值
    LINKG_SWITCH_REALTIME_PROBE_BAD       // RTT超限或确认网络超时
} linkg_switch_realtime_probe_result_t;

typedef struct
{
    uint64_t handle;         // 当前在途Probe句柄
    uint64_t last_submit_us; // 最近提交时间
    uint64_t last_good_us;   // 最近合格ACK时间，异常终态清零
} linkg_switch_realtime_probe_t;

/****************************** 探测接口 ******************************/

void linkg_switch_realtime_probe_reset(linkg_switch_realtime_probe_t *probe);
linkg_switch_realtime_probe_result_t linkg_switch_realtime_probe_process(linkg_switch_realtime_probe_t *probe, uint8_t peer_node_id, uint32_t wifi_link_id, uint32_t threshold_us, uint64_t started_us, uint64_t deadline_us, uint64_t now_us);

#endif
