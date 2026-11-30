/**
 * @file test_switch_verify.c
 * @brief Switch双链路质量验证状态机测试
 * @author Dawn
 * @version 1.0.0
 * @date 2026-11-02
 */

#include "test_assert.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "linkg_link.h"
#include "linkg_path_probe.h"
#include "switch_policy_event.h"
#include "switch_policy_verify.h"

static uint32_t g_probe_submit_calls;
static uint32_t g_probe_cancel_calls;
static uint64_t g_next_probe_handle;
static bool g_probe_result_ready;
static linkg_path_probe_async_result_t g_probe_result;

int linkg_path_probe_async_submit(uint8_t peer_node_id,
                                  uint32_t wifi_link_id,
                                  linkg_transport_class_t traffic_class,
                                  uint32_t response_timeout_ms,
                                  uint64_t *handle)
{
    if (peer_node_id == 0U || wifi_link_id == LINKG_LINK_ID_INVALID ||
        traffic_class >= LINKG_TRANSPORT_CLASS_COUNT || response_timeout_ms == 0U || handle == NULL)
    {
        return -EINVAL;
    }

    g_probe_submit_calls++;
    g_next_probe_handle++;
    *handle = g_next_probe_handle;
    return 0;
}

int linkg_path_probe_async_poll(uint64_t handle, linkg_path_probe_async_result_t *result)
{
    if (handle == 0U || result == NULL)
    {
        return -EINVAL;
    }

    memset(result, 0, sizeof(*result));
    result->state = LINKG_PATH_PROBE_ASYNC_PENDING;

    if (g_probe_result_ready)
    {
        *result = g_probe_result;
        g_probe_result_ready = false;
    }

    return 0;
}

int linkg_path_probe_async_cancel(uint64_t handle)
{
    if (handle == 0U)
    {
        return -EINVAL;
    }

    g_probe_cancel_calls++;
    return 0;
}

static linkg_switch_observation_t usable_observation(uint8_t peer_node_id, uint64_t collected_us)
{
    linkg_switch_observation_t observation;

    memset(&observation, 0, sizeof(observation));
    observation.valid            = true;
    observation.peer_node_id     = peer_node_id;
    observation.collected_us     = collected_us;
    observation.wifi.state       = LINKG_SWITCH_OBSERVATION_USABLE;
    observation.wifi.link_id     = 10U;
    observation.cellular.state   = LINKG_SWITCH_OBSERVATION_USABLE;
    observation.cellular.link_id = 20U;
    return observation;
}

static linkg_switch_policy_verify_begin_params_t loss_params(linkg_switch_observation_t *observation,
                                                              uint64_t now_us)
{
    linkg_switch_policy_verify_begin_params_t params;

    memset(&params, 0, sizeof(params));
    params.peer_node_id    = observation->peer_node_id;
    params.peer_generation = 7U;
    params.class_mask      = LINKG_SWITCH_POLICY_CLASS_MASK_ALL;
    params.reason          = LINKG_SWITCH_POLICY_REASON_LOSS;
    params.recovery_reason = LINKG_SWITCH_POLICY_MIGRATION_NONE;
    params.observation     = observation;
    params.now_us          = now_us;
    params.operation_ids[LINKG_TRANSPORT_CLASS_REALTIME] = 101U;
    params.operation_ids[LINKG_TRANSPORT_CLASS_VIDEO]    = 102U;
    params.operation_ids[LINKG_TRANSPORT_CLASS_DATA]     = 103U;
    return params;
}

