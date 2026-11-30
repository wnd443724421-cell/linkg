/**
 * @file switch_policy_verify.c
 * @brief LinkG冗余阶段LOSS迁出及RECOVERY + LOSS回切质量验证
 * @author Dawn
 * @version 1.0.0
 * @date 2026-10-26
 *
 * 流程：ACK启动 → LOSS采集3秒或RECOVERY采集5秒 → 按分类质量判决
 *       → 固化VERIFY_DONE → Operation决定最终单发Plan。
 *
 * 本模块只评估质量，不修改发送计划，也不执行PlanSync。
 */

#include "switch_policy_verify.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "linkg_link.h"
#include "linkg_path_probe.h"

/****************************** 恢复验证参数 ******************************/

#define LINKG_SWITCH_POLICY_VERIFY_HCC_BE_BAD_THRESHOLD 3U      // BE队列严格大于3包视为负载压力
#define LINKG_SWITCH_POLICY_VERIFY_LOAD_RTT_BAD_US      200000U // 普通业务LOAD恢复RTT异常阈值
#define LINKG_SWITCH_POLICY_VERIFY_REALTIME_RTT_BAD_US  50000U  // REALTIME恢复RTT异常阈值
#define LINKG_SWITCH_POLICY_VERIFY_LOAD_ABORT_SCORE     10U     // LOAD恢复提前失败积分阈值

/**
 * @brief 将已固定的验证结果填充为VERIFY_DONE事件。
 *
 * 所有结果字段均来自已锁存的runtime，重复交付不重新计算。
 */
static void _linkg_switch_verify_fill_event(const linkg_switch_policy_verify_runtime_t *runtime, linkg_switch_policy_event_t *event)
{
    memset(event, 0, sizeof(*event));

    event->type                                     = LINKG_SWITCH_POLICY_EVENT_VERIFY_DONE;
    event->peer_node_id                             = runtime->peer_node_id;
    event->peer_generation                          = runtime->peer_generation;
    event->occurred_us                              = runtime->finished_us;
    event->payload.verify_done.operation_id         = runtime->operation_id;
    event->payload.verify_done.result               = runtime->result;
    event->payload.verify_done.wifi_target_mask     = runtime->wifi_target_mask;
    event->payload.verify_done.cellular_target_mask = runtime->cellular_target_mask;
}

/**
 * @brief 累加验证异常积分，不设置策略上限，仅防止整数溢出。
 */
static uint32_t _linkg_switch_verify_add_score(uint32_t score, uint32_t delta)
{
    return score > UINT32_MAX - delta ? UINT32_MAX : score + delta;
}

/**
 * @brief 获取指定业务的恢复RTT异常阈值。
 */
static uint32_t _linkg_switch_verify_recovery_rtt_limit_us(uint32_t class_index)
{
    if (class_index == LINKG_TRANSPORT_CLASS_REALTIME)
    {
        return LINKG_SWITCH_POLICY_VERIFY_REALTIME_RTT_BAD_US;
    }

    return LINKG_SWITCH_POLICY_VERIFY_LOAD_RTT_BAD_US;
}

/**
 * @brief 判断是否为仅REALTIME参与的LOSS原因恢复。
 */
static bool _linkg_switch_verify_is_realtime_loss_recovery(const linkg_switch_policy_verify_runtime_t *runtime)
{
    return runtime->reason == LINKG_SWITCH_POLICY_REASON_RECOVERY &&
           runtime->recovery_reason == LINKG_SWITCH_POLICY_MIGRATION_LOSS &&
           runtime->class_mask == LINKG_SWITCH_POLICY_CLASS_BIT(LINKG_TRANSPORT_CLASS_REALTIME);
}

/**
 * @brief LOAD恢复和REALTIME LOSS补充验证共用异步Probe生命周期。
 */
static bool _linkg_switch_verify_uses_recovery_probe(const linkg_switch_policy_verify_runtime_t *runtime)
{
    return (runtime->reason == LINKG_SWITCH_POLICY_REASON_RECOVERY &&
            runtime->recovery_reason == LINKG_SWITCH_POLICY_MIGRATION_LOAD) ||
           _linkg_switch_verify_is_realtime_loss_recovery(runtime);
}

/**
 * @brief 验证时长的唯一公共策略入口，Operation和Verify使用同一结果。
 *
 * LOSS迁出为3秒，RECOVERY+LOSS和RECOVERY+LOAD均为5秒。
 */
uint64_t linkg_switch_policy_verify_duration_us(linkg_switch_policy_reason_t reason, linkg_switch_policy_migration_reason_t recovery_reason)
{
    if (reason == LINKG_SWITCH_POLICY_REASON_RECOVERY)
    {
        if (recovery_reason == LINKG_SWITCH_POLICY_MIGRATION_LOSS)
        {
            return LINKG_SWITCH_POLICY_VERIFY_RECOVERY_LOSS_DURATION_US;
        }

        if (recovery_reason == LINKG_SWITCH_POLICY_MIGRATION_LOAD)
        {
            return LINKG_SWITCH_POLICY_VERIFY_LOAD_DURATION_US;
        }
    }

    return LINKG_SWITCH_POLICY_VERIFY_LOSS_DURATION_US;
}

/**
 * @brief 固定本次验证结果并生成VERIFY_DONE事件。
 *
 * WIFI和CELLULAR自动生成整组目标掩码。
 * MIXED使用截止判决预先生成的分类目标掩码。
 * INCONCLUSIVE清空目标掩码，由Operation执行安全回退。
 *
 * 结果只允许固化一次，后续通过result_pending重复交付。
 */
static void _linkg_switch_verify_finish(linkg_switch_policy_verify_runtime_t *runtime, linkg_switch_policy_verify_result_t result, uint64_t now_us, linkg_switch_policy_verify_process_output_t *output)
{
    /****************************** 一、验证结果检查 ******************************/

    if (runtime->result_pending)
    {
        _linkg_switch_verify_fill_event(runtime, &output->event);
        output->event_ready = true;
        return;
    }

    /****************************** 二、生成业务目标掩码 ******************************/

    switch (result)
    {
        case LINKG_SWITCH_POLICY_VERIFY_WIFI:
        {
            // 本次参与验证的业务全部选择Wi-Fi。
            runtime->wifi_target_mask     = runtime->class_mask;
            runtime->cellular_target_mask = 0U;
            break;
        }

        case LINKG_SWITCH_POLICY_VERIFY_CELLULAR:
        {
            // 本次参与验证的业务全部选择Cellular。
            runtime->wifi_target_mask     = 0U;
            runtime->cellular_target_mask = runtime->class_mask;
            break;
        }

        case LINKG_SWITCH_POLICY_VERIFY_MIXED:
        {
            // 分类结果必须非空、互不重叠，且完整覆盖本次参与业务。
            if (runtime->wifi_target_mask == 0U ||
                runtime->cellular_target_mask == 0U ||
                (runtime->wifi_target_mask & runtime->cellular_target_mask) != 0U ||
                (runtime->wifi_target_mask | runtime->cellular_target_mask) != runtime->class_mask)
            {
                result = LINKG_SWITCH_POLICY_VERIFY_INCONCLUSIVE;
            }
            break;
        }

        case LINKG_SWITCH_POLICY_VERIFY_INCONCLUSIVE:
        {
            // 不确定结果不携带链路目标。
            break;
        }

        default:
        {
            // NONE及非法枚举值均不能作为有效完成结果。
            result = LINKG_SWITCH_POLICY_VERIFY_INCONCLUSIVE;
            break;
        }
    }

    /****************************** 三、不确定结果处理 ******************************/

    if (result == LINKG_SWITCH_POLICY_VERIFY_INCONCLUSIVE)
    {
        runtime->wifi_target_mask     = 0U;
        runtime->cellular_target_mask = 0U;
    }

    /****************************** 四、释放未完成的异步探测 ******************************/

    linkg_switch_realtime_probe_reset(&runtime->realtime_guard_probe);

    if (_linkg_switch_verify_uses_recovery_probe(runtime))
    {
        uint32_t class_index;

        for (class_index = 0U; class_index < LINKG_TRANSPORT_CLASS_COUNT; class_index++)
        {
            if (runtime->wifi_load_probe_handle[class_index] != 0U)
            {
                (void)linkg_path_probe_async_cancel(runtime->wifi_load_probe_handle[class_index]);
                runtime->wifi_load_probe_handle[class_index] = 0U;
            }
        }
    }

    /****************************** 五、固定验证结果 ******************************/

    runtime->result         = result;
    runtime->finished_us    = now_us;
    runtime->result_pending = true;

    /****************************** 六、生成VERIFY_DONE事件 ******************************/

    _linkg_switch_verify_fill_event(runtime, &output->event);
    output->event_ready = true;
}


/**
 * @brief 清理当前验证会话及全部运行状态。
 *
 * 仅清理Verify运行时数据，不修改Operation事务或发送计划。
 * 由Operation在事务取消、结束或明确放弃验证时调用。
 */
void linkg_switch_policy_verify_reset(linkg_switch_policy_verify_runtime_t *runtime)
{
    if (runtime == NULL)
    {
        return;
    }

    // Operation撤销或结束时取消所有未完成请求，防止旧请求占用Probe业务槽位。
    linkg_switch_realtime_probe_reset(&runtime->realtime_guard_probe);
    if (runtime->active &&
        _linkg_switch_verify_uses_recovery_probe(runtime))
    {
        uint32_t class_index;

        for (class_index = 0U; class_index < LINKG_TRANSPORT_CLASS_COUNT; class_index++)
        {
            if (runtime->wifi_load_probe_handle[class_index] != 0U)
            {
                (void)linkg_path_probe_async_cancel(runtime->wifi_load_probe_handle[class_index]);
            }
        }
    }

    memset(runtime, 0, sizeof(*runtime));
}

/**
 * @brief 冗余PlanSync ACK确认后启动一次质量验证会话。
 *
 * 校验事务身份、验证原因及链路观测，固定本次验证的
 * Peer、Operation、Link实例和按原因确定的3秒/5秒时间窗口。
 * 不执行质量判决，不修改发送计划。
 */
