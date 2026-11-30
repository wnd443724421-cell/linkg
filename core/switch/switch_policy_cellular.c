/**
 * @file switch_policy_cellular.c
 * @brief LinkG Cellular主链路的Wi-Fi恢复候选检测
 * @author Dawn
 * @version 1.0.0
 * @date 2026-10-22
 */

#include "switch_policy_internal.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "linkg_link.h"

#include "switch_internal.h"
#include "switch_policy_event.h"
#include "switch_policy_operation.h"

/****************************** 恢复参数 ******************************/

#define LINKG_SWITCH_POLICY_RECOVERY_RSSI_HYSTERESIS_DB       3          // LOSS恢复RSSI滞回
#define LINKG_SWITCH_POLICY_LOAD_RECOVERY_RSSI_HYSTERESIS_DB  0          // LOAD恢复RSSI滞回
#define LINKG_SWITCH_POLICY_DIRECT_RECOVERY_RSSI_DBM         (-60)      // 非质量迁移直接恢复RSSI阈值
#define LINKG_SWITCH_POLICY_RECOVERY_PROBE_MAX_AGE_US         2500000ULL // 恢复候选Probe最大有效年龄

/****************************** 内部辅助 ******************************/

/**
 * @brief 检查指定业务的Wi-Fi Probe是否新鲜且可达。
 */
static bool _linkg_switch_policy_cellular_probe_reachable(const linkg_switch_policy_input_t *input, uint32_t class_index, uint64_t now_us)
{
    const linkg_switch_probe_observation_t *probe;

    if (class_index >= LINKG_TRANSPORT_CLASS_COUNT)
    {
        return false;
    }

    if (input->observation.collected_us == 0U ||
        input->observation.collected_us > now_us)
    {
        return false;
    }

    probe = &input->observation.wifi.probe[class_index];

    if (!probe->valid || !probe->reachable ||
        probe->updated_us == 0U ||
        probe->updated_us > input->observation.collected_us)
    {
        return false;
    }

    return now_us - probe->updated_us <= LINKG_SWITCH_POLICY_RECOVERY_PROBE_MAX_AGE_US;
}

/****************************** Cellular主链路策略 ******************************/

/**
 * @brief 检测Cellular单发业务的Wi-Fi恢复候选。
 *
 * REALTIME不受RSSI门槛限制，Probe可达且冷却结束后独立发起恢复验证。
 * VIDEO和DATA保留原有RSSI滞回及恢复分组策略。
 * 本函数只生成策略事件，PlanSync及ACK由Operation负责。
 */