static void test_duration_and_begin_validation(void)
{
    linkg_switch_observation_t                observation;
    linkg_switch_policy_verify_begin_params_t params;
    linkg_switch_policy_verify_runtime_t      runtime;
    uint64_t                                  now_us;

    TEST_CHECK_EQ(linkg_switch_policy_verify_duration_us(LINKG_SWITCH_POLICY_REASON_LOSS,
                                                         LINKG_SWITCH_POLICY_MIGRATION_NONE),
                  LINKG_SWITCH_POLICY_VERIFY_LOSS_DURATION_US);
    TEST_CHECK_EQ(linkg_switch_policy_verify_duration_us(LINKG_SWITCH_POLICY_REASON_RECOVERY,
                                                         LINKG_SWITCH_POLICY_MIGRATION_LOAD),
                  LINKG_SWITCH_POLICY_VERIFY_LOAD_DURATION_US);

    now_us      = 10000000U;
    observation = usable_observation(2U, now_us - 100U);
    params      = loss_params(&observation, now_us);
    memset(&runtime, 0, sizeof(runtime));

    TEST_CHECK_EQ(linkg_switch_policy_verify_begin(NULL, &params), -EINVAL);
    params.peer_node_id = 0U;
    TEST_CHECK_EQ(linkg_switch_policy_verify_begin(&runtime, &params), -EINVAL);
    params.peer_node_id = observation.peer_node_id;
    params.class_mask   = 0U;
    TEST_CHECK_EQ(linkg_switch_policy_verify_begin(&runtime, &params), -EINVAL);
    params.class_mask = LINKG_SWITCH_POLICY_CLASS_MASK_ALL;
    params.operation_ids[LINKG_TRANSPORT_CLASS_VIDEO] = params.operation_ids[LINKG_TRANSPORT_CLASS_REALTIME];
    TEST_CHECK_EQ(linkg_switch_policy_verify_begin(&runtime, &params), -EINVAL);
    params.operation_ids[LINKG_TRANSPORT_CLASS_VIDEO] = 102U;

    observation.collected_us = now_us - LINKG_SWITCH_POLICY_VERIFY_OBSERVATION_MAX_AGE_US - 1U;
    TEST_CHECK_EQ(linkg_switch_policy_verify_begin(&runtime, &params), -EINVAL);
    observation.collected_us = now_us - 100U;
    observation.cellular.state = LINKG_SWITCH_OBSERVATION_UNUSABLE;
    TEST_CHECK_EQ(linkg_switch_policy_verify_begin(&runtime, &params), -EINVAL);
    observation.cellular.state = LINKG_SWITCH_OBSERVATION_USABLE;

    TEST_CHECK_EQ(linkg_switch_policy_verify_begin(&runtime, &params), 0);
    TEST_CHECK(runtime.active);
    TEST_CHECK_EQ(runtime.operation_id, 101U);
    TEST_CHECK_EQ(runtime.deadline_us, now_us + LINKG_SWITCH_POLICY_VERIFY_LOSS_DURATION_US);
    TEST_CHECK_EQ(runtime.wifi_loss_score, LINKG_SWITCH_POLICY_VERIFY_ENTER_SCORE);
    TEST_CHECK_EQ(linkg_switch_policy_verify_begin(&runtime, &params), -EBUSY);
    linkg_switch_policy_verify_reset(&runtime);
    TEST_CHECK(!runtime.active);
}

static void test_early_failure_and_stable_result(void)
{
    linkg_switch_observation_t                  observation;
    linkg_switch_policy_verify_begin_params_t   begin;
    linkg_switch_policy_verify_process_output_t output;
    linkg_switch_policy_verify_process_params_t process;
    linkg_switch_policy_verify_runtime_t        runtime;
    uint64_t                                    now_us;

    now_us      = 20000000U;
    observation = usable_observation(3U, now_us - 10U);
    begin       = loss_params(&observation, now_us);
    begin.peer_node_id = observation.peer_node_id;
    memset(&runtime, 0, sizeof(runtime));
    TEST_CHECK_EQ(linkg_switch_policy_verify_begin(&runtime, &begin), 0);

    memset(&process, 0, sizeof(process));
    process.observation = &observation;
    process.now_us      = now_us + 100U;
    process.activity_valid = true;
    process.active_class_mask = LINKG_SWITCH_POLICY_CLASS_MASK_ALL;
    TEST_CHECK_EQ(linkg_switch_policy_verify_process(&runtime, &process, &output), 0);
    TEST_CHECK(!output.event_ready);

    observation.collected_us   = process.now_us;
    observation.wifi.state     = LINKG_SWITCH_OBSERVATION_UNUSABLE;
    observation.cellular.state = LINKG_SWITCH_OBSERVATION_USABLE;
    TEST_CHECK_EQ(linkg_switch_policy_verify_process(&runtime, &process, &output), 0);
    TEST_CHECK(output.event_ready);
    TEST_CHECK_EQ(output.event.type, LINKG_SWITCH_POLICY_EVENT_VERIFY_DONE);
    TEST_CHECK_EQ(output.event.payload.verify_done.result, LINKG_SWITCH_POLICY_VERIFY_CELLULAR);
    TEST_CHECK_EQ(output.event.payload.verify_done.cellular_target_mask, LINKG_SWITCH_POLICY_CLASS_MASK_ALL);
    TEST_CHECK_EQ(output.event.payload.verify_done.wifi_target_mask, 0U);

    observation.wifi.state = LINKG_SWITCH_OBSERVATION_USABLE;
    TEST_CHECK_EQ(linkg_switch_policy_verify_process(&runtime, &process, &output), 0);
    TEST_CHECK(output.event_ready);
    TEST_CHECK_EQ(output.event.payload.verify_done.result, LINKG_SWITCH_POLICY_VERIFY_CELLULAR);
    TEST_CHECK_EQ(output.event.occurred_us, now_us + 100U);
}