int linkg_switch_policy_verify_begin(linkg_switch_policy_verify_runtime_t *runtime, const linkg_switch_policy_verify_begin_params_t *params)
{
    const linkg_switch_observation_t *observation;
    uint32_t                          operation_id;
    uint32_t                          class_index;
    uint32_t                          other_index;
    uint64_t                          duration_us;

    /****************************** 基础参数检查 ******************************/

    if (runtime == NULL || params == NULL || params->observation == NULL)
    {
        return -EINVAL;
    }

    if (params->peer_node_id == 0U ||
        params->peer_node_id == UINT8_MAX ||
        params->peer_generation == 0U ||
        params->class_mask == 0U ||
        (params->class_mask & ~LINKG_SWITCH_POLICY_CLASS_MASK_ALL) != 0U ||
        params->now_us == 0U ||
        params->now_us > UINT64_MAX - LINKG_SWITCH_POLICY_VERIFY_LOAD_DURATION_US)
    {
        return -EINVAL;
    }

    /****************************** 验证原因检查 ******************************/

    // 仅允许LOSS进入验证，或Cellular主链路发起RECOVERY验证。
    if (params->reason != LINKG_SWITCH_POLICY_REASON_LOSS &&
        params->reason != LINKG_SWITCH_POLICY_REASON_RECOVERY)
    {
        return -EINVAL;
    }

    // LOSS不是恢复事务，不允许携带历史迁移原因。
    if (params->reason == LINKG_SWITCH_POLICY_REASON_LOSS &&
        params->recovery_reason != LINKG_SWITCH_POLICY_MIGRATION_NONE)
    {
        return -EINVAL;
    }

    // RECOVERY仅支持原始LOSS或LOAD迁移原因。
    if (params->reason == LINKG_SWITCH_POLICY_REASON_RECOVERY &&
        params->recovery_reason != LINKG_SWITCH_POLICY_MIGRATION_LOSS &&
        params->recovery_reason != LINKG_SWITCH_POLICY_MIGRATION_LOAD)
    {
        return -EINVAL;
    }

    /****************************** 会话状态检查 ******************************/

    // 不允许覆盖活动验证或尚未消费的固定结果。
    if (runtime->active || runtime->result_pending)
    {
        return -EBUSY;
    }

    /****************************** 链路观测检查 ******************************/

    observation = params->observation;

    if (!observation->valid ||
        observation->peer_node_id != params->peer_node_id ||
        observation->collected_us == 0U ||
        observation->collected_us > params->now_us ||
        params->now_us - observation->collected_us > LINKG_SWITCH_POLICY_VERIFY_OBSERVATION_MAX_AGE_US)
    {
        return -EINVAL;
    }

    // 冗余验证启动时必须存在两条可用物理链路。
    if (observation->wifi.state != LINKG_SWITCH_OBSERVATION_USABLE ||
        observation->cellular.state != LINKG_SWITCH_OBSERVATION_USABLE ||
        observation->wifi.link_id == LINKG_LINK_ID_INVALID ||
        observation->cellular.link_id == LINKG_LINK_ID_INVALID)
    {
        return -EINVAL;
    }

    /****************************** Operation身份检查 ******************************/

    operation_id = LINKG_SWITCH_POLICY_OPERATION_ID_INVALID;

    for (class_index = 0U; class_index < LINKG_TRANSPORT_CLASS_COUNT; class_index++)
    {
        // 未参与业务不允许携带Operation ID。
        if ((params->class_mask & LINKG_SWITCH_POLICY_CLASS_BIT(class_index)) == 0U)
        {
            if (params->operation_ids[class_index] != LINKG_SWITCH_POLICY_OPERATION_ID_INVALID)
            {
                return -EINVAL;
            }

            continue;
        }

        // 参与业务必须具有有效且唯一的Operation ID。
        if (params->operation_ids[class_index] == LINKG_SWITCH_POLICY_OPERATION_ID_INVALID)
        {
            return -EINVAL;
        }

        for (other_index = 0U; other_index < class_index; other_index++)
        {
            if (params->operation_ids[class_index] == params->operation_ids[other_index])
            {
                return -EINVAL;
            }
        }

        // 首个参与业务的Operation ID作为组级事件身份。
        if (operation_id == LINKG_SWITCH_POLICY_OPERATION_ID_INVALID)
        {
            operation_id = params->operation_ids[class_index];
        }
    }

    /****************************** 初始化验证会话 ******************************/

    // 全部检查通过后清空上一次会话状态。
    memset(runtime, 0, sizeof(*runtime));

    // 固定Peer及Operation事务身份。
    runtime->peer_node_id    = params->peer_node_id;
    runtime->peer_generation = params->peer_generation;
    runtime->operation_id    = operation_id;

    memcpy(runtime->operation_ids, params->operation_ids, sizeof(runtime->operation_ids));

    // 保存本次验证范围和进入原因。
    runtime->class_mask      = params->class_mask;
    runtime->reason          = params->reason;
    runtime->recovery_reason = params->recovery_reason;

    // 固定本次验证对应的物理Link实例。
    runtime->wifi_link_id     = observation->wifi.link_id;
    runtime->cellular_link_id = observation->cellular.link_id;

    // LOSS迁出使用3秒，RECOVERY+LOSS和RECOVERY+LOAD使用5秒。
    duration_us = linkg_switch_policy_verify_duration_us(params->reason, params->recovery_reason);
    runtime->started_us  = params->now_us;
    runtime->deadline_us = params->now_us + duration_us;

    // LOSS及LOSS原因的恢复验证从异常积分开始。
    if (params->reason == LINKG_SWITCH_POLICY_REASON_LOSS ||
        params->recovery_reason == LINKG_SWITCH_POLICY_MIGRATION_LOSS)
    {
        runtime->wifi_loss_score = LINKG_SWITCH_POLICY_VERIFY_ENTER_SCORE;
    }
    else if (params->recovery_reason == LINKG_SWITCH_POLICY_MIGRATION_LOAD)
    {
        // 每个参与业务独立积5分，后续只能由该类别Probe证据减分。
        for (class_index = 0U; class_index < LINKG_TRANSPORT_CLASS_COUNT; class_index++)
        {
            if ((runtime->class_mask & LINKG_SWITCH_POLICY_CLASS_BIT(class_index)) != 0U)
            {
                runtime->wifi_load_score[class_index] = LINKG_SWITCH_POLICY_VERIFY_ENTER_SCORE;
            }
        }
    }

    runtime->result = LINKG_SWITCH_POLICY_VERIFY_NONE;

    // 所有会话信息初始化完成后才允许process消费。
    runtime->active = true;

    // ACK进入LOAD恢复或REALTIME LOSS补充验证时先提交首个Probe。
    // 暂时提交失败不会直接误判网络丢包，后续process继续尝试；最终样本不足则留在Cellular。
    if (_linkg_switch_verify_uses_recovery_probe(runtime))
    {
        for (class_index = 0U; class_index < LINKG_TRANSPORT_CLASS_COUNT; class_index++)
        {
            uint64_t handle;

            if ((runtime->class_mask & LINKG_SWITCH_POLICY_CLASS_BIT(class_index)) == 0U)
            {
                continue;
            }

            handle = 0U;
            if (linkg_path_probe_async_submit(
                    runtime->peer_node_id,
                    runtime->wifi_link_id,
                    (linkg_transport_class_t)class_index,
                    LINKG_SWITCH_POLICY_VERIFY_LOAD_PROBE_TIMEOUT_MS,
                    &handle) == 0)
            {
                runtime->wifi_load_probe_handle[class_index] = handle;
                runtime->wifi_load_probe_last_submit_us[class_index] = params->now_us;
            }
        }
    }

    return 0;
}

/****************************** LOSS验证采样 ******************************/

/**
 * @brief 判断单项质量窗口是否属于本次ACK后的有效新样本。
 *
 * 首个有效窗口只建立时间边界，不直接计入三秒验证累计。
 */
static bool _linkg_switch_verify_loss_sample_valid(const linkg_switch_loss_observation_t *sample, const linkg_switch_policy_verify_runtime_t *runtime, uint64_t observation_us, uint64_t now_us)
{
    return sample != NULL && sample->valid &&
           sample->sample_packets != 0U &&
           sample->lost_packets <= sample->sample_packets &&
           sample->updated_us > runtime->started_us &&
           sample->updated_us <= runtime->deadline_us &&
           sample->updated_us <= observation_us &&
           sample->updated_us <= now_us &&
           now_us - sample->updated_us <= LINKG_SWITCH_POLICY_VERIFY_OBSERVATION_MAX_AGE_US;
}

/**
 * @brief 64位累计计数饱和相加，防止长时间运行后回绕。
 */
static uint64_t _linkg_switch_verify_add_u64(uint64_t a, uint64_t b)
{
    return UINT64_MAX - a < b ? UINT64_MAX : a + b;
}

/**
 * @brief 累加本次参与业务的独立Wire窗口；每个方向和业务只消费一次。
 */
static void _linkg_switch_verify_collect_wire(linkg_switch_policy_verify_runtime_t *runtime, linkg_switch_policy_verify_path_t *path, const linkg_switch_loss_observation_t samples[LINKG_TRANSPORT_CLASS_COUNT], uint32_t direction, uint64_t observation_us, uint64_t now_us)
{
    const linkg_switch_loss_observation_t *sample;
    uint32_t                               index;

    for (index = 0U; index < LINKG_TRANSPORT_CLASS_COUNT; index++)
    {
        if ((runtime->class_mask & LINKG_SWITCH_POLICY_CLASS_BIT(index)) == 0U)
        {
            continue;
        }

        sample = &samples[index];
        if (!_linkg_switch_verify_loss_sample_valid(sample, runtime, observation_us, now_us) ||
            sample->updated_us <= path->last_loss_us[index][direction])
        {
            continue;
        }

        path->last_loss_us[index][direction] = sample->updated_us;
        if (!path->loss_primed[index][direction])
        {
            path->loss_primed[index][direction] = true;
            continue;
        }

        path->lost_packets[index][direction] =
            _linkg_switch_verify_add_u64(path->lost_packets[index][direction], sample->lost_packets);
        path->sample_packets[index][direction] =
            _linkg_switch_verify_add_u64(path->sample_packets[index][direction], sample->sample_packets);
    }
}

/**
 * @brief 累加指定物理Path的三业务TX队列溢出；保留各业务方向归属。
 *
 * 只要新窗口存在确认溢出，即锁存对应类别的压力证据；不触发事务抢占。
 */
static void _linkg_switch_verify_collect_load(linkg_switch_policy_verify_runtime_t *runtime, linkg_switch_policy_verify_path_t *path, const linkg_switch_loss_observation_t samples[LINKG_TRANSPORT_CLASS_COUNT], uint32_t direction, uint64_t observation_us, uint64_t now_us)
{
    const linkg_switch_loss_observation_t *sample;
    uint32_t                               index;

    for (index = 0U; index < LINKG_TRANSPORT_CLASS_COUNT; index++)
    {
        if ((runtime->class_mask & LINKG_SWITCH_POLICY_CLASS_BIT(index)) == 0U)
        {
            continue;
        }

        sample = &samples[index];
        if (!_linkg_switch_verify_loss_sample_valid(sample, runtime, observation_us, now_us) ||
            sample->updated_us <= path->last_load_us[index][direction])
        {
            continue;
        }

        path->last_load_us[index][direction] = sample->updated_us;
        if (!path->load_primed[index][direction])
        {
            path->load_primed[index][direction] = true;
            continue;
        }

        path->load_observed[index][direction]         = true;
        path->load_valid_this_round[index][direction] = true;
        path->load_lost_packets[index][direction]     = _linkg_switch_verify_add_u64(path->load_lost_packets[index][direction], sample->lost_packets);
        path->load_sample_packets[index][direction]   = _linkg_switch_verify_add_u64(path->load_sample_packets[index][direction], sample->sample_packets);

        if (sample->lost_packets != 0U)
        {
            path->queue_overflow                   = true;
            path->overflow_class_mask             |= LINKG_SWITCH_POLICY_CLASS_BIT(index);
            path->overflow_class_mask_this_round  |= LINKG_SWITCH_POLICY_CLASS_BIT(index);
        }
    }
}

/**
 * @brief 记录Wi-Fi整链路Load窗口，用于识别所有业务共有的TX溢出压力。
 *
 * 不把全局溢出分配给某一类业务；首次有效窗口仅建立ACK后采样边界。
 */
static void _linkg_switch_verify_collect_global_load(linkg_switch_policy_verify_runtime_t *runtime, const linkg_switch_loss_observation_t *sample, uint32_t direction, uint64_t observation_us, uint64_t now_us)
{
    linkg_switch_policy_verify_load_window_t *window;

    if (!_linkg_switch_verify_loss_sample_valid(sample, runtime, observation_us, now_us))
    {
        return;
    }

    window = &runtime->wifi_global_load[direction];
    if (sample->updated_us <= window->last_updated_us)
    {
        return;
    }

    window->last_updated_us = sample->updated_us;
    if (!window->primed)
    {
        window->primed = true;
        return;
    }

    window->observed         = true;
    window->valid_this_round = true;
    if (sample->lost_packets != 0U)
    {
        window->overflow_this_round = true;
        window->overflow_seen       = true;
    }
}

/**
 * @brief 记录Wi-Fi上下行HCC原始队列压力；不把设备级HCC误记为某业务OVF。
 */