int linkg_switch_policy_cellular_process(const linkg_switch_policy_input_t *input, uint64_t now_us)
{
    linkg_switch_policy_event_t            event;
    linkg_switch_peer_runtime_t           *peer;
    const linkg_switch_policy_operation_t *operation;
    const linkg_class_send_plan_t          *current;
    const linkg_switch_probe_observation_t *probe;
    linkg_switch_policy_migration_reason_t group_reason;
    linkg_switch_policy_event_type_t       event_type;
    uint32_t                               class_mask;
    uint32_t                               index;
    uint32_t                               probe_index;
    int32_t                                baseline;
    bool                                   recovery_ready;
    bool                                   probe_recovered;

    if (input == NULL || now_us == 0U)
    {
        return -EINVAL;
    }

    /****************************** 检查链路恢复条件 ******************************/

    if (input->wifi_blocked || input->cellular_blocked ||
        !input->observation.valid ||
        input->observation.wifi.state != LINKG_SWITCH_OBSERVATION_USABLE ||
        input->observation.cellular.state != LINKG_SWITCH_OBSERVATION_USABLE ||
        input->observation.wifi.link_id == LINKG_LINK_ID_INVALID ||
        input->observation.cellular.link_id == LINKG_LINK_ID_INVALID)
    {
        return 0;
    }

    /****************************** 获取当前Peer ******************************/

    class_mask   = 0U;
    group_reason = LINKG_SWITCH_POLICY_MIGRATION_NONE;
    event_type   = LINKG_SWITCH_POLICY_EVENT_NONE;

    pthread_mutex_lock(&g_switch.lock);

    peer = linkg_switch_find_peer_generation_locked(input->peer_node_id, input->peer_generation);
    if (peer == NULL)
    {
        pthread_mutex_unlock(&g_switch.lock);
        return -ESTALE;
    }

    // 活动事务或后台PlanSync修复期间禁止恢复。
    if (peer->role.sta.policy.group_mask != 0U ||
        peer->role.sta.policy.sync_repair_pending)
    {
        pthread_mutex_unlock(&g_switch.lock);
        return 0;
    }

    /****************************** 按业务优先级生成恢复候选 ******************************/

    for (index = 0U; index < LINKG_TRANSPORT_CLASS_COUNT; index++)
    {
        current   = &input->plan.classes[index];
        operation = &peer->role.sta.policy.operations[index];

        /****************************** 一、检查当前业务链路 ******************************/

        if (current->mode == LINKG_SEND_MODE_NONE)
        {
            continue;
        }

        // 已经在Wi-Fi单发的业务不阻挡后续业务恢复。
        if (current->mode == LINKG_SEND_MODE_SINGLE &&
            current->primary_link_id == input->observation.wifi.link_id)
        {
            continue;
        }

        // 高优先级业务尚未具备恢复资格时，禁止低优先级抢先恢复。
        if (current->mode != LINKG_SEND_MODE_SINGLE ||
            current->primary_link_id != input->observation.cellular.link_id ||
            current->secondary_link_id != input->observation.wifi.link_id)
        {
            break;
        }

        /****************************** 二、检查恢复原因分组 ******************************/

        if (class_mask != 0U &&
            operation->migration_reason != group_reason)
        {
            break;
        }

        /****************************** 三、检查公共恢复资格 ******************************/

        if (operation->phase != LINKG_SWITCH_POLICY_PHASE_IDLE ||
            (operation->recovery.recovery_after_us != 0U &&
             now_us < operation->recovery.recovery_after_us))
        {
            break;
        }

        /****************************** 四、REALTIME独立恢复 ******************************/

        if (index == LINKG_TRANSPORT_CLASS_REALTIME)
        {
            // 实时业务仅以本类Probe可达性作为恢复准入质量条件。
            if (!_linkg_switch_policy_cellular_probe_reachable(input, index, now_us))
            {
                break;
            }

            // 所有REALTIME恢复均进入质量验证，不直接恢复Wi-Fi单发。
            class_mask   = LINKG_SWITCH_POLICY_CLASS_BIT(index);
            event_type   = LINKG_SWITCH_POLICY_EVENT_RECOVERY_READY;
            group_reason = operation->migration_reason;

            // 禁止VIDEO和DATA随REALTIME一起进入冗余。
            break;
        }

        /****************************** 五、非实时业务恢复资格 ******************************/

        // VIDEO和DATA仍依赖有效的无线统计及RSSI滞回。
        if (!input->observation.wifi.radio.statistics_valid)
        {
            break;
        }

        recovery_ready = false;

        /****************************** 六、LOSS无线质量恢复 ******************************/

        if (operation->migration_reason == LINKG_SWITCH_POLICY_MIGRATION_LOSS)
        {
            if (operation->recovery.rssi_valid)
            {
                baseline = operation->recovery.rssi_dbm;

                if ((int64_t)input->observation.wifi.radio.rssi_dbm - baseline >=
                    LINKG_SWITCH_POLICY_RECOVERY_RSSI_HYSTERESIS_DB)
                {
                    recovery_ready = true;
                }
            }
        }

        /****************************** 七、LOAD负载质量恢复 ******************************/

        else if (operation->migration_reason == LINKG_SWITCH_POLICY_MIGRATION_LOAD)
        {
            if (operation->recovery.rssi_valid)
            {
                baseline = operation->recovery.rssi_dbm;

                if ((int64_t)input->observation.wifi.radio.rssi_dbm - baseline >=
                    LINKG_SWITCH_POLICY_LOAD_RECOVERY_RSSI_HYSTERESIS_DB)
                {
                    recovery_ready = true;
                }
            }
        }

        /****************************** 八、非质量迁移直接恢复 ******************************/

        else if (operation->migration_reason == LINKG_SWITCH_POLICY_MIGRATION_WIFI_DOWN ||
                 operation->migration_reason == LINKG_SWITCH_POLICY_MIGRATION_UNKNOWN ||
                 operation->migration_reason == LINKG_SWITCH_POLICY_MIGRATION_NONE)
        {
            probe_recovered = true;

            // 保留原有Probe黑洞恢复保护。
            if (peer->role.sta.policy.wifi_probe.blackhole_latched)
            {
                for (probe_index = 0U; probe_index < LINKG_TRANSPORT_CLASS_COUNT; probe_index++)
                {
                    probe = &input->observation.wifi.probe[probe_index];

                    if (!probe->valid || !probe->reachable ||
                        probe->updated_us == 0U ||
                        probe->updated_us > input->observation.collected_us ||
                        input->observation.collected_us - probe->updated_us >
                        LINKG_SWITCH_POLICY_RECOVERY_PROBE_MAX_AGE_US)
                    {
                        probe_recovered = false;
                        break;
                    }
                }
            }

            if (probe_recovered &&
                input->observation.wifi.radio.rssi_dbm >=
                LINKG_SWITCH_POLICY_DIRECT_RECOVERY_RSSI_DBM)
            {
                recovery_ready = true;
            }
        }

        /****************************** 九、检查严格恢复顺序 ******************************/

        if (!recovery_ready)
        {
            break;
        }

        /****************************** 十、建立本轮恢复组 ******************************/

        if (class_mask == 0U)
        {
            group_reason = operation->migration_reason;

            if (group_reason == LINKG_SWITCH_POLICY_MIGRATION_LOSS ||
                group_reason == LINKG_SWITCH_POLICY_MIGRATION_LOAD)
            {
                event_type = LINKG_SWITCH_POLICY_EVENT_RECOVERY_READY;
            }
            else
            {
                event_type = LINKG_SWITCH_POLICY_EVENT_WIFI_DIRECT_RECOVERY;
            }
        }

        class_mask |= LINKG_SWITCH_POLICY_CLASS_BIT(index);

        // 保留非实时业务原有质量恢复分组策略。
        if (group_reason == LINKG_SWITCH_POLICY_MIGRATION_LOSS ||
            group_reason == LINKG_SWITCH_POLICY_MIGRATION_LOAD)
        {
            break;
        }
    }

    pthread_mutex_unlock(&g_switch.lock);

    /****************************** 检查本轮恢复候选 ******************************/

    if (class_mask == 0U)
    {
        return 0;
    }

    /****************************** 交付恢复候选事件 ******************************/

    memset(&event, 0, sizeof(event));

    event.type                              = event_type;
    event.peer_node_id                      = input->peer_node_id;
    event.peer_generation                   = input->peer_generation;
    event.occurred_us                       = now_us;
    event.payload.recovery_ready.class_mask = class_mask;

    return linkg_switch_policy_operation_process_event(&event, now_us);
}