static void test_recovery_load_probe_lifecycle(void)
{
    linkg_switch_observation_t                observation;
    linkg_switch_policy_verify_begin_params_t params;
    linkg_switch_policy_verify_runtime_t      runtime;
    uint32_t                                  mask;
    uint64_t                                  now_us;

    g_probe_submit_calls = 0U;
    g_probe_cancel_calls = 0U;
    g_next_probe_handle  = 1000U;
    now_us               = 30000000U;
    observation          = usable_observation(4U, now_us - 10U);
    memset(&params, 0, sizeof(params));
    memset(&runtime, 0, sizeof(runtime));

    mask = LINKG_SWITCH_POLICY_CLASS_BIT(LINKG_TRANSPORT_CLASS_REALTIME) |
           LINKG_SWITCH_POLICY_CLASS_BIT(LINKG_TRANSPORT_CLASS_VIDEO);
    params.peer_node_id    = observation.peer_node_id;
    params.peer_generation = 9U;
    params.operation_ids[LINKG_TRANSPORT_CLASS_REALTIME] = 201U;
    params.operation_ids[LINKG_TRANSPORT_CLASS_VIDEO]    = 202U;
    params.class_mask      = mask;
    params.reason          = LINKG_SWITCH_POLICY_REASON_RECOVERY;
    params.recovery_reason = LINKG_SWITCH_POLICY_MIGRATION_LOAD;
    params.observation     = &observation;
    params.now_us          = now_us;

    TEST_CHECK_EQ(linkg_switch_policy_verify_begin(&runtime, &params), 0);
    TEST_CHECK_EQ(runtime.deadline_us, now_us + LINKG_SWITCH_POLICY_VERIFY_LOAD_DURATION_US);
    TEST_CHECK_EQ(runtime.wifi_load_score[LINKG_TRANSPORT_CLASS_REALTIME], LINKG_SWITCH_POLICY_VERIFY_ENTER_SCORE);
    TEST_CHECK_EQ(runtime.wifi_load_score[LINKG_TRANSPORT_CLASS_VIDEO], LINKG_SWITCH_POLICY_VERIFY_ENTER_SCORE);
    TEST_CHECK_EQ(runtime.wifi_load_score[LINKG_TRANSPORT_CLASS_DATA], 0U);
    TEST_CHECK_EQ(g_probe_submit_calls, 2U);
    TEST_CHECK(runtime.wifi_load_probe_handle[LINKG_TRANSPORT_CLASS_REALTIME] != 0U);
    TEST_CHECK(runtime.wifi_load_probe_handle[LINKG_TRANSPORT_CLASS_VIDEO] != 0U);

    linkg_switch_policy_verify_reset(&runtime);
    TEST_CHECK_EQ(g_probe_cancel_calls, 2U);
    TEST_CHECK(!runtime.active);
    TEST_CHECK_EQ(runtime.result, LINKG_SWITCH_POLICY_VERIFY_NONE);
}

/**
 * @brief 检查LOAD恢复提前退出及原有截止判决。
 */
static void test_recovery_load_early_decision(void)
{
    linkg_switch_observation_t                  observation;
    linkg_switch_policy_verify_begin_params_t   begin;
    linkg_switch_policy_verify_process_params_t process;
    linkg_switch_policy_verify_process_output_t output;
    linkg_switch_policy_verify_runtime_t        runtime;
    uint32_t                                    index;
    uint64_t                                    now_us;

    // 分别验证9分继续、10分失败、OVF失败、样本不足、提前成功及截止判决。
    for (index = 0U; index < 10U; index++)
    {
        now_us      = 40000000ULL + (uint64_t)index * 10000000ULL;
        observation = usable_observation(5U, now_us - 10U);
        begin       = loss_params(&observation, now_us);
        begin.class_mask      = LINKG_SWITCH_POLICY_CLASS_BIT(LINKG_TRANSPORT_CLASS_VIDEO);
        begin.operation_ids[LINKG_TRANSPORT_CLASS_REALTIME] = LINKG_SWITCH_POLICY_OPERATION_ID_INVALID;
        begin.operation_ids[LINKG_TRANSPORT_CLASS_DATA]     = LINKG_SWITCH_POLICY_OPERATION_ID_INVALID;
        begin.reason          = LINKG_SWITCH_POLICY_REASON_RECOVERY;
        begin.recovery_reason = LINKG_SWITCH_POLICY_MIGRATION_LOAD;

        memset(&runtime, 0, sizeof(runtime));
        memset(&process, 0, sizeof(process));

        TEST_CHECK_EQ(linkg_switch_policy_verify_begin(&runtime, &begin), 0);
        process.now_us         = index >= 8U ? runtime.deadline_us : now_us + 2500000ULL;
        process.observation    = &observation;
        process.activity_valid = true;
        observation.collected_us = process.now_us;

        // 构造已经累计的合法证据；本轮Mock Probe保持PENDING，不增加积分。
        runtime.class_activity_valid = true;
        runtime.wifi_hcc[LINKG_SWITCH_POLICY_VERIFY_UPLINK].initialized     = true;
        runtime.wifi_hcc[LINKG_SWITCH_POLICY_VERIFY_DOWNLINK].initialized   = true;
        runtime.wifi_hcc[LINKG_SWITCH_POLICY_VERIFY_UPLINK].last_updated_us = process.now_us;
        runtime.wifi_hcc[LINKG_SWITCH_POLICY_VERIFY_DOWNLINK].last_updated_us = process.now_us;
        runtime.wifi_load_probe_count[LINKG_TRANSPORT_CLASS_VIDEO]       = 10U;
        runtime.wifi_load_probe_ack_count[LINKG_TRANSPORT_CLASS_VIDEO]   = 10U;
        runtime.wifi_load_probe_last_ack_us[LINKG_TRANSPORT_CLASS_VIDEO] = process.now_us;
        runtime.wifi_load_score[LINKG_TRANSPORT_CLASS_VIDEO]            = 0U;

        switch (index)
        {
            case 0U:
                runtime.wifi_load_score[LINKG_TRANSPORT_CLASS_VIDEO] = 9U;
                break;
            case 1U:
                runtime.wifi_load_score[LINKG_TRANSPORT_CLASS_VIDEO] = 10U;
                break;
            case 2U:
                runtime.wifi.queue_overflow = true;
                break;
            case 3U:
                runtime.wifi_global_load[LINKG_SWITCH_POLICY_VERIFY_DOWNLINK].overflow_seen = true;
                break;
            case 4U:
                runtime.wifi_load_probe_count[LINKG_TRANSPORT_CLASS_VIDEO] = 9U;
                runtime.wifi_load_probe_ack_count[LINKG_TRANSPORT_CLASS_VIDEO] = 9U;
                break;
            case 5U:
                runtime.wifi_load_score[LINKG_TRANSPORT_CLASS_VIDEO] = 1U;
                break;
            case 6U:
                runtime.wifi_load_probe_invalid_mask = begin.class_mask;
                break;
            case 7U:
                break;
            case 8U:
                runtime.wifi_load_score[LINKG_TRANSPORT_CLASS_VIDEO] = 2U;
                break;
            default:
                runtime.wifi_load_score[LINKG_TRANSPORT_CLASS_VIDEO] = 3U;
                break;
        }

        TEST_CHECK_EQ(linkg_switch_policy_verify_process(&runtime, &process, &output), 0);

        if (index == 0U || index == 4U || index == 5U || index == 6U)
        {
            TEST_CHECK(!output.event_ready);
        }
        else
        {
            TEST_CHECK(output.event_ready);
            TEST_CHECK_EQ(output.event.payload.verify_done.result,
                          index == 7U || index == 8U ? LINKG_SWITCH_POLICY_VERIFY_WIFI : LINKG_SWITCH_POLICY_VERIFY_CELLULAR);
            TEST_CHECK_EQ(runtime.wifi_load_probe_handle[LINKG_TRANSPORT_CLASS_VIDEO], 0U);
        }

        linkg_switch_policy_verify_reset(&runtime);
    }
}