static void _linkg_switch_verify_collect_wifi_hcc(linkg_switch_policy_verify_runtime_t *runtime, const linkg_switch_wifi_hcc_observation_t *hcc, uint32_t direction, uint64_t observation_us, uint64_t now_us)
{
    linkg_switch_policy_verify_hcc_window_t *window;

    if (!hcc->valid ||
        hcc->updated_us <= runtime->started_us ||
        hcc->updated_us > runtime->deadline_us ||
        hcc->updated_us > observation_us ||
        hcc->updated_us > now_us ||
        now_us - hcc->updated_us > LINKG_SWITCH_POLICY_VERIFY_OBSERVATION_MAX_AGE_US)
    {
        return;
    }

    window = &runtime->wifi_hcc[direction];
    if (hcc->updated_us <= window->last_updated_us)
    {
        return;
    }

    window->last_updated_us  = hcc->updated_us;
    window->valid_this_round = true;
    if (!window->initialized)
    {
        window->last_off_count = hcc->flowctrl_off_count;
        window->initialized    = true;
    }
    else if (hcc->flowctrl_off_count >= window->last_off_count)
    {
        if (_linkg_switch_verify_is_realtime_loss_recovery(runtime))
        {
            runtime->realtime_loss_hcc_diff_mask |= 1U << direction;
        }

        window->off_delta_this_round = hcc->flowctrl_off_count - window->last_off_count;
        window->off_events = _linkg_switch_verify_add_u64(
            window->off_events, window->off_delta_this_round);
    }

    else if (_linkg_switch_verify_is_realtime_loss_recovery(runtime))
    {
        // 计数重建后必须重新取得有效增量窗口。
        runtime->realtime_loss_hcc_diff_mask &= ~(1U << direction);
    }

    // 计数回退说明驱动统计曾重建；仅更新基线，不产生伪新增事件。
    window->last_off_count = hcc->flowctrl_off_count;
    if (!hcc->tx_allowed)
    {
        window->tx_blocked_seen       = true;
        window->tx_blocked_this_round = true;
    }

    if (hcc->vo_queue_length > window->max_vo_queue_length)
    {
        window->max_vo_queue_length = hcc->vo_queue_length;
    }
    if (hcc->vi_queue_length > window->max_vi_queue_length)
    {
        window->max_vi_queue_length = hcc->vi_queue_length;
    }
    if (hcc->be_queue_length > window->max_be_queue_length)
    {
        window->max_be_queue_length = hcc->be_queue_length;
    }
}

/**
 * @brief 从Wi-Fi全局Wire窗口生成一个方向的恢复评分增量。
 *
 * BAD采用QUALITY相同的0.5%与50%/sqrt(N)门槛；GOOD仅使用零丢包窗口。
 * 小窗口累积到20包后再评价，避免把少量Probe误当成可靠恢复证据。
 */
static int _linkg_switch_verify_wifi_score_direction(linkg_switch_policy_verify_runtime_t *runtime, const linkg_switch_loss_observation_t *sample, uint32_t direction, uint64_t observation_us, uint64_t now_us, bool score_enabled)
{
    linkg_switch_policy_verify_score_window_t *window;
    uint64_t                                   samples;
    uint64_t                                   lost;
    bool                                       bad;

    window = &runtime->wifi_score[direction];

    // 负载压力优先或负载情况未知时，丢弃未完成批次，防止下轮混入旧窗口。
    if (!score_enabled)
    {
        window->sample_packets = 0U;
        window->lost_packets   = 0U;
    }

    if (!_linkg_switch_verify_loss_sample_valid(sample, runtime, observation_us, now_us) ||
        sample->updated_us <= window->last_updated_us)
    {
        return 0;
    }

    // 即使不评分，也必须消费本轮Wire源时间，避免下一轮重复累加。
    window->last_updated_us = sample->updated_us;
    if (!window->primed)
    {
        window->primed = true;
        return 0;
    }

    // 补充判决不能掩盖已确认的Wire丢包，包括未达到评分阈值的窗口。
    if (_linkg_switch_verify_is_realtime_loss_recovery(runtime) && sample->lost_packets != 0U)
    {
        runtime->realtime_loss_wire_lost_seen = true;
    }

    if (!score_enabled)
    {
        return 0;
    }

    window->sample_packets = _linkg_switch_verify_add_u64(window->sample_packets, sample->sample_packets);
    window->lost_packets   = _linkg_switch_verify_add_u64(window->lost_packets, sample->lost_packets);

    if (window->sample_packets < LINKG_SWITCH_POLICY_VERIFY_LOSS_MIN_SAMPLES)
    {
        return 0;
    }

    samples = window->sample_packets;
    lost    = window->lost_packets;
    window->sample_packets = 0U;
    window->lost_packets   = 0U;

    // 防止溢出或非法观测造成错误评分。
    if (lost > samples)
    {
        return 0;
    }

    bad = lost >= 3U &&
          lost >= samples / 200ULL + (samples % 200ULL != 0U ? 1ULL : 0ULL) &&
          (lost >= 2147483648ULL || 4ULL * lost * lost >= samples);

    if (bad)
    {
        return 1;
    }

    return lost == 0U ? -1 : 0;
}

/**
 * @brief 记录参与业务的Cellular周期Probe质量；三业务独立去重。
 */
static void _linkg_switch_verify_collect_cellular_probe(linkg_switch_policy_verify_runtime_t *runtime, const linkg_switch_probe_observation_t probes[LINKG_TRANSPORT_CLASS_COUNT], uint64_t observation_us, uint64_t now_us)
{
    const linkg_switch_probe_observation_t *probe;
    uint32_t                                index;

    for (index = 0U; index < LINKG_TRANSPORT_CLASS_COUNT; index++)
    {
        if ((runtime->class_mask & LINKG_SWITCH_POLICY_CLASS_BIT(index)) == 0U)
        {
            continue;
        }

        probe = &probes[index];
        if (!probe->valid ||
            probe->updated_us <= runtime->started_us ||
            probe->updated_us > runtime->deadline_us ||
            probe->updated_us > observation_us ||
            probe->updated_us > now_us ||
            now_us - probe->updated_us > LINKG_SWITCH_POLICY_VERIFY_PROBE_MAX_AGE_US ||
            probe->updated_us <= runtime->cellular_last_probe_us[index])
        {
            continue;
        }

        runtime->cellular_last_probe_us[index] = probe->updated_us;
        if (!probe->reachable)
        {
            runtime->cellular_probe_unreachable_mask |= LINKG_SWITCH_POLICY_CLASS_BIT(index);
            continue;
        }

        runtime->cellular_last_good_probe_us[index] = probe->updated_us;
        runtime->cellular_rtt_sum_us[index] =
            _linkg_switch_verify_add_u64(runtime->cellular_rtt_sum_us[index], probe->rtt_us);

        if (runtime->cellular_rtt_count[index] != UINT32_MAX)
        {
            runtime->cellular_rtt_count[index]++;
        }
        if (probe->rtt_us > runtime->cellular_max_rtt_us[index])
        {
            runtime->cellular_max_rtt_us[index] = probe->rtt_us;
        }
    }
}

/**
 * @brief 清除当前轮临时负载状态，不影响三秒验证累计统计。
 */
static void _linkg_switch_verify_reset_round(linkg_switch_policy_verify_runtime_t *runtime)
{
    uint32_t class_index;
    uint32_t direction;

    runtime->wifi_pressure_this_round                 = false;
    runtime->wifi_pressure_known_this_round           = false;
    runtime->wifi.overflow_class_mask_this_round      = 0U;
    runtime->cellular.overflow_class_mask_this_round  = 0U;

    for (direction = 0U; direction < LINKG_SWITCH_POLICY_VERIFY_DIRECTION_COUNT; direction++)
    {
        runtime->wifi_hcc[direction].valid_this_round             = false;
        runtime->wifi_hcc[direction].off_delta_this_round         = 0U;
        runtime->wifi_hcc[direction].tx_blocked_this_round        = false;
        runtime->wifi_global_load[direction].valid_this_round    = false;
        runtime->wifi_global_load[direction].overflow_this_round = false;

        for (class_index = 0U; class_index < LINKG_TRANSPORT_CLASS_COUNT; class_index++)
        {
            runtime->wifi.load_valid_this_round[class_index][direction]     = false;
            runtime->cellular.load_valid_this_round[class_index][direction] = false;
        }
    }
}

/**
 * @brief 判断历史有效HCC窗口是否足够新，可用于本轮无线评分的负载排除。
 */
static bool _linkg_switch_verify_hcc_recent(const linkg_switch_policy_verify_hcc_window_t *window, uint64_t now_us)
{
    return window->initialized && window->last_updated_us != 0U &&
           now_us >= window->last_updated_us &&
           now_us - window->last_updated_us <= LINKG_SWITCH_POLICY_VERIFY_OBSERVATION_MAX_AGE_US;
}

/**
 * @brief 判断一方向是否有最近的有效Wi-Fi Load样本，防止把缺失统计当作无拥塞。
 */
static bool _linkg_switch_verify_wifi_load_recent(const linkg_switch_policy_verify_runtime_t *runtime, uint32_t direction, uint64_t now_us)
{
    const linkg_switch_policy_verify_load_window_t *global;
    uint32_t                                       class_index;
    uint64_t                                       updated_us;

    global = &runtime->wifi_global_load[direction];
    updated_us = global->last_updated_us;
    if (global->observed && global->valid_this_round)
    {
        return true;
    }

    // 已建立过基线且来源近期仍有更新，视作有Load覆盖；不使用历史OVF判断本轮压力。
    if (global->observed && updated_us != 0U && now_us >= updated_us &&
        now_us - updated_us <= LINKG_SWITCH_POLICY_VERIFY_OBSERVATION_MAX_AGE_US)
    {
        return true;
    }

    for (class_index = 0U; class_index < LINKG_TRANSPORT_CLASS_COUNT; class_index++)
    {
        if ((runtime->class_mask & LINKG_SWITCH_POLICY_CLASS_BIT(class_index)) == 0U)
        {
            continue;
        }

        updated_us = runtime->wifi.last_load_us[class_index][direction];
        if (runtime->wifi.load_observed[class_index][direction] &&
            updated_us != 0U && now_us >= updated_us &&
            now_us - updated_us <= LINKG_SWITCH_POLICY_VERIFY_OBSERVATION_MAX_AGE_US)
        {
            return true;
        }
    }

    return false;
}

/**
 * @brief 收集RECOVERY + LOSS期间参与业务的Wi-Fi Probe最新可达性。
 *
 * Probe按业务独立去重。最新失败可以覆盖先前成功状态，最新成功也可以
 * 恢复对应业务的可达标记；验证截止时再判断成功结果的新鲜度。
 */
static void _linkg_switch_verify_collect_wifi_probe(linkg_switch_policy_verify_runtime_t *runtime, const linkg_switch_probe_observation_t probes[LINKG_TRANSPORT_CLASS_COUNT], uint64_t observation_us, uint64_t now_us)
{
    const linkg_switch_probe_observation_t *probe;
    uint32_t                                class_index;
    uint32_t                                bit;

    for (class_index = 0U; class_index < LINKG_TRANSPORT_CLASS_COUNT; class_index++)
    {
        bit = LINKG_SWITCH_POLICY_CLASS_BIT(class_index);
        if ((runtime->class_mask & bit) == 0U)
        {
            continue;
        }

        probe = &probes[class_index];
        if (!probe->valid ||
            probe->updated_us <= runtime->started_us ||
            probe->updated_us > runtime->deadline_us ||
            probe->updated_us > observation_us ||
            probe->updated_us > now_us ||
            now_us - probe->updated_us > LINKG_SWITCH_POLICY_VERIFY_PROBE_MAX_AGE_US ||
            probe->updated_us <= runtime->wifi_last_probe_us[class_index])
        {
            continue;
        }

        runtime->wifi_last_probe_us[class_index] = probe->updated_us;
        runtime->wifi_probe_seen_mask          |= bit;

        if (probe->reachable)
        {
            runtime->wifi_last_good_probe_us[class_index] = probe->updated_us;
            runtime->wifi_last_rtt_us[class_index]        = probe->rtt_us;
            runtime->wifi_probe_reachable_mask            |= bit;
            runtime->wifi_rtt_sum_us[class_index] = _linkg_switch_verify_add_u64(runtime->wifi_rtt_sum_us[class_index], probe->rtt_us);

            if (runtime->wifi_rtt_count[class_index] != UINT32_MAX)
            {
                runtime->wifi_rtt_count[class_index]++;
            }
        }
        else
        {
            runtime->wifi_probe_reachable_mask &= ~bit;
        }
    }
}

/**
 * @brief LOSS及RECOVERY + LOSS验证阶段的双链路采样与Wi-Fi恢复积分。
 *
 * 两种验证共用HCC、Load、Wire及Probe采样。
 * LOSS：负载压力减分，无线BAD加分、GOOD减分。
 * RECOVERY：负载压力加分，无线BAD加分、GOOD减分。
 * 本函数不执行截止判决、不修改发送计划。
 */
static void _linkg_switch_verify_collect_loss_common(linkg_switch_policy_verify_runtime_t *runtime, const linkg_switch_observation_t *observation, uint64_t now_us, bool recovery)
{
    const linkg_switch_loss_observation_t *wifi_wire[LINKG_SWITCH_POLICY_VERIFY_DIRECTION_COUNT];
    bool                                   wifi_pressure;
    bool                                   hcc_known;
    bool                                   load_known;
    bool                                   score_enabled;
    int                                    uplink_delta;
    int                                    downlink_delta;
    int                                    score_delta;
    uint32_t                               direction;

    /****************************** 一、采样轮次检查 ******************************/

    // 同一份Observation禁止重复消费或重复更新积分。
    if (observation->collected_us <= runtime->last_processed_observation_us)
    {
        return;
    }

    runtime->last_processed_observation_us = observation->collected_us;
    _linkg_switch_verify_reset_round(runtime);

    /****************************** 二、Wi-Fi HCC及双链路Load采集 ******************************/

    // 优先采集Wi-Fi上下行HCC流控状态。
    _linkg_switch_verify_collect_wifi_hcc(runtime, &observation->wifi.uplink_hcc, LINKG_SWITCH_POLICY_VERIFY_UPLINK, observation->collected_us, now_us);
    _linkg_switch_verify_collect_wifi_hcc(runtime, &observation->wifi.downlink_hcc, LINKG_SWITCH_POLICY_VERIFY_DOWNLINK, observation->collected_us, now_us);

    // 采集Wi-Fi整链路上下行队列溢出。
    _linkg_switch_verify_collect_global_load(runtime, &observation->wifi.loss.uplink_load, LINKG_SWITCH_POLICY_VERIFY_UPLINK, observation->collected_us, now_us);
    _linkg_switch_verify_collect_global_load(runtime, &observation->wifi.loss.downlink_load, LINKG_SWITCH_POLICY_VERIFY_DOWNLINK, observation->collected_us, now_us);

    // 采集Wi-Fi和Cellular三业务上下行Load。
    _linkg_switch_verify_collect_load(runtime, &runtime->wifi, observation->wifi.loss.uplink_load_classes, LINKG_SWITCH_POLICY_VERIFY_UPLINK, observation->collected_us, now_us);
    _linkg_switch_verify_collect_load(runtime, &runtime->wifi, observation->wifi.loss.downlink_load_classes, LINKG_SWITCH_POLICY_VERIFY_DOWNLINK, observation->collected_us, now_us);
    _linkg_switch_verify_collect_load(runtime, &runtime->cellular, observation->cellular.loss.uplink_load_classes, LINKG_SWITCH_POLICY_VERIFY_UPLINK, observation->collected_us, now_us);
    _linkg_switch_verify_collect_load(runtime, &runtime->cellular, observation->cellular.loss.downlink_load_classes, LINKG_SWITCH_POLICY_VERIFY_DOWNLINK, observation->collected_us, now_us);

    /****************************** 三、双链路分类Wire采集 ******************************/

    // 无论本轮Wi-Fi是否存在负载压力，都累计双链路分类Wire供截止时比较。
    _linkg_switch_verify_collect_wire(runtime, &runtime->wifi, observation->wifi.loss.uplink_classes, LINKG_SWITCH_POLICY_VERIFY_UPLINK, observation->collected_us, now_us);
    _linkg_switch_verify_collect_wire(runtime, &runtime->wifi, observation->wifi.loss.downlink_classes, LINKG_SWITCH_POLICY_VERIFY_DOWNLINK, observation->collected_us, now_us);
    _linkg_switch_verify_collect_wire(runtime, &runtime->cellular, observation->cellular.loss.uplink_classes, LINKG_SWITCH_POLICY_VERIFY_UPLINK, observation->collected_us, now_us);
    _linkg_switch_verify_collect_wire(runtime, &runtime->cellular, observation->cellular.loss.downlink_classes, LINKG_SWITCH_POLICY_VERIFY_DOWNLINK, observation->collected_us, now_us);

    /****************************** 四、Wi-Fi负载压力检查 ******************************/

    // 本轮发生整链路或分类队列溢出，优先按负载压力处理。
    wifi_pressure = runtime->wifi.overflow_class_mask_this_round != 0U ||
                    runtime->wifi_global_load[LINKG_SWITCH_POLICY_VERIFY_UPLINK].overflow_this_round ||
                    runtime->wifi_global_load[LINKG_SWITCH_POLICY_VERIFY_DOWNLINK].overflow_this_round;

    // 合并Wi-Fi上下行HCC新增流控事件及当前TX阻塞状态。
    for (direction = 0U; direction < LINKG_SWITCH_POLICY_VERIFY_DIRECTION_COUNT; direction++)
    {
        wifi_pressure = wifi_pressure ||
                        runtime->wifi_hcc[direction].off_delta_this_round != 0U ||
                        runtime->wifi_hcc[direction].tx_blocked_this_round;
    }

    runtime->wifi_pressure_this_round = wifi_pressure;

    /****************************** 五、Wi-Fi负载观测有效性 ******************************/

    // HCC上下行必须存在近期有效观测，才能确认流控状态。
    hcc_known = _linkg_switch_verify_hcc_recent(&runtime->wifi_hcc[LINKG_SWITCH_POLICY_VERIFY_UPLINK], now_us) &&
                _linkg_switch_verify_hcc_recent(&runtime->wifi_hcc[LINKG_SWITCH_POLICY_VERIFY_DOWNLINK], now_us);

    load_known = true;

    // 整链路Wire分别用于上行和下行恢复积分。
    wifi_wire[LINKG_SWITCH_POLICY_VERIFY_UPLINK]   = &observation->wifi.loss.uplink;
    wifi_wire[LINKG_SWITCH_POLICY_VERIFY_DOWNLINK] = &observation->wifi.loss.downlink;

    // 有效Wire方向必须具备近期Load观测，避免错误归因为无线丢包。
    for (direction = 0U; direction < LINKG_SWITCH_POLICY_VERIFY_DIRECTION_COUNT; direction++)
    {
        if (_linkg_switch_verify_loss_sample_valid(wifi_wire[direction], runtime, observation->collected_us, now_us) &&
            !_linkg_switch_verify_wifi_load_recent(runtime, direction, now_us))
        {
            load_known = false;
        }
    }

    runtime->wifi_pressure_known_this_round = hcc_known && load_known;
    score_enabled                           = !wifi_pressure && runtime->wifi_pressure_known_this_round;

    /****************************** 六、Wi-Fi整链路异常积分 ******************************/

    // 负载压力存在或观测不足时，只消费Wire窗口，不执行BAD/GOOD评分。
    uplink_delta   = _linkg_switch_verify_wifi_score_direction(runtime, wifi_wire[LINKG_SWITCH_POLICY_VERIFY_UPLINK], LINKG_SWITCH_POLICY_VERIFY_UPLINK, observation->collected_us, now_us, score_enabled);
    downlink_delta = _linkg_switch_verify_wifi_score_direction(runtime, wifi_wire[LINKG_SWITCH_POLICY_VERIFY_DOWNLINK], LINKG_SWITCH_POLICY_VERIFY_DOWNLINK, observation->collected_us, now_us, score_enabled);

    if (wifi_pressure)
    {
        if (recovery)
        {
            // RECOVERY：负载压力说明Wi-Fi尚未恢复，本轮异常积分加1。
            runtime->wifi_loss_score = _linkg_switch_verify_add_score(
                runtime->wifi_loss_score, 1U);
        }
        else if (runtime->wifi_loss_score > 0U)
        {
            // LOSS：负载压力优先归因，避免误判为无线质量问题。
            runtime->wifi_loss_score--;
        }
    }
    else if (score_enabled)
    {
        // 上下行合并评分：BAD最多+2，GOOD最多-1，未知窗口不变。
        score_delta = uplink_delta + downlink_delta;

        if (score_delta > 0)
        {
            // LOSS迁出与RECOVERY恢复均不设置异常积分上限。
            runtime->wifi_loss_score = _linkg_switch_verify_add_score(runtime->wifi_loss_score, (uint32_t)score_delta);
        }
        else if (score_delta < 0 && runtime->wifi_loss_score > 0U)
        {
            runtime->wifi_loss_score--;

            if (_linkg_switch_verify_is_realtime_loss_recovery(runtime))
            {
                runtime->realtime_loss_good_rounds++;
            }
        }
    }

    /****************************** 七、双链路Probe采集 ******************************/

    // 持续记录Cellular分类Probe，供验证截止后的双链路质量比较。
    _linkg_switch_verify_collect_cellular_probe(runtime, observation->cellular.probe, observation->collected_us, now_us);

    // LOSS及RECOVERY都需要比较两个Path的平均Probe RTT。
    _linkg_switch_verify_collect_wifi_probe(runtime, observation->wifi.probe, observation->collected_us, now_us);
}

/**
 * @brief LOSS迁出验证期间采集双链路质量；负载压力减分。
 */
static void _linkg_switch_verify_collect_loss(linkg_switch_policy_verify_runtime_t *runtime, const linkg_switch_observation_t *observation, uint64_t now_us)
{
    _linkg_switch_verify_collect_loss_common(runtime, observation, now_us, false);
}

/**
 * @brief RECOVERY + LOSS回切验证期间采集双链路质量；负载压力加分。
 *
 * 积分为整链路组级数据，不为每类业务单独维护积分；分类样本单独累计。
 */
static void _linkg_switch_verify_collect_recovery_loss(linkg_switch_policy_verify_runtime_t *runtime, const linkg_switch_observation_t *observation, uint64_t now_us)
{
    _linkg_switch_verify_collect_loss_common(runtime, observation, now_us, true);
}

/**
 * @brief RECOVERY + LOAD期间采集Wi-Fi负载压力及恢复积分。
 *
 * BAD条件：
 * 1. Wi-Fi分类或全局TX队列发生OVF。
 * 2. HCC新增FLOWCTRL_OFF。
 * 3. HCC当前不允许发送。
 * 4. HCC BE队列长度严格大于3。
 *
 * 所有BAD条件使用OR关系，每轮最多加1分。
 * BAD积分无策略上限，GOOD减1分，UNKNOWN不变。
 * OVF历史由采集模块锁存，最终判决时执行硬否决。
 */