/**
 * @brief 验证REALTIME LOSS恢复使用截止窗口内的RTT证据。
 *
 * 直接构造已归零的无线积分，独立检查Probe采样及截止判决。
 */
static void test_recovery_realtime_loss_probe_window(void)
{
    linkg_switch_observation_t                   observation;
    linkg_switch_policy_verify_begin_params_t    begin;
    linkg_switch_policy_verify_process_params_t  process;
    linkg_switch_policy_verify_process_output_t  output;
    linkg_switch_policy_verify_runtime_t         runtime;
    linkg_switch_probe_observation_t            *wifi_probe;
    linkg_switch_probe_observation_t            *cellular_probe;
    uint32_t                                     index;
    uint64_t                                     now_us;
    uint64_t                                     last_probe_us;

    // 分别验证截止后新快照、最新RTT超限、平均RTT超限、不可达、缺失、过期及Link变化。
    for (index = 0U; index < 9U; index++)
    {
        now_us      = 150000000ULL + (uint64_t)index * 10000000ULL;
        observation = usable_observation(6U, now_us - 10U);
        begin       = loss_params(&observation, now_us);

        begin.class_mask      = LINKG_SWITCH_POLICY_CLASS_BIT(LINKG_TRANSPORT_CLASS_REALTIME);
        begin.reason          = LINKG_SWITCH_POLICY_REASON_RECOVERY;
        begin.recovery_reason = LINKG_SWITCH_POLICY_MIGRATION_LOSS;
        begin.operation_ids[LINKG_TRANSPORT_CLASS_VIDEO] = LINKG_SWITCH_POLICY_OPERATION_ID_INVALID;
        begin.operation_ids[LINKG_TRANSPORT_CLASS_DATA]  = LINKG_SWITCH_POLICY_OPERATION_ID_INVALID;

        memset(&runtime, 0, sizeof(runtime));
        memset(&process, 0, sizeof(process));

        TEST_CHECK_EQ(linkg_switch_policy_verify_begin(&runtime, &begin), 0);

        process.observation       = &observation;
        process.activity_valid    = true;
        process.active_class_mask = begin.class_mask;

        wifi_probe     = &observation.wifi.probe[LINKG_TRANSPORT_CLASS_REALTIME];
        cellular_probe = &observation.cellular.probe[LINKG_TRANSPORT_CLASS_REALTIME];

        // 第一份窗内样本用于累计平均RTT。
        process.now_us           = runtime.deadline_us - 2000000ULL;
        observation.collected_us = process.now_us;

        wifi_probe->valid      = index != 4U;
        wifi_probe->reachable  = true;
        wifi_probe->rtt_us     = index == 2U ? 80000U : 20000U;
        wifi_probe->updated_us = process.now_us;

        cellular_probe->valid      = true;
        cellular_probe->reachable  = true;
        cellular_probe->rtt_us     = 80000U;
        cellular_probe->updated_us = process.now_us;

        TEST_CHECK_EQ(linkg_switch_policy_verify_process(&runtime, &process, &output), 0);
        TEST_CHECK(!output.event_ready);

        // 第二份窗内样本确定最新RTT；过期场景不刷新Wi-Fi样本。
        process.now_us           = runtime.deadline_us - 250000ULL;
        observation.collected_us = process.now_us;
        cellular_probe->updated_us = process.now_us;

        if (index != 5U)
        {
            wifi_probe->updated_us = process.now_us;
            wifi_probe->rtt_us     = index == 1U ? 50000U : 20000U;
            wifi_probe->reachable  = index != 3U;
        }

        TEST_CHECK_EQ(linkg_switch_policy_verify_process(&runtime, &process, &output), 0);
        TEST_CHECK(!output.event_ready);

        // 无线积分在本用例中直接置零，避免Wire评分掩盖截止边界问题。
        runtime.wifi_loss_score = 0U;
        last_probe_us = runtime.wifi_last_probe_us[LINKG_TRANSPORT_CLASS_REALTIME];

        if (index == 0U || index == 7U)
        {
            TEST_CHECK_EQ(runtime.wifi_last_rtt_us[LINKG_TRANSPORT_CLASS_REALTIME], 20000U);
        }

        process.now_us           = runtime.deadline_us + 1000ULL;
        observation.collected_us = process.now_us;

        // 最新快照可能覆盖旧Probe，但截止后的结果不得污染本轮质量证据。
        if (index != 7U)
        {
            wifi_probe->valid      = true;
            wifi_probe->reachable  = true;
            wifi_probe->rtt_us     = index == 8U ? 100000U : 15000U;
            wifi_probe->updated_us = process.now_us;
        }

        if (index == 6U)
        {
            observation.wifi.link_id++;
        }

        TEST_CHECK_EQ(linkg_switch_policy_verify_process(&runtime, &process, &output), 0);
        TEST_CHECK(output.event_ready);
        TEST_CHECK_EQ(runtime.wifi_last_probe_us[LINKG_TRANSPORT_CLASS_REALTIME], last_probe_us);

        if (index == 0U || index == 7U || index == 8U)
        {
            TEST_CHECK_EQ(output.event.payload.verify_done.result, LINKG_SWITCH_POLICY_VERIFY_WIFI);
            TEST_CHECK_EQ(output.event.payload.verify_done.wifi_target_mask, begin.class_mask);
        }
        else if (index == 6U)
        {
            TEST_CHECK_EQ(output.event.payload.verify_done.result, LINKG_SWITCH_POLICY_VERIFY_INCONCLUSIVE);
        }
        else
        {
            TEST_CHECK_EQ(output.event.payload.verify_done.result, LINKG_SWITCH_POLICY_VERIFY_CELLULAR);
            TEST_CHECK_EQ(output.event.payload.verify_done.cellular_target_mask, begin.class_mask);
        }

        linkg_switch_policy_verify_reset(&runtime);
    }
}