static void _linkg_switch_verify_collect_recovery_load(linkg_switch_policy_verify_runtime_t *runtime, const linkg_switch_observation_t *observation, uint64_t now_us)
{
    const linkg_switch_traffic_observation_t  *traffic;
    const linkg_switch_wifi_hcc_observation_t *hcc;
    bool                                       wifi_pressure;
    bool                                       hcc_ready;
    bool                                       traffic_active;
    uint32_t                                   direction;

    /****************************** 一、采样轮次去重 ******************************/

    if (observation->collected_us <= runtime->last_processed_observation_us)
    {
        return;
    }

    runtime->last_processed_observation_us = observation->collected_us;
    _linkg_switch_verify_reset_round(runtime);

    /****************************** 二、Wi-Fi HCC及队列溢出采集 ******************************/

    _linkg_switch_verify_collect_wifi_hcc(runtime, &observation->wifi.uplink_hcc, LINKG_SWITCH_POLICY_VERIFY_UPLINK, observation->collected_us, now_us);
    _linkg_switch_verify_collect_wifi_hcc(runtime, &observation->wifi.downlink_hcc, LINKG_SWITCH_POLICY_VERIFY_DOWNLINK, observation->collected_us, now_us);

    _linkg_switch_verify_collect_global_load(runtime, &observation->wifi.loss.uplink_load, LINKG_SWITCH_POLICY_VERIFY_UPLINK, observation->collected_us, now_us);
    _linkg_switch_verify_collect_global_load(runtime, &observation->wifi.loss.downlink_load, LINKG_SWITCH_POLICY_VERIFY_DOWNLINK, observation->collected_us, now_us);

    _linkg_switch_verify_collect_load(runtime, &runtime->wifi, observation->wifi.loss.uplink_load_classes, LINKG_SWITCH_POLICY_VERIFY_UPLINK, observation->collected_us, now_us);
    _linkg_switch_verify_collect_load(runtime, &runtime->wifi, observation->wifi.loss.downlink_load_classes, LINKG_SWITCH_POLICY_VERIFY_DOWNLINK, observation->collected_us, now_us);

    /****************************** 三、合并本轮负载压力 ******************************/

    // 全局或分类TX Queue Overflow均属于负载BAD。
    wifi_pressure = runtime->wifi.overflow_class_mask_this_round != 0U ||
                    runtime->wifi_global_load[LINKG_SWITCH_POLICY_VERIFY_UPLINK].overflow_this_round ||
                    runtime->wifi_global_load[LINKG_SWITCH_POLICY_VERIFY_DOWNLINK].overflow_this_round;

    // HCC两方向分别判断；使用当前有效样本，不使用历史最大BE水位。
    for (direction = 0U; direction < LINKG_SWITCH_POLICY_VERIFY_DIRECTION_COUNT; direction++)
    {
        hcc = direction == LINKG_SWITCH_POLICY_VERIFY_UPLINK ?
              &observation->wifi.uplink_hcc :
              &observation->wifi.downlink_hcc;

        // 只有本轮成功消费的新HCC样本才允许参与判断。
        if (!runtime->wifi_hcc[direction].valid_this_round)
        {
            continue;
        }

        if (runtime->wifi_hcc[direction].off_delta_this_round != 0U ||
            runtime->wifi_hcc[direction].tx_blocked_this_round ||
            hcc->be_queue_length > LINKG_SWITCH_POLICY_VERIFY_HCC_BE_BAD_THRESHOLD)
        {
            wifi_pressure = true;
        }
    }

    runtime->wifi_pressure_this_round = wifi_pressure;

    /****************************** 四、Wi-Fi实际流量采样 ******************************/

    traffic        = &observation->wifi.traffic;
    traffic_active = false;

    // Wi-Fi Path总流量仅用于确认存在传输活动。
    // 不将控制流量等同于指定业务的USER_DATA。
    if (traffic->valid &&
        traffic->updated_us > runtime->started_us &&
        traffic->updated_us <= runtime->deadline_us &&
        traffic->updated_us <= observation->collected_us &&
        traffic->updated_us <= now_us &&
        now_us - traffic->updated_us <= LINKG_SWITCH_POLICY_VERIFY_OBSERVATION_MAX_AGE_US &&
        traffic->updated_us > runtime->wifi_load_last_traffic_us)
    {
        runtime->wifi_load_last_traffic_us = traffic->updated_us;
        traffic_active = traffic->tx_bps != 0U || traffic->rx_bps != 0U;

        if (traffic_active)
        {
            runtime->wifi_traffic_seen = true;
            runtime->wifi_tx_active |= traffic->tx_bps != 0U;
            runtime->wifi_rx_active |= traffic->rx_bps != 0U;
        }
    }

    /****************************** 五、刷新完整HCC窗口基线 ******************************/

    hcc_ready = runtime->wifi_hcc[LINKG_SWITCH_POLICY_VERIFY_UPLINK].valid_this_round &&
                runtime->wifi_hcc[LINKG_SWITCH_POLICY_VERIFY_DOWNLINK].valid_this_round &&
                runtime->wifi_hcc[LINKG_SWITCH_POLICY_VERIFY_UPLINK].initialized &&
                runtime->wifi_hcc[LINKG_SWITCH_POLICY_VERIFY_DOWNLINK].initialized;

    // 首轮仅建立累计FLOWCTRL_OFF计数基线，不把它当作完整GOOD差分窗口。
    // 当前tx_allowed=false、BE队列过高或OVF等压力仍在本轮立即生效。
    runtime->wifi_pressure_known_this_round = runtime->wifi_load_hcc_primed && hcc_ready;

    if (hcc_ready)
    {
        runtime->wifi_load_hcc_primed = true;
    }
}

/**
 * @brief 同步低优先级LOAD恢复的动态实时保护配置。
 *
 * REALTIME自身恢复、LOSS恢复不改变原验证规则。阈值变化时重新建立
 * 质量积分基线，禁止使用旧阈值积累的实时保护证据。
 */
static void _linkg_switch_verify_update_realtime_guard(linkg_switch_policy_verify_runtime_t *runtime, const linkg_switch_policy_verify_process_params_t *params)
{
    uint32_t threshold_us;
    uint32_t class_index;

    threshold_us = 0U;
    if (runtime->reason == LINKG_SWITCH_POLICY_REASON_RECOVERY &&
        runtime->recovery_reason == LINKG_SWITCH_POLICY_MIGRATION_LOAD &&
        (runtime->class_mask & LINKG_SWITCH_POLICY_CLASS_BIT(LINKG_TRANSPORT_CLASS_REALTIME)) == 0U)
    {
        threshold_us = params->realtime_threshold_us;
    }

    if (threshold_us == runtime->realtime_guard_threshold_us)
    {
        return;
    }

    linkg_switch_realtime_probe_reset(&runtime->realtime_guard_probe);
    runtime->realtime_guard_threshold_us = threshold_us;
    runtime->realtime_guard_started_us   = params->now_us;

    for (class_index = 0U; class_index < LINKG_TRANSPORT_CLASS_COUNT; class_index++)
    {
        if ((runtime->class_mask & LINKG_SWITCH_POLICY_CLASS_BIT(class_index)) != 0U)
        {
            runtime->wifi_load_score[class_index] = LINKG_SWITCH_POLICY_VERIFY_ENTER_SCORE;
        }
    }
}

/**
 * @brief 非阻塞处理LOAD恢复阶段各业务的单包Probe。
 *
 * 每轮依次完成：
 * 1. 查询上一包Probe结果并更新统计。
 * 2. 结合Probe和HCC结果更新恢复积分。
 * 3. 满足发送条件时提交下一包Probe。
 *
 * 各业务独立维护Probe和积分，最终由截止判决执行整组恢复。
 */
static void _linkg_switch_verify_process_recovery_load_probe(linkg_switch_policy_verify_runtime_t *runtime, const linkg_switch_policy_verify_process_params_t *params, bool observation_advanced, bool allow_quality_score)
{
    linkg_path_probe_async_result_t result;
    uint32_t                        class_index;
    uint32_t                        bit;
    uint64_t                        handle;
    bool                            hcc_good;
    bool                            pressure;
    bool                            traffic_active;
    bool                            class_active;
    bool                            probe_ack;
    bool                            probe_bad;
    bool                            realtime_loss;
    bool                            realtime_required;
    bool                            realtime_bad;
    bool                            realtime_good;
    int                             ret;

    /****************************** 一、本轮HCC质量条件 ******************************/

    // 仅允许截止前的新Observation参与HCC质量评分。
    realtime_loss = _linkg_switch_verify_is_realtime_loss_recovery(runtime);
    hcc_good = allow_quality_score && observation_advanced && runtime->wifi_pressure_known_this_round;
    pressure = allow_quality_score && observation_advanced && runtime->wifi_pressure_this_round;

    realtime_required = runtime->realtime_guard_threshold_us != 0U;
    realtime_bad      = false;
    realtime_good     = false;

    if (realtime_required)
    {
        linkg_switch_realtime_probe_result_t evidence;

        evidence = linkg_switch_realtime_probe_process(&runtime->realtime_guard_probe,
            runtime->peer_node_id, runtime->wifi_link_id, runtime->realtime_guard_threshold_us,
            runtime->realtime_guard_started_us, runtime->deadline_us, params->now_us);
        realtime_bad  = evidence == LINKG_SWITCH_REALTIME_PROBE_BAD;
        realtime_good = evidence == LINKG_SWITCH_REALTIME_PROBE_GOOD;
    }

    /****************************** 二、逐业务处理异步Probe ******************************/

    for (class_index = 0U; class_index < LINKG_TRANSPORT_CLASS_COUNT; class_index++)
    {
        bit = LINKG_SWITCH_POLICY_CLASS_BIT(class_index);

        // 只处理当前恢复事务涉及的业务。
        if ((runtime->class_mask & bit) == 0U)
        {
            continue;
        }

        probe_ack = false;
        probe_bad = false;
        handle    = runtime->wifi_load_probe_handle[class_index];

        /****************************** 1. 查询上一包Probe ******************************/

        if (handle != 0U)
        {
            memset(&result, 0, sizeof(result));
            ret = linkg_path_probe_async_poll(handle, &result);

            if (ret == 0 && result.state != LINKG_PATH_PROBE_ASYNC_PENDING)
            {
                // 请求已进入终态，释放本业务handle。
                runtime->wifi_load_probe_handle[class_index] = 0U;

                switch (result.state)
                {
                    /****************************** ACK结果 ******************************/

                    case LINKG_PATH_PROBE_ASYNC_ACK:
                    {
                        // 检查业务身份、发送时间和完成时间。
                        if (result.traffic_class != (linkg_transport_class_t)class_index ||
                            result.sent_us < runtime->started_us ||
                            result.completed_us < result.sent_us)
                        {
                            runtime->wifi_load_probe_invalid_mask |= bit;
                            break;
                        }

                        // 截止后完成的ACK不参与本次验证。
                        if (result.completed_us > runtime->deadline_us)
                        {
                            runtime->wifi_load_probe_invalid_mask |= bit;
                            break;
                        }

                        // ACK计入网络终态样本，按业务独立判断RTT是否合格。
                        runtime->wifi_load_probe_count[class_index]++;
                        probe_bad = result.rtt_us >= _linkg_switch_verify_recovery_rtt_limit_us(class_index);
                        probe_ack = !probe_bad;

                        if (probe_ack)
                        {
                            runtime->wifi_load_probe_ack_count[class_index]++;
                            runtime->wifi_load_probe_last_ack_us[class_index] = result.completed_us;
                        }

                        break;
                    }

                    /****************************** TIMEOUT结果 ******************************/

                    case LINKG_PATH_PROBE_ASYNC_TIMEOUT:
                    {
                        // 检查业务身份及实际发送时间。
                        if (result.traffic_class != (linkg_transport_class_t)class_index ||
                            result.sent_us < runtime->started_us ||
                            result.completed_us < result.sent_us)
                        {
                            runtime->wifi_load_probe_invalid_mask |= bit;
                            break;
                        }

                        // 以发送时间加200ms确定逻辑超时是否属于验证窗口。
                        // Worker延迟处理不能导致截止前的TIMEOUT漏加分。
                        if (result.sent_us <= runtime->deadline_us &&
                            runtime->deadline_us - result.sent_us >=
                                (uint64_t)LINKG_SWITCH_POLICY_VERIFY_LOAD_PROBE_TIMEOUT_MS * 1000ULL)
                        {
                            runtime->wifi_load_probe_count[class_index]++;
                            probe_bad = true;
                        }

                        break;
                    }

                    /****************************** 其他终态 ******************************/

                    case LINKG_PATH_PROBE_ASYNC_CANCELED:
                    {
                        runtime->wifi_load_probe_invalid_mask |= bit;
                        break;
                    }

                    case LINKG_PATH_PROBE_ASYNC_SEND_FAILED:
                    default:
                    {
                        // 本地发送失败不计入网络BAD或GOOD。
                        break;
                    }
                }

                // 补充通道只接受连续的合格ACK，任何其他终态均中断连续性。
                if (realtime_loss)
                {
                    if (probe_ack)
                    {
                        if (runtime->realtime_loss_probe_streak < UINT32_MAX)
                        {
                            runtime->realtime_loss_probe_streak++;
                        }
                    }
                    else
                    {
                        runtime->realtime_loss_probe_streak = 0U;
                        runtime->wifi_load_probe_last_ack_us[class_index] = 0U;
                    }
                }
            }
            else if (ret != 0)
            {
                if (realtime_loss)
                {
                    runtime->realtime_loss_probe_streak = 0U;
                }

                // Probe句柄失效，禁止继续使用该类别的历史质量证据。
                runtime->wifi_load_probe_invalid_mask |= bit;
                runtime->wifi_load_probe_handle[class_index] = 0U;

                (void)linkg_path_probe_async_cancel(handle);
            }
        }

        /****************************** 2. 更新本业务恢复积分 ******************************/

        // REALTIME最新网络结果异常时，历史合格ACK不能作为最终恢复证据。
        if (class_index == LINKG_TRANSPORT_CLASS_REALTIME && probe_bad)
        {
            runtime->wifi_load_probe_last_ack_us[class_index] = 0U;
        }

        // REALTIME LOSS补充Probe不改变原有Wire积分，也不更新LOAD积分。
        // 网络BAD优先；同轮HCC压力和Probe异常最多加1分。
        // 截止前已形成的Probe BAD不受当前HCC采样窗口限制。
        if (!realtime_loss && (probe_bad || pressure || realtime_bad))
        {
            runtime->wifi_load_score[class_index] = _linkg_switch_verify_add_score(runtime->wifi_load_score[class_index], 1U);
        }
        else if (!realtime_loss && allow_quality_score)
        {
            // 判断本业务是否存在真实USER_DATA活动。
            class_active = (params->active_class_mask & bit) != 0U;

            // Wi-Fi Path近期是否存在有效流量观测。
            traffic_active = runtime->wifi_traffic_seen &&
                             runtime->wifi_load_last_traffic_us != 0U &&
                             params->now_us >= runtime->wifi_load_last_traffic_us &&
                             params->now_us - runtime->wifi_load_last_traffic_us <=
                                 LINKG_SWITCH_POLICY_VERIFY_OBSERVATION_MAX_AGE_US;

            // ACK合格、HCC正常且业务条件满足才允许减1分。
            // 没有USER_DATA的随迁业务仍可凭Probe通过验证。
            if (probe_ack && hcc_good && params->activity_valid &&
                (!realtime_required || realtime_good) &&
                (!class_active || traffic_active) &&
                runtime->wifi_load_score[class_index] > 0U)
            {
                runtime->wifi_load_score[class_index]--;
            }
        }

        /****************************** 3. 提交下一包Probe ******************************/

        // 要求无在途请求、链路未失效、窗口剩余时间足够。
        // 相邻两次成功提交至少间隔250ms。
        if (runtime->wifi_load_probe_handle[class_index] == 0U &&
            (runtime->wifi_load_probe_invalid_mask & bit) == 0U &&
            params->now_us < runtime->deadline_us &&
            runtime->deadline_us - params->now_us >
                (uint64_t)LINKG_SWITCH_POLICY_VERIFY_LOAD_PROBE_TIMEOUT_MS * 1000U &&
            (runtime->wifi_load_probe_last_submit_us[class_index] == 0U ||
             (params->now_us >= runtime->wifi_load_probe_last_submit_us[class_index] &&
              params->now_us - runtime->wifi_load_probe_last_submit_us[class_index] >=
                  LINKG_SWITCH_POLICY_VERIFY_LOAD_PROBE_PERIOD_US)))
        {
            uint64_t new_handle = 0U;

            ret = linkg_path_probe_async_submit(runtime->peer_node_id, runtime->wifi_link_id, (linkg_transport_class_t)class_index, LINKG_SWITCH_POLICY_VERIFY_LOAD_PROBE_TIMEOUT_MS, &new_handle);

            if (ret == 0)
            {
                runtime->wifi_load_probe_handle[class_index] = new_handle;
                runtime->wifi_load_probe_last_submit_us[class_index] = params->now_us;
            }
            else if (ret == -ESTALE || ret == -ENETDOWN || ret == -ENODEV)
            {
                runtime->wifi_load_probe_invalid_mask |= bit;
            }

            // -EBUSY等临时错误不计入网络BAD，下一轮继续尝试。
        }
    }
}


/**
 * @brief 检查LOAD恢复期间是否已确认队列溢出。
 */
static bool _linkg_switch_verify_recovery_load_overflow(const linkg_switch_policy_verify_runtime_t *runtime)
{
    return runtime->wifi.queue_overflow ||
           runtime->wifi_global_load[LINKG_SWITCH_POLICY_VERIFY_UPLINK].overflow_seen ||
           runtime->wifi_global_load[LINKG_SWITCH_POLICY_VERIFY_DOWNLINK].overflow_seen;
}

/**
 * @brief RECOVERY + LOAD逐类别确认是否满足Wi-Fi恢复条件。
 *
 * OVF硬否决；每一类须有足够本类Probe网络样本、最近ACK和低于score_limit的积分。
 */
static linkg_switch_policy_verify_result_t _linkg_switch_verify_decide_recovery_load(const linkg_switch_policy_verify_runtime_t *runtime, const linkg_switch_policy_verify_process_params_t *params, uint32_t score_limit)
{
    uint64_t now_us;
    uint32_t class_index;
    uint32_t bit;

    now_us = params->now_us;

    // 保护开启且REALTIME活跃时，成功必须具有本验证期的新鲜合格实时ACK。
    if (runtime->realtime_guard_threshold_us != 0U &&
        (runtime->realtime_guard_probe.last_good_us == 0U ||
         runtime->realtime_guard_probe.last_good_us < runtime->realtime_guard_started_us ||
         runtime->realtime_guard_probe.last_good_us > now_us ||
         now_us - runtime->realtime_guard_probe.last_good_us > LINKG_SWITCH_REALTIME_PROBE_ACK_AGE_US))
    {
        return LINKG_SWITCH_POLICY_VERIFY_CELLULAR;
    }

    /****************************** 一、硬故障及观测条件 ******************************/

    if (runtime->path_interrupted ||
        runtime->wifi_load_probe_invalid_mask != 0U ||
        _linkg_switch_verify_recovery_load_overflow(runtime) ||
        !runtime->class_activity_valid ||
        !params->activity_valid ||
        !_linkg_switch_verify_hcc_recent(&runtime->wifi_hcc[LINKG_SWITCH_POLICY_VERIFY_UPLINK], now_us) ||
        !_linkg_switch_verify_hcc_recent(&runtime->wifi_hcc[LINKG_SWITCH_POLICY_VERIFY_DOWNLINK], now_us))
    {
        return LINKG_SWITCH_POLICY_VERIFY_CELLULAR;
    }

    /****************************** 二、逐业务独立判决 ******************************/

    for (class_index = 0U; class_index < LINKG_TRANSPORT_CLASS_COUNT; class_index++)
    {
        bit = LINKG_SWITCH_POLICY_CLASS_BIT(class_index);
        if ((runtime->class_mask & bit) == 0U)
        {
            continue;
        }

        // class_mask中的每一类均独立通过；闲置DATA不要求存在真实DATA业务。
        // 但如果某类当前活跃，则要求观察到Wi-Fi近期承载实际流量。
        if (((params->active_class_mask & bit) != 0U &&
             (!runtime->wifi_traffic_seen ||
              runtime->wifi_load_last_traffic_us == 0U ||
              now_us < runtime->wifi_load_last_traffic_us ||
              now_us - runtime->wifi_load_last_traffic_us >
                  LINKG_SWITCH_POLICY_VERIFY_OBSERVATION_MAX_AGE_US)) ||
            runtime->wifi_load_probe_count[class_index] < LINKG_SWITCH_POLICY_VERIFY_LOAD_MIN_SAMPLES ||
            runtime->wifi_load_probe_ack_count[class_index] == 0U ||
            runtime->wifi_load_score[class_index] >= score_limit ||
            runtime->wifi_load_probe_last_ack_us[class_index] == 0U ||
            runtime->wifi_load_probe_last_ack_us[class_index] > now_us ||
            now_us - runtime->wifi_load_probe_last_ack_us[class_index] > LINKG_SWITCH_POLICY_VERIFY_LOAD_ACK_MAX_AGE_US)
        {
            return LINKG_SWITCH_POLICY_VERIFY_CELLULAR;
        }
    }

    return LINKG_SWITCH_POLICY_VERIFY_WIFI;
}

/**
 * @brief 判断LOAD恢复是否具备提前退出条件。
 *
 * 任一参与业务达到8分或确认OVF时提前失败。
 * 所有参与业务积分归零且满足原有恢复条件时提前成功，其他情况继续验证。
 */
static linkg_switch_policy_verify_result_t _linkg_switch_verify_recovery_load_early(const linkg_switch_policy_verify_runtime_t *runtime, const linkg_switch_policy_verify_process_params_t *params)
{
    uint32_t class_index;

    if (_linkg_switch_verify_recovery_load_overflow(runtime))
    {
        return LINKG_SWITCH_POLICY_VERIFY_CELLULAR;
    }

    for (class_index = 0U; class_index < LINKG_TRANSPORT_CLASS_COUNT; class_index++)
    {
        if ((runtime->class_mask & LINKG_SWITCH_POLICY_CLASS_BIT(class_index)) != 0U &&
            runtime->wifi_load_score[class_index] >= LINKG_SWITCH_POLICY_VERIFY_LOAD_ABORT_SCORE)
        {
            return LINKG_SWITCH_POLICY_VERIFY_CELLULAR;
        }
    }

    // 提前成功必须满足积分归零及原有全部质量条件。
    if (_linkg_switch_verify_decide_recovery_load(runtime, params, 1U) == LINKG_SWITCH_POLICY_VERIFY_WIFI)
    {
        return LINKG_SWITCH_POLICY_VERIFY_WIFI;
    }

    return LINKG_SWITCH_POLICY_VERIFY_NONE;
}

/****************************** LOSS分类截止判决 ******************************/

/**
 * @brief 检查某业务的最近一次Probe是否仍可达，并读取验证期平均RTT。
 *
 * 最新失败会覆盖历史成功资格；平均值由验证期所有有效成功Probe组成。
 */
static bool _linkg_switch_verify_probe_average(const linkg_switch_policy_verify_runtime_t *runtime, uint32_t class_index, bool wifi, uint64_t now_us, uint64_t *average_rtt_us)
{
    uint64_t last_probe_us;
    uint64_t last_good_us;
    uint64_t rtt_sum_us;
    uint32_t rtt_count;

    if (wifi)
    {
        last_probe_us = runtime->wifi_last_probe_us[class_index];
        last_good_us  = runtime->wifi_last_good_probe_us[class_index];
        rtt_sum_us    = runtime->wifi_rtt_sum_us[class_index];
        rtt_count     = runtime->wifi_rtt_count[class_index];

        if ((runtime->wifi_probe_reachable_mask & LINKG_SWITCH_POLICY_CLASS_BIT(class_index)) == 0U)
        {
            return false;
        }
    }
    else
    {
        last_probe_us = runtime->cellular_last_probe_us[class_index];
        last_good_us  = runtime->cellular_last_good_probe_us[class_index];
        rtt_sum_us    = runtime->cellular_rtt_sum_us[class_index];
        rtt_count     = runtime->cellular_rtt_count[class_index];
    }

    if (last_good_us == 0U || last_good_us != last_probe_us ||
        last_good_us > now_us ||
        now_us - last_good_us > LINKG_SWITCH_POLICY_VERIFY_PROBE_MAX_AGE_US ||
        rtt_count == 0U)
    {
        return false;
    }

    *average_rtt_us = rtt_sum_us / rtt_count;
    return true;
}

/**
 * @brief 检查REALTIME无线质量恢复的绝对RTT条件。
 *
 * 平均RTT及最后一次成功RTT均使用验证窗口内已接受的Probe。
 * 当前Observation仅由外层用于检查Link连续性及可用性。
 */
static bool _linkg_switch_verify_realtime_loss_ready(const linkg_switch_policy_verify_runtime_t *runtime, uint64_t now_us)
{
    uint64_t average_rtt_us;
    uint32_t rtt_limit_us;

    rtt_limit_us = _linkg_switch_verify_recovery_rtt_limit_us(LINKG_TRANSPORT_CLASS_REALTIME);

    // 最新窗口内Probe必须成功且未过期，历史成功不能覆盖最新失败。
    if (!_linkg_switch_verify_probe_average(runtime, LINKG_TRANSPORT_CLASS_REALTIME, true, now_us, &average_rtt_us))
    {
        return false;
    }

    // 使用同一验证窗口的平均RTT及最近一次成功RTT完成判决。
    return average_rtt_us < rtt_limit_us &&
           runtime->wifi_last_rtt_us[LINKG_TRANSPORT_CLASS_REALTIME] < rtt_limit_us;
}

/**
 * @brief REALTIME LOSS样本不足时使用独立主动Probe补充恢复证据。
 *
 * 仅补足未形成GOOD轮次的证据，不覆盖已确认Wire丢包或HCC/OVF压力。
 * 所有质量证据均来自同一验证窗口，保留原有绝对及相对RTT要求。
 */