/**
 * @brief 验证低PPS补充通道的真实采样、连续ACK及生命周期。
 */
static void test_recovery_realtime_loss_low_pps(void)
{
    linkg_switch_observation_t                   observation;
    linkg_switch_policy_verify_begin_params_t    begin;
    linkg_switch_policy_verify_process_params_t  process;
    linkg_switch_policy_verify_process_output_t  output;
    linkg_switch_policy_verify_runtime_t         runtime;
    uint64_t                                     now_us;
    uint64_t                                     sample_us;
    uint32_t                                     scenario;
    uint32_t                                     round;
    uint32_t                                     class_index;
    uint32_t                                     cancel_calls;

    class_index = LINKG_TRANSPORT_CLASS_REALTIME;

    for (scenario = 0U; scenario < 17U; scenario++)
    {
        now_us      = 300000000ULL + (uint64_t)scenario * 10000000ULL;
        observation = usable_observation(6U, now_us - 10U);
        begin       = loss_params(&observation, now_us);
        begin.class_mask      = LINKG_SWITCH_POLICY_CLASS_BIT(class_index);
        begin.reason          = LINKG_SWITCH_POLICY_REASON_RECOVERY;
        begin.recovery_reason = LINKG_SWITCH_POLICY_MIGRATION_LOSS;
        begin.operation_ids[LINKG_TRANSPORT_CLASS_VIDEO] = LINKG_SWITCH_POLICY_OPERATION_ID_INVALID;
        begin.operation_ids[LINKG_TRANSPORT_CLASS_DATA]  = LINKG_SWITCH_POLICY_OPERATION_ID_INVALID;

        if (scenario == 10U)
        {
            begin.class_mask = LINKG_SWITCH_POLICY_CLASS_BIT(LINKG_TRANSPORT_CLASS_VIDEO);
            begin.operation_ids[LINKG_TRANSPORT_CLASS_REALTIME] = LINKG_SWITCH_POLICY_OPERATION_ID_INVALID;
            begin.operation_ids[LINKG_TRANSPORT_CLASS_VIDEO] = 102U;
        }

        memset(&runtime, 0, sizeof(runtime));
        memset(&process, 0, sizeof(process));
        g_probe_result_ready = false;

        TEST_CHECK_EQ(linkg_switch_policy_verify_begin(&runtime, &begin), 0);
        if (scenario == 10U)
        {
            TEST_CHECK_EQ(runtime.wifi_load_probe_handle[class_index], 0U);
            TEST_CHECK_EQ(runtime.wifi_load_probe_handle[LINKG_TRANSPORT_CLASS_VIDEO], 0U);
            linkg_switch_policy_verify_reset(&runtime);
            continue;
        }

        TEST_CHECK(runtime.wifi_load_probe_handle[class_index] != 0U);
        if (scenario == 11U)
        {
            cancel_calls = g_probe_cancel_calls;
            linkg_switch_policy_verify_reset(&runtime);
            TEST_CHECK_EQ(g_probe_cancel_calls, cancel_calls + 1U);
            TEST_CHECK(!runtime.active);
            continue;
        }

        process.observation       = &observation;
        process.activity_valid    = true;
        process.active_class_mask = begin.class_mask;

        // 默认每250ms每方向1个Wire样本，另覆盖部分GOOD及原积分归零路径。
        for (round = 1U; round <= 20U; round++)
        {
            sample_us = now_us + (uint64_t)round * 250000ULL;
            process.now_us           = sample_us;
            observation.collected_us = sample_us;

            observation.wifi.uplink_hcc.valid = true;
            observation.wifi.uplink_hcc.updated_us = sample_us;
            observation.wifi.uplink_hcc.tx_allowed = true;
            observation.wifi.uplink_hcc.flowctrl_off_count = scenario == 3U && round >= 3U ? 1U : 0U;
            observation.wifi.downlink_hcc = observation.wifi.uplink_hcc;
            if (scenario == 5U)
            {
                observation.wifi.downlink_hcc.valid = false;
            }

            observation.wifi.loss.uplink.valid = true;
            observation.wifi.loss.uplink.updated_us = sample_us;
            observation.wifi.loss.uplink.sample_packets = scenario == 12U ? 2U :
                                                         scenario == 13U ? 20U : 1U;
            observation.wifi.loss.uplink.lost_packets = scenario == 2U && round == 3U ? 1U : 0U;
            observation.wifi.loss.downlink = observation.wifi.loss.uplink;

            observation.wifi.loss.uplink_load = observation.wifi.loss.uplink;
            observation.wifi.loss.uplink_load.lost_packets = scenario == 4U && round == 3U ? 1U : 0U;
            observation.wifi.loss.downlink_load = observation.wifi.loss.uplink_load;
            if (scenario == 6U)
            {
                observation.wifi.loss.downlink_load.valid = false;
            }

            observation.wifi.probe[class_index].valid = true;
            observation.wifi.probe[class_index].reachable = scenario != 16U || round != 20U;
            observation.wifi.probe[class_index].updated_us = sample_us;
            observation.wifi.probe[class_index].rtt_us = scenario == 7U ? 50000U : 20000U;
            observation.cellular.probe[class_index] = observation.wifi.probe[class_index];
            observation.cellular.probe[class_index].reachable = true;
            observation.cellular.probe[class_index].rtt_us = scenario == 8U ? 10000U : 80000U;

            // 模拟实际在途请求的终态：异常ACK或超时会打断连续成功。
            memset(&g_probe_result, 0, sizeof(g_probe_result));
            g_probe_result.state         = LINKG_PATH_PROBE_ASYNC_ACK;
            g_probe_result.traffic_class = LINKG_TRANSPORT_CLASS_REALTIME;
            g_probe_result.sent_us       = sample_us - 250000ULL;
            g_probe_result.completed_us  = sample_us - 230000ULL;
            g_probe_result.rtt_us        = 20000U;

            if (scenario == 1U && round >= 12U)
            {
                g_probe_result.rtt_us = 50000U;
                g_probe_result.completed_us = g_probe_result.sent_us + 50000ULL;
            }
            if ((scenario == 9U || scenario == 13U) && round == 20U)
            {
                g_probe_result.state = LINKG_PATH_PROBE_ASYNC_TIMEOUT;
                g_probe_result.completed_us = sample_us - 50000ULL;
                g_probe_result.rtt_us = 0U;
            }

            if (scenario == 14U && round <= 11U)
            {
                g_probe_result.state = LINKG_PATH_PROBE_ASYNC_SEND_FAILED;
                g_probe_result.rtt_us = 0U;
            }

            g_probe_result_ready = scenario != 15U || round != 20U;
            TEST_CHECK_EQ(linkg_switch_policy_verify_process(&runtime, &process, &output), 0);
            TEST_CHECK_EQ(output.event_ready, round == 20U);
        }

        TEST_CHECK_EQ(runtime.realtime_loss_good_rounds,
                      scenario == 12U ? 1U : scenario == 13U ? LINKG_SWITCH_POLICY_VERIFY_ENTER_SCORE : 0U);
        TEST_CHECK_EQ(runtime.wifi_load_probe_handle[class_index], 0U);
        TEST_CHECK_EQ(output.event.payload.verify_done.result,
                      scenario == 0U || scenario == 12U || scenario == 13U ?
                          LINKG_SWITCH_POLICY_VERIFY_WIFI : LINKG_SWITCH_POLICY_VERIFY_CELLULAR);

        if (scenario == 0U)
        {
            TEST_CHECK_EQ(runtime.wifi_loss_score, LINKG_SWITCH_POLICY_VERIFY_ENTER_SCORE);
            TEST_CHECK(runtime.realtime_loss_probe_streak >= LINKG_SWITCH_POLICY_VERIFY_LOAD_MIN_SAMPLES);
        }

        linkg_switch_policy_verify_reset(&runtime);
    }
}

/**
 * @brief 附加实时Probe仅消费真实网络终态，边界及取消正确。
 */
static void test_realtime_guard_probe(void)
{
    linkg_switch_realtime_probe_t probe;
    uint64_t now_us;
    uint32_t cancel_calls;

    memset(&probe, 0, sizeof(probe));
    g_probe_result_ready = false;
    now_us = 800000000ULL;

    TEST_CHECK_EQ(linkg_switch_realtime_probe_process(&probe, 5U, 10U, 50000U, now_us, UINT64_MAX, now_us), LINKG_SWITCH_REALTIME_PROBE_NONE);
    TEST_CHECK(probe.handle != 0U);

    memset(&g_probe_result, 0, sizeof(g_probe_result));
    g_probe_result.state         = LINKG_PATH_PROBE_ASYNC_ACK;
    g_probe_result.traffic_class = LINKG_TRANSPORT_CLASS_REALTIME;
    g_probe_result.sent_us       = now_us;
    g_probe_result.completed_us  = now_us + 50000U;
    g_probe_result.rtt_us        = 50000U;
    g_probe_result_ready         = true;
    now_us += 250000U;
    TEST_CHECK_EQ(linkg_switch_realtime_probe_process(&probe, 5U, 10U, 50000U, 0U, UINT64_MAX, now_us), LINKG_SWITCH_REALTIME_PROBE_BAD);
    TEST_CHECK_EQ(probe.last_good_us, 0U);

    g_probe_result.sent_us      = now_us;
    g_probe_result.completed_us = now_us + 49999U;
    g_probe_result.rtt_us       = 49999U;
    g_probe_result_ready        = true;
    now_us += 250000U;
    TEST_CHECK_EQ(linkg_switch_realtime_probe_process(&probe, 5U, 10U, 50000U, 0U, UINT64_MAX, now_us), LINKG_SWITCH_REALTIME_PROBE_GOOD);
    TEST_CHECK_EQ(probe.last_good_us, g_probe_result.completed_us);

    TEST_CHECK_EQ(linkg_switch_realtime_probe_process(&probe, 5U, 10U, 50000U, 0U, UINT64_MAX, now_us + 1000U), LINKG_SWITCH_REALTIME_PROBE_NONE);
    g_probe_result.state        = LINKG_PATH_PROBE_ASYNC_TIMEOUT;
    g_probe_result.sent_us      = now_us;
    g_probe_result.completed_us = now_us + 200000U;
    g_probe_result.rtt_us       = 0U;
    g_probe_result_ready        = true;
    now_us += 250000U;
    TEST_CHECK_EQ(linkg_switch_realtime_probe_process(&probe, 5U, 10U, 200000U, 0U, UINT64_MAX, now_us), LINKG_SWITCH_REALTIME_PROBE_BAD);
    TEST_CHECK_EQ(probe.last_good_us, 0U);

    cancel_calls = g_probe_cancel_calls;
    linkg_switch_realtime_probe_reset(&probe);
    TEST_CHECK_EQ(g_probe_cancel_calls, cancel_calls + 1U);
    TEST_CHECK_EQ(probe.handle, 0U);
}