static bool _linkg_switch_verify_realtime_loss_supplement_ready(const linkg_switch_policy_verify_runtime_t *runtime, const linkg_switch_policy_verify_process_params_t *params)
{
    uint64_t wifi_rtt_us;
    uint64_t cellular_rtt_us;
    uint64_t last_ack_us;
    uint64_t load_updated_us;
    uint32_t direction;
    uint32_t class_index;

    class_index = LINKG_TRANSPORT_CLASS_REALTIME;
    last_ack_us = runtime->wifi_load_probe_last_ack_us[class_index];

    if (!_linkg_switch_verify_is_realtime_loss_recovery(runtime) ||
        runtime->realtime_loss_good_rounds >= LINKG_SWITCH_POLICY_VERIFY_ENTER_SCORE ||
        runtime->wifi_loss_score != LINKG_SWITCH_POLICY_VERIFY_ENTER_SCORE - runtime->realtime_loss_good_rounds ||
        runtime->realtime_loss_wire_lost_seen ||
        runtime->path_interrupted ||
        _linkg_switch_verify_recovery_load_overflow(runtime) ||
        runtime->wifi_load_probe_invalid_mask != 0U ||
        runtime->wifi_load_probe_handle[class_index] != 0U ||
        runtime->realtime_loss_probe_streak < LINKG_SWITCH_POLICY_VERIFY_LOAD_MIN_SAMPLES ||
        last_ack_us == 0U || last_ack_us > params->now_us ||
        params->now_us - last_ack_us > LINKG_SWITCH_POLICY_VERIFY_LOAD_ACK_MAX_AGE_US ||
        !runtime->class_activity_valid || !params->activity_valid)
    {
        return false;
    }

    // 双向HCC必须具有有效增量基线，且验证期没有流控、TX阻塞或确认丢包。
    for (direction = 0U; direction < LINKG_SWITCH_POLICY_VERIFY_DIRECTION_COUNT; direction++)
    {
        // 取已建立有效Load窗口的最新源时刻，截止时不依赖上一轮valid标记。
        load_updated_us = runtime->wifi_global_load[direction].observed ?
                          runtime->wifi_global_load[direction].last_updated_us : 0U;
        if (runtime->wifi.load_observed[class_index][direction] &&
            runtime->wifi.last_load_us[class_index][direction] > load_updated_us)
        {
            load_updated_us = runtime->wifi.last_load_us[class_index][direction];
        }

        if ((runtime->realtime_loss_hcc_diff_mask & (1U << direction)) == 0U ||
            !_linkg_switch_verify_hcc_recent(&runtime->wifi_hcc[direction], params->now_us) ||
            load_updated_us == 0U || load_updated_us > params->now_us ||
            params->now_us - load_updated_us > LINKG_SWITCH_POLICY_VERIFY_OBSERVATION_MAX_AGE_US ||
            runtime->wifi_hcc[direction].off_events != 0U ||
            runtime->wifi_hcc[direction].tx_blocked_seen ||
            runtime->wifi.lost_packets[class_index][direction] != 0U)
        {
            return false;
        }
    }

    // 保留窗口内Wi-Fi平均/最近RTT及双链路相对RTT约束。
    return _linkg_switch_verify_realtime_loss_ready(runtime, params->now_us) &&
           _linkg_switch_verify_probe_average(runtime, class_index, true, params->now_us, &wifi_rtt_us) &&
           _linkg_switch_verify_probe_average(runtime, class_index, false, params->now_us, &cellular_rtt_us) &&
           wifi_rtt_us < cellular_rtt_us;
}

/**
 * @brief 计算一个Path指定业务的上下行综合丢包率（0~1）。
 *
 * 综合损失=1-(1-Load丢包率)*(1-Wire丢包率)。
 * 全部发送尝试均因Queue Overflow丢弃时允许没有Wire样本。
 * 其他方向要求Wire/Load均有样本，最终取两方向较差值。
 * 不要求精准端到端对齐，但不能把缺失样本视为零丢包。
 */
static bool _linkg_switch_verify_class_loss_rate(const linkg_switch_policy_verify_path_t *path, uint32_t class_index, double *loss_rate)
{
    uint64_t wire_samples;
    uint64_t wire_lost;
    uint64_t load_samples;
    uint64_t load_lost;
    uint64_t total_wire_samples;
    uint64_t total_load_samples;
    double   wire_rate;
    double   load_rate;
    double   combined;
    double   worst;
    bool     observed;
    uint32_t direction;

    total_wire_samples = 0U;
    total_load_samples = 0U;
    worst              = 0.0;
    observed           = false;

    for (direction = 0U; direction < LINKG_SWITCH_POLICY_VERIFY_DIRECTION_COUNT; direction++)
    {
        // Load累计确认此方向全部发送尝试均已OVF时，Wire无包可观察。
        // 只要Load样本达到最低门槛，即可确认该方向综合丢包率100%。
        load_samples = path->load_sample_packets[class_index][direction];
        load_lost    = path->load_lost_packets[class_index][direction];
        if (load_samples >= LINKG_SWITCH_POLICY_VERIFY_COMPARE_MIN_SAMPLES &&
            load_lost == load_samples)
        {
            *loss_rate = 1.0;
            return true;
        }

        wire_samples = path->sample_packets[class_index][direction];
        wire_lost    = path->lost_packets[class_index][direction];
        load_samples = path->load_sample_packets[class_index][direction];
        load_lost    = path->load_lost_packets[class_index][direction];

        if (wire_samples == 0U && load_samples == 0U)
        {
            continue;
        }

        if (wire_samples == 0U || load_samples == 0U ||
            wire_lost > wire_samples || load_lost > load_samples)
        {
            return false;
        }

        total_wire_samples = _linkg_switch_verify_add_u64(total_wire_samples, wire_samples);
        total_load_samples = _linkg_switch_verify_add_u64(total_load_samples, load_samples);

        wire_rate = (double)wire_lost / (double)wire_samples;
        load_rate = (double)load_lost / (double)load_samples;
        combined  = load_rate + wire_rate - load_rate * wire_rate;

        if (!observed || combined > worst)
        {
            worst = combined;
        }

        observed = true;
    }

    if (!observed || total_wire_samples < LINKG_SWITCH_POLICY_VERIFY_COMPARE_MIN_SAMPLES ||
        total_load_samples < LINKG_SWITCH_POLICY_VERIFY_COMPARE_MIN_SAMPLES)
    {
        return false;
    }

    *loss_rate = worst;
    return true;
}

/**
 * @brief 逐业务判定Wi-Fi或Cellular的可用质量目标。
 *
 * LOSS：保留Wi-Fi不需要Probe；仅选择Cellular时要求其平均RTT<250ms。
 * RECOVERY + LOSS：恢复Wi-Fi必须平均Probe RTT严格低于Cellular；
 * 维持Cellular只要求其平均Probe RTT<250ms。
 * 积分<3时不要求分类Wire比较。
 */
static linkg_switch_policy_verify_result_t _linkg_switch_verify_decide_active_class(linkg_switch_policy_verify_runtime_t *runtime, uint32_t class_index, uint64_t now_us)
{
    uint64_t wifi_rtt_us;
    uint64_t cellular_rtt_us;
    double   wifi_loss_rate;
    double   cellular_loss_rate;
    bool     recovery;
    bool     wifi_probe_ok;
    bool     cellular_probe_ok;
    bool     wifi_allowed;
    bool     cellular_allowed;
    bool     wifi_quality_known;
    bool     cellular_quality_known;

    recovery        = runtime->reason == LINKG_SWITCH_POLICY_REASON_RECOVERY;
    wifi_rtt_us     = 0U;
    cellular_rtt_us = 0U;

    // LOSS迁出无需Wi-Fi Probe：正在承载的Wi-Fi本身是保守目标。
    cellular_probe_ok = _linkg_switch_verify_probe_average(runtime, class_index, false, now_us, &cellular_rtt_us);
    cellular_allowed  = cellular_probe_ok && cellular_rtt_us < LINKG_SWITCH_POLICY_VERIFY_RTT_LIMIT_US;
    wifi_allowed      = true;

    if (recovery)
    {
        // 仅RECOVERY回切要求Wi-Fi平均Probe RTT严格小于Cellular。
        wifi_probe_ok = _linkg_switch_verify_probe_average(runtime, class_index, true, now_us, &wifi_rtt_us);
        wifi_allowed  = wifi_probe_ok && cellular_probe_ok && wifi_rtt_us < cellular_rtt_us;
    }

    if (runtime->wifi_loss_score < LINKG_SWITCH_POLICY_VERIFY_RECOVER_SCORE)
    {
        if (wifi_allowed)
        {
            return LINKG_SWITCH_POLICY_VERIFY_WIFI;
        }

        return cellular_allowed ? LINKG_SWITCH_POLICY_VERIFY_CELLULAR : LINKG_SWITCH_POLICY_VERIFY_INCONCLUSIVE;
    }

    wifi_quality_known = _linkg_switch_verify_class_loss_rate(&runtime->wifi, class_index, &wifi_loss_rate);
    cellular_quality_known = _linkg_switch_verify_class_loss_rate(&runtime->cellular, class_index, &cellular_loss_rate);

    if (!wifi_quality_known || !cellular_quality_known)
    {
        // LOSS样本不足不迁出；RECOVERY没有足够Wi-Fi恢复证据时维持Cellular。
        if (!recovery)
        {
            return LINKG_SWITCH_POLICY_VERIFY_WIFI;
        }

        return cellular_allowed ? LINKG_SWITCH_POLICY_VERIFY_CELLULAR : LINKG_SWITCH_POLICY_VERIFY_INCONCLUSIVE;
    }

    if (cellular_loss_rate < wifi_loss_rate && cellular_allowed)
    {
        return LINKG_SWITCH_POLICY_VERIFY_CELLULAR;
    }

    if (wifi_allowed)
    {
        return LINKG_SWITCH_POLICY_VERIFY_WIFI;
    }

    return cellular_allowed ? LINKG_SWITCH_POLICY_VERIFY_CELLULAR : LINKG_SWITCH_POLICY_VERIFY_INCONCLUSIVE;
}

/**
 * @brief 按REALTIME、VIDEO、DATA对本次参与的业务形成完整分类结果。
 *
 * 已确认空闲的业务直接选择Wi-Fi，不比较丢包或Probe，也不阻止后续。
 * 高优先级一旦选择Cellular，低优先级参与业务无条件跟随。
 * 未知活跃性不能当空闲，分类证据不充分时返回INCONCLUSIVE。
 */
static linkg_switch_policy_verify_result_t _linkg_switch_verify_decide_loss_classes(linkg_switch_policy_verify_runtime_t *runtime, uint64_t now_us)
{
    linkg_switch_policy_verify_result_t choice;
    uint32_t                             class_index;
    uint32_t                             bit;
    bool                                 force_cellular;
    bool                                 recovery;

    runtime->wifi_target_mask        = 0U;
    runtime->cellular_target_mask    = 0U;
    runtime->comparable_class_mask   = 0U;
    runtime->cellular_preferred_mask = 0U;

    // 不允许将Transport统计读取失败解释为全部业务空闲。
    if (!runtime->class_activity_valid)
    {
        return LINKG_SWITCH_POLICY_VERIFY_INCONCLUSIVE;
    }

    recovery       = runtime->reason == LINKG_SWITCH_POLICY_REASON_RECOVERY;
    force_cellular = false;

    for (class_index = 0U; class_index < LINKG_TRANSPORT_CLASS_COUNT; class_index++)
    {
        bit = LINKG_SWITCH_POLICY_CLASS_BIT(class_index);
        if ((runtime->class_mask & bit) == 0U)
        {
            continue;
        }

        if (force_cellular)
        {
            runtime->cellular_target_mask |= bit;
            continue;
        }

        // 确认无USER_DATA的高优先级业务不阻挡低优先级恢复。
        if ((runtime->active_class_mask & bit) == 0U)
        {
            runtime->wifi_target_mask |= bit;
            continue;
        }

        choice = _linkg_switch_verify_decide_active_class(runtime, class_index, now_us);

        if (choice == LINKG_SWITCH_POLICY_VERIFY_INCONCLUSIVE)
        {
            // 不确定只回退当前类别，而非抛弃整组已知分类结果。
            // LOSS保留原Wi-Fi；RECOVERY保留原Cellular。
            choice = recovery ? LINKG_SWITCH_POLICY_VERIFY_CELLULAR : LINKG_SWITCH_POLICY_VERIFY_WIFI;
        }
        else
        {
            // 表示此类已产生明确可用的判决，不代表必然进行过Wire比较。
            runtime->comparable_class_mask |= bit;
        }

        if (choice == LINKG_SWITCH_POLICY_VERIFY_CELLULAR)
        {
            runtime->cellular_target_mask |= bit;
            // 包括保守维持Cellular，后续参与业务须遵循QoS级联。
            force_cellular = true;
        }
        else
        {
            runtime->wifi_target_mask |= bit;
        }
    }

    if (runtime->wifi_target_mask == runtime->class_mask)
    {
        return LINKG_SWITCH_POLICY_VERIFY_WIFI;
    }

    if (runtime->cellular_target_mask == runtime->class_mask)
    {
        return LINKG_SWITCH_POLICY_VERIFY_CELLULAR;
    }

    return LINKG_SWITCH_POLICY_VERIFY_MIXED;
}