/**
 * @brief 低优先级LOAD恢复使用同一积分，连续实时异常达到10分退出。
 */
static void test_realtime_guard_recovery(void)
{
    linkg_switch_observation_t                   observation;
    linkg_switch_policy_verify_begin_params_t    begin;
    linkg_switch_policy_verify_process_params_t  process;
    linkg_switch_policy_verify_process_output_t  output;
    linkg_switch_policy_verify_runtime_t         runtime;
    uint64_t                                     now_us;
    uint32_t                                     round;
    uint32_t                                     scenario;
    uint32_t                                     class_index;

    class_index = LINKG_TRANSPORT_CLASS_VIDEO;
    for (scenario = 0U; scenario < 3U; scenario++)
    {
        now_us      = 900000000ULL + (uint64_t)scenario * 10000000ULL;
        observation = usable_observation(5U, now_us - 10U);
        begin       = loss_params(&observation, now_us);
        begin.class_mask      = LINKG_SWITCH_POLICY_CLASS_BIT(class_index);
        begin.operation_ids[LINKG_TRANSPORT_CLASS_REALTIME] = LINKG_SWITCH_POLICY_OPERATION_ID_INVALID;
        begin.operation_ids[LINKG_TRANSPORT_CLASS_DATA]     = LINKG_SWITCH_POLICY_OPERATION_ID_INVALID;
        begin.reason          = LINKG_SWITCH_POLICY_REASON_RECOVERY;
        begin.recovery_reason = LINKG_SWITCH_POLICY_MIGRATION_LOAD;

        memset(&runtime, 0, sizeof(runtime));
        memset(&process, 0, sizeof(process));
        g_probe_result_ready = false;
        TEST_CHECK_EQ(linkg_switch_policy_verify_begin(&runtime, &begin), 0);

        process.observation           = &observation;
        process.activity_valid        = true;
        process.active_class_mask     = LINKG_SWITCH_POLICY_CLASS_BIT(LINKG_TRANSPORT_CLASS_REALTIME);
        process.realtime_threshold_us = 50000U;
        process.now_us                = now_us + 250000U;
        observation.collected_us      = process.now_us;
        TEST_CHECK_EQ(linkg_switch_policy_verify_process(&runtime, &process, &output), 0);
        TEST_CHECK(!output.event_ready);
        TEST_CHECK(runtime.realtime_guard_probe.handle != 0U);

        if (scenario == 0U)
        {
            // 原业务保持PENDING，每轮新实时BAD只加1分；同一观测重复调用不加分。
            for (round = 1U; round <= 5U; round++)
            {
                memset(&g_probe_result, 0, sizeof(g_probe_result));
                g_probe_result.state         = LINKG_PATH_PROBE_ASYNC_ACK;
                g_probe_result.traffic_class = LINKG_TRANSPORT_CLASS_REALTIME;
                g_probe_result.sent_us       = runtime.realtime_guard_probe.last_submit_us;
                g_probe_result.completed_us  = g_probe_result.sent_us + 80000U;
                g_probe_result.rtt_us        = 80000U;
                g_probe_result_ready         = true;
                process.now_us               += 250000U;
                observation.collected_us      = process.now_us;
                TEST_CHECK_EQ(linkg_switch_policy_verify_process(&runtime, &process, &output), 0);
                TEST_CHECK_EQ(runtime.wifi_load_score[class_index], 5U + round);
                TEST_CHECK_EQ(output.event_ready, round == 5U);
                if (!output.event_ready)
                {
                    TEST_CHECK_EQ(linkg_switch_policy_verify_process(&runtime, &process, &output), 0);
                    TEST_CHECK_EQ(runtime.wifi_load_score[class_index], 5U + round);
                }
            }
            TEST_CHECK_EQ(output.event.payload.verify_done.result, LINKG_SWITCH_POLICY_VERIFY_CELLULAR);
            TEST_CHECK_EQ(runtime.realtime_guard_probe.handle, 0U);
        }
        else
        {
            // 关闭保护必须释放附加句柄；缺少新鲜实时证据不得以旧业务积分宣称恢复。
            if (scenario == 1U)
            {
                process.realtime_threshold_us = 0U;
                process.now_us += 250000U;
                observation.collected_us = process.now_us;
                TEST_CHECK_EQ(linkg_switch_policy_verify_process(&runtime, &process, &output), 0);
                TEST_CHECK_EQ(runtime.realtime_guard_probe.handle, 0U);
                TEST_CHECK_EQ(runtime.realtime_guard_threshold_us, 0U);
            }
            else
            {
                process.now_us = runtime.deadline_us;
                observation.collected_us = process.now_us;
                runtime.class_activity_valid = true;
                runtime.wifi_hcc[LINKG_SWITCH_POLICY_VERIFY_UPLINK].initialized     = true;
                runtime.wifi_hcc[LINKG_SWITCH_POLICY_VERIFY_DOWNLINK].initialized   = true;
                runtime.wifi_hcc[LINKG_SWITCH_POLICY_VERIFY_UPLINK].last_updated_us = process.now_us;
                runtime.wifi_hcc[LINKG_SWITCH_POLICY_VERIFY_DOWNLINK].last_updated_us = process.now_us;
                runtime.wifi_load_probe_count[class_index]       = 10U;
                runtime.wifi_load_probe_ack_count[class_index]   = 10U;
                runtime.wifi_load_probe_last_ack_us[class_index] = process.now_us;
                runtime.wifi_load_score[class_index]            = 0U;
                TEST_CHECK_EQ(linkg_switch_policy_verify_process(&runtime, &process, &output), 0);
                TEST_CHECK(output.event_ready);
                TEST_CHECK_EQ(output.event.payload.verify_done.result, LINKG_SWITCH_POLICY_VERIFY_CELLULAR);
            }
        }

        linkg_switch_policy_verify_reset(&runtime);
    }
}

int main(void)
{
    TEST_RUN(test_duration_and_begin_validation);
    TEST_RUN(test_early_failure_and_stable_result);
    TEST_RUN(test_recovery_load_probe_lifecycle);
    TEST_RUN(test_recovery_realtime_loss_probe_window);
    TEST_RUN(test_recovery_realtime_loss_low_pps);
    TEST_RUN(test_recovery_load_early_decision);
    TEST_RUN(test_realtime_guard_probe);
    TEST_RUN(test_realtime_guard_recovery);

    return linkg_test_finish("switch_verify");
}