/**
 * @brief 周期处理双链路质量验证并交付验证结果。
 *
 * 验证期间持续采集链路观测，LOAD恢复可提前结束，其他质量判决在截止时间执行。
 * 最终结果只计算一次，并持续交付VERIFY_DONE直至Operation消费。
 */
int linkg_switch_policy_verify_process(linkg_switch_policy_verify_runtime_t *runtime, const linkg_switch_policy_verify_process_params_t *params, linkg_switch_policy_verify_process_output_t *output)
{
    const linkg_switch_observation_t    *observation;
    linkg_switch_policy_verify_result_t early_result;
    bool                                observation_current;
    bool                                observation_sample_eligible;
    bool                                paths_usable;
    bool                                wifi_link_changed;
    bool                                cellular_link_changed;
    bool                                load_observation_advanced;


    /****************************** 一、参数与会话检查 ******************************/

    // 检查输入参数。
    if (runtime == NULL || params == NULL || output == NULL ||
        params->observation == NULL || params->now_us == 0U)
    {
        return -EINVAL;
    }

    // 清空本轮事件输出，避免保留上次调用的结果。
    memset(output, 0, sizeof(*output));

    // 当前没有活动验证会话，无需处理。
    if (!runtime->active)
    {
        return 0;
    }

    // 拒绝其他Peer的观测或早于验证启动时间的调用。
    if (params->observation->peer_node_id != runtime->peer_node_id ||
        params->now_us < runtime->started_us)
    {
        return -ESTALE;
    }

    // 已固定结果直接重复交付，不重新采样或计算。
    if (runtime->result_pending)
    {
        _linkg_switch_verify_fill_event(runtime, &output->event);
        output->event_ready = true;
        return 0;
    }


    /****************************** 二、观测与链路检查 ******************************/

    observation = params->observation;

    // 当前链路存活检查与截止前质量采样分别判定。
    // 截止后的新Observation不能计入积分，但必须用于校验Link仍然连续、可用。
    observation_current = observation->valid &&
                          observation->peer_node_id == runtime->peer_node_id &&
                          observation->collected_us != 0U &&
                          observation->collected_us <= params->now_us &&
                          params->now_us - observation->collected_us <=
                              LINKG_SWITCH_POLICY_VERIFY_OBSERVATION_MAX_AGE_US;

    observation_sample_eligible = observation_current &&
                                  observation->collected_us > runtime->started_us &&
                                  observation->collected_us <= runtime->deadline_us;

    paths_usable = false;

    if (observation_current)
    {
        /****************************** Link实例连续性 ******************************/

        // 仅将已确认的新Link实例视为变化，UNKNOWN状态下的无效ID不直接判定断链。
        wifi_link_changed     = observation->wifi.link_id != LINKG_LINK_ID_INVALID && observation->wifi.link_id != runtime->wifi_link_id;
        cellular_link_changed = observation->cellular.link_id != LINKG_LINK_ID_INVALID && observation->cellular.link_id != runtime->cellular_link_id;

        if (wifi_link_changed || cellular_link_changed)
        {
            // 原始Link实例已经改变，旧验证样本不能继续用于本次质量判断。
            runtime->path_interrupted = true;

            _linkg_switch_verify_finish(runtime, LINKG_SWITCH_POLICY_VERIFY_INCONCLUSIVE, params->now_us, output);
            return 0;
        }

        /****************************** 明确链路故障 ******************************/

        if (observation->wifi.state == LINKG_SWITCH_OBSERVATION_UNUSABLE || observation->cellular.state == LINKG_SWITCH_OBSERVATION_UNUSABLE)
        {
            runtime->path_interrupted = true;

            // Wi-Fi已明确不可用，Cellular仍可用，提前选择Cellular。
            if (observation->wifi.state == LINKG_SWITCH_OBSERVATION_UNUSABLE &&
                observation->cellular.state == LINKG_SWITCH_OBSERVATION_USABLE)
            {
                _linkg_switch_verify_finish(runtime, LINKG_SWITCH_POLICY_VERIFY_CELLULAR, params->now_us, output);
                return 0;
            }

            // Cellular已明确不可用而Wi-Fi仍可用：保留原LOSS硬故障处理逻辑。
            // LOAD恢复不允许绕过五秒质量判决宣称Wi-Fi已经恢复。
            if (observation->cellular.state == LINKG_SWITCH_OBSERVATION_UNUSABLE &&
                observation->wifi.state == LINKG_SWITCH_OBSERVATION_USABLE)
            {
                _linkg_switch_verify_finish(
                    runtime,
                    runtime->reason == LINKG_SWITCH_POLICY_REASON_RECOVERY &&
                    runtime->recovery_reason == LINKG_SWITCH_POLICY_MIGRATION_LOAD ?
                        LINKG_SWITCH_POLICY_VERIFY_INCONCLUSIVE :
                        LINKG_SWITCH_POLICY_VERIFY_WIFI,
                    params->now_us, output);
                return 0;
            }

            // 双链路均明确不可用，当前没有安全的单发目标。
            if (observation->wifi.state == LINKG_SWITCH_OBSERVATION_UNUSABLE &&
                observation->cellular.state == LINKG_SWITCH_OBSERVATION_UNUSABLE)
            {
                _linkg_switch_verify_finish(runtime, LINKG_SWITCH_POLICY_VERIFY_INCONCLUSIVE, params->now_us, output);
                return 0;
            }
        }

        /****************************** 采样条件 ******************************/

        // 仅在两条链路均可用、实例未变化且没有历史中断时允许采样。
        paths_usable = !runtime->path_interrupted &&
                    observation->wifi.state == LINKG_SWITCH_OBSERVATION_USABLE &&
                    observation->cellular.state == LINKG_SWITCH_OBSERVATION_USABLE &&
                    observation->wifi.link_id == runtime->wifi_link_id &&
                    observation->cellular.link_id == runtime->cellular_link_id;
    }


    /****************************** 三、验证数据采集 ******************************/

    _linkg_switch_verify_update_realtime_guard(runtime, params);

    load_observation_advanced = paths_usable && observation_sample_eligible &&
                                observation->collected_us > runtime->last_processed_observation_us;

    if (paths_usable && observation_sample_eligible)
    {
        // 持续记录真实USER_DATA活跃性，闲置的随迁业务仍需独立Probe达标。
        if (params->activity_valid)
        {
            runtime->class_activity_valid = true;
            runtime->active_class_mask   |= params->active_class_mask & runtime->class_mask;
        }

        if (runtime->reason == LINKG_SWITCH_POLICY_REASON_LOSS)
        {
            // 同一轮记录双链路三业务Wire/Load、Wi-Fi HCC及Cellular Probe。
            // 队列溢出仅锁存LOAD压力，不在Verify内创建或抢占Operation。
            _linkg_switch_verify_collect_loss(runtime, observation, params->now_us);
        }
        else if (runtime->recovery_reason == LINKG_SWITCH_POLICY_MIGRATION_LOSS)
        {
            // 恢复期间继续采集HCC、Load、Wire及双链路Probe，截止后再判决。
            _linkg_switch_verify_collect_recovery_loss(runtime, observation, params->now_us);
        }
        else if (runtime->recovery_reason == LINKG_SWITCH_POLICY_MIGRATION_LOAD)
        {
            // 同轮合并HCC、OVF和独立Class的单包Probe结果；不等待Response。
            _linkg_switch_verify_collect_recovery_load(runtime, observation, params->now_us);
        }
    }

    // Probe的最终结果消费独立于质量快照窗口。
    // 截止后的当前链路有效时，仍最后poll一次；不再评分、提交新包。
    if (paths_usable && _linkg_switch_verify_uses_recovery_probe(runtime))
    {
        // 保护开启时以250ms Observation为共同评分窗口，避免同一窗口分别
        // 消费本业务及REALTIME终态而重复加分。截止时最后poll一次。
        if (runtime->realtime_guard_threshold_us == 0U || load_observation_advanced ||
            params->now_us >= runtime->deadline_us)
        {
            _linkg_switch_verify_process_recovery_load_probe(runtime, params, load_observation_advanced, observation_sample_eligible && params->now_us < runtime->deadline_us);
        }

        // 提前退出只用于截止前的LOAD恢复，截止时保留原有判决条件。
        if (runtime->recovery_reason == LINKG_SWITCH_POLICY_MIGRATION_LOAD &&
            params->now_us < runtime->deadline_us)
        {
            early_result = _linkg_switch_verify_recovery_load_early(runtime, params);
            if (early_result != LINKG_SWITCH_POLICY_VERIFY_NONE)
            {
                _linkg_switch_verify_finish(runtime, early_result, params->now_us, output);
                return 0;
            }
        }
    }

    /****************************** 四、截止时间与质量判决 ******************************/

    if (params->now_us < runtime->deadline_us)
    {
        return 0;
    }

    // 终点必须仍有新鲜且匹配的Link状态；没有当前证据时不根据旧积分快速回Wi-Fi。
    if (!observation_current || !paths_usable)
    {
        _linkg_switch_verify_finish(runtime, runtime->reason == LINKG_SWITCH_POLICY_REASON_RECOVERY ? LINKG_SWITCH_POLICY_VERIFY_CELLULAR : LINKG_SWITCH_POLICY_VERIFY_INCONCLUSIVE, params->now_us, output);
        return 0;
    }

    // 按本次原因选择3秒或5秒到期，基于累计样本执行一次判决。
    if (runtime->reason == LINKG_SWITCH_POLICY_REASON_LOSS)
    {
        // Wi-Fi积分恢复后仍需满足活跃业务Wi-Fi Probe优于Cellular的约束。
        _linkg_switch_verify_finish(runtime, _linkg_switch_verify_decide_loss_classes(runtime, params->now_us), params->now_us, output);
        return 0;
    }
    else if (runtime->recovery_reason == LINKG_SWITCH_POLICY_MIGRATION_LOSS)
    {
        // 原Wire积分归零路径不变；仅REALTIME允许样本不足时使用补充证据。
        if (runtime->wifi_loss_score >= LINKG_SWITCH_POLICY_VERIFY_RECOVERY_LOSS_SCORE_LIMIT)
        {
            _linkg_switch_verify_finish(runtime,
                _linkg_switch_verify_realtime_loss_supplement_ready(runtime, params) ?
                    LINKG_SWITCH_POLICY_VERIFY_WIFI : LINKG_SWITCH_POLICY_VERIFY_CELLULAR,
                params->now_us, output);
            return 0;
        }

        // REALTIME恢复还必须满足专用的绝对RTT质量条件。
        if (runtime->class_mask == LINKG_SWITCH_POLICY_CLASS_BIT(LINKG_TRANSPORT_CLASS_REALTIME) &&
            !_linkg_switch_verify_realtime_loss_ready(runtime, params->now_us))
        {
            _linkg_switch_verify_finish(runtime, LINKG_SWITCH_POLICY_VERIFY_CELLULAR, params->now_us, output);
            return 0;
        }

        // 保留原有逐业务双链路质量判决。
        _linkg_switch_verify_finish(runtime, _linkg_switch_verify_decide_loss_classes(runtime, params->now_us), params->now_us, output);
        return 0;
    }
    else if (runtime->recovery_reason == LINKG_SWITCH_POLICY_MIGRATION_LOAD)
    {
        // RECOVERY + LOAD只输出整组WIFI或CELLULAR结果。
        _linkg_switch_verify_finish(runtime, _linkg_switch_verify_decide_recovery_load(runtime, params, LINKG_SWITCH_POLICY_VERIFY_RECOVER_SCORE), params->now_us, output);
        return 0;
    }

    /****************************** 五、固定结果与事件交付 ******************************/

    // 未识别验证原因不能静默留在冗余状态。
    _linkg_switch_verify_finish(runtime, LINKG_SWITCH_POLICY_VERIFY_INCONCLUSIVE, params->now_us, output);
    return 0;
}

