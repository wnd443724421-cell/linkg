/**
 * @file switch_runtime.c
 * @brief LinkG链路切换Worker调度实现
 * @author Dawn
 * @version 1.0.0
 * @date 2026-09-18
 */

#include "switch_internal.h"

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>

#include "linkg_log.h"
#include "linkg_thread.h"
#include "linkg_time.h"

#include "switch_event.h"
#include "switch_maintenance.h"
#include "switch_observation.h"
#include "switch_plan.h"
#include "switch_policy.h"
#include "switch_policy_internal.h"
#include "switch_policy_operation.h"
#include "switch_report.h"
#include "switch_member_status.h"
#include "switch_plan_reconcile.h"

/****************************** 模块常量 ******************************/

#define LINKG_SWITCH_WIFI_MODE_MESSAGE_ID_HALF_RANGE 0x80000000U // 32位模式通知编号前后关系半区间

/****************************** 内部辅助 ******************************/

/**
 * @brief 判断周期任务错误是否属于正常运行状态变化。
 */
static bool _linkg_switch_runtime_expected_error(int error)
{
    return error == -ENOENT ||
           error == -ENODEV ||
           error == -ENETDOWN ||
           error == -EAGAIN ||
           error == -ESTALE ||
           error == -ESHUTDOWN;
}

/**
 * @brief 记录Switch周期任务的非预期错误。
 */
static void _linkg_switch_runtime_log_error(const char *task, int error)
{
    if (error == 0 || _linkg_switch_runtime_expected_error(error))
    {
        return;
    }

    LINKG_LOG_WARN("SWITCH: %s failed, error=%d", task, error);
}

/**
 * @brief 处理AP工作模式通知，过滤重复及过期消息后提交异步请求。
 */
static int _linkg_switch_runtime_process_wifi_mode_change(const linkg_switch_event_t *event)
{
    linkg_switch_peer_runtime_t     *peer;
    linkg_switch_wifi_mode_handler_t handler;
    linkg_wifi_work_mode_t           mode;
    uint32_t                         current_id;
    uint32_t                         delta;

    if (event == NULL ||
        event->message_id == LINKG_SWITCH_WIRE_MESSAGE_ID_INVALID)
    {
        return -EINVAL;
    }

    switch (event->payload.wifi_mode_change.target_mode)
    {
        case LINKG_SWITCH_WIRE_WIFI_MODE_NARROW:
        {
            mode = LINKG_WIFI_WORK_MODE_NARROW;
            break;
        }

        case LINKG_SWITCH_WIRE_WIFI_MODE_WIDE:
        {
            mode = LINKG_WIFI_WORK_MODE_WIDE;
            break;
        }

        default:
        {
            return -EINVAL;
        }
    }

    pthread_mutex_lock(&g_switch.lock);

    if (!g_switch.initialized || !g_switch.running)
    {
        pthread_mutex_unlock(&g_switch.lock);
        return -ESHUTDOWN;
    }

    if (g_switch.role != LINKG_DEVICE_ROLE_STA)
    {
        pthread_mutex_unlock(&g_switch.lock);
        return 0;
    }

    peer = linkg_switch_find_peer_generation_locked(event->peer_node_id, event->peer_generation);
    if (peer == NULL)
    {
        pthread_mutex_unlock(&g_switch.lock);
        return -ESTALE;
    }

    current_id = peer->role.sta.remote_wifi_mode_message_id;
    delta      = event->message_id - current_id;

    // 过滤重复及乱序到达的旧通知，支持32位消息编号回绕。
    if (current_id != LINKG_SWITCH_WIRE_MESSAGE_ID_INVALID &&
        (delta == 0U || delta >= LINKG_SWITCH_WIFI_MODE_MESSAGE_ID_HALF_RANGE))
    {
        pthread_mutex_unlock(&g_switch.lock);
        return 0;
    }

    handler = g_switch.wifi_mode_handler;
    if (handler == NULL)
    {
        pthread_mutex_unlock(&g_switch.lock);
        return -ENOSYS;
    }

    peer->role.sta.remote_wifi_mode_message_id = event->message_id;

    pthread_mutex_unlock(&g_switch.lock);

    // Switch状态锁外通知上层，避免跨模块锁嵌套。
    return handler(event->peer_node_id, event->peer_generation, event->message_id, mode);
}

/**
 * @brief 将单个Switch内部事件分发到对应业务模块。
 */
static int _linkg_switch_runtime_process_event(const linkg_switch_event_t *event, uint64_t now_us)
{
    if (event == NULL)
    {
        return -EINVAL;
    }

    switch (event->type)
    {
        case LINKG_SWITCH_EVENT_PLAN_SYNC_RX:
        case LINKG_SWITCH_EVENT_PLAN_ACK_RX:
        {
            return linkg_switch_plan_process_event(event, now_us);
        }

        case LINKG_SWITCH_EVENT_MAINTENANCE_RX:
        case LINKG_SWITCH_EVENT_MAINTENANCE_ACK_RX:
        {
            return linkg_switch_maintenance_process_event(event, now_us);
        }

        case LINKG_SWITCH_EVENT_WIFI_MODE_CHANGE_RX:
        {
            return _linkg_switch_runtime_process_wifi_mode_change(event);
        }

        default:
        {
            return -EPROTONOSUPPORT;
        }
    }
}

/**
 * @brief 取出并处理当前待处理的Switch内部控制事件。
 */
static bool _linkg_switch_runtime_process_events(uint64_t now_us)
{
    linkg_switch_event_t event;
    uint32_t             budget;
    bool                 available;
    bool                 processed;
    int                  ret;

    processed = false;

    for (budget = 0U; budget < LINKG_SWITCH_EVENT_QUEUE_CAPACITY; budget++)
    {
        pthread_mutex_lock(&g_switch.lock);
        available = linkg_switch_event_pop_locked(&event);
        pthread_mutex_unlock(&g_switch.lock);

        if (!available)
        {
            break;
        }

        processed = true;
        ret       = _linkg_switch_runtime_process_event(&event, now_us);
        _linkg_switch_runtime_log_error("control event", ret);
    }

    return processed;
}

/**
 * @brief 执行STA当前到期的一轮250ms Wi-Fi Probe快速策略。
 */
static void _linkg_switch_runtime_process_quality_fast(uint64_t now_us)
{
    bool due;
    int  ret;

    pthread_mutex_lock(&g_switch.lock);

    due = g_switch.initialized &&
          g_switch.running &&
          g_switch.role == LINKG_DEVICE_ROLE_STA &&
          (g_switch.next_quality_fast_us == 0U ||
           now_us >= g_switch.next_quality_fast_us);

    if (due)
    {
        // 不补跑错过的历史周期，从本轮重新安排250ms截止时间。
        g_switch.next_quality_fast_us = now_us + LINKG_SWITCH_QUALITY_FAST_INTERVAL_US;
    }

    pthread_mutex_unlock(&g_switch.lock);

    if (!due)
    {
        return;
    }

    ret = linkg_switch_policy_fast_process(now_us);
    _linkg_switch_runtime_log_error("quality fast check", ret);
}

/**
 * @brief 执行STA当前到期的一轮观测与策略处理。
 *
 * STA仅存在一个直接AP Peer。
 * 仅由Observation的250ms周期驱动。
 * 只有当前Peer成功刷新Observation后，才允许执行本轮Policy。
 */
static void _linkg_switch_runtime_process_sta(uint64_t now_us)
{
    uint32_t peer_generation;
    uint32_t index;
    uint8_t  peer_node_id;
    bool     periodic_due;
    bool     peer_found;
    int      ret;

    peer_node_id     = 0U;
    peer_generation  = LINKG_SWITCH_PEER_GENERATION_INVALID;
    periodic_due     = false;
    peer_found       = false;

    pthread_mutex_lock(&g_switch.lock);

    if (!g_switch.initialized ||
        !g_switch.running ||
        g_switch.role != LINKG_DEVICE_ROLE_STA)
    {
        pthread_mutex_unlock(&g_switch.lock);
        return;
    }

    periodic_due = g_switch.next_observation_us == 0U || now_us >= g_switch.next_observation_us;

    if (!periodic_due)
    {
        pthread_mutex_unlock(&g_switch.lock);
        return;
    }

    // 周期任务不补跑错过的历史周期，只从本轮重新安排下一次。
    g_switch.next_observation_us = now_us + LINKG_SWITCH_OBSERVATION_INTERVAL_US;

    for (index = 0U; index < LINKG_SWITCH_PEER_MAX; index++)
    {
        if (!g_switch.peers[index].used)
        {
            continue;
        }

        peer_node_id    = g_switch.peers[index].peer_node_id;
        peer_generation = g_switch.peers[index].generation;
        peer_found      = true;
        break;
    }

    pthread_mutex_unlock(&g_switch.lock);

    if (!peer_found)
    {
        return;
    }

    ret = linkg_switch_observation_refresh(peer_node_id, peer_generation, now_us);
    _linkg_switch_runtime_log_error("observation refresh", ret);

    if (ret != 0)
    {
        return;
    }

    now_us = linkg_time_monotonic_us();
    if (now_us == 0U)
    {
        return;
    }

    ret = linkg_switch_policy_process(now_us);
    _linkg_switch_runtime_log_error("policy check", ret);
}

/**
 * @brief 执行AP当前到期的一轮Wi-Fi质量上报。
 */
static void _linkg_switch_runtime_process_report(uint64_t now_us)
{
    uint64_t deadline_us;
    bool     due;
    int      ret;

    pthread_mutex_lock(&g_switch.lock);

    due = false;

    if (g_switch.initialized &&
        g_switch.running &&
        g_switch.role == LINKG_DEVICE_ROLE_AP)
    {
        deadline_us = linkg_switch_report_next_deadline_locked();
        due         = deadline_us <= now_us;
    }

    pthread_mutex_unlock(&g_switch.lock);

    if (!due)
    {
        return;
    }

    ret = linkg_switch_report_process(now_us);
    _linkg_switch_runtime_log_error("quality report", ret);
}

/**
 * @brief 执行STA当前到期的发送计划同步重试或超时处理。
 */
static void _linkg_switch_runtime_process_plan(uint64_t now_us)
{
    uint64_t deadline_us;
    bool     due;
    int      ret;

    pthread_mutex_lock(&g_switch.lock);

    due = false;

    if (g_switch.initialized &&
        g_switch.running &&
        g_switch.role == LINKG_DEVICE_ROLE_STA)
    {
        deadline_us = linkg_switch_plan_next_deadline_locked();
        due         = deadline_us <= now_us;
    }

    pthread_mutex_unlock(&g_switch.lock);

    if (!due)
    {
        return;
    }

    ret = linkg_switch_plan_process(now_us);
    _linkg_switch_runtime_log_error("plan retry", ret);
}

/**
 * @brief 先消费PlanSync终态，再推进Verification与后台同步修复。
 *
 * 与Observation刷新独立；采样失败不能使已确认的事务停止推进。
 */
static void _linkg_switch_runtime_process_operation(uint64_t now_us)
{
    linkg_switch_plan_sync_result_t result;
    uint32_t                        budget;
    int                             ret;

    for (budget = 0U; budget < LINKG_SWITCH_PEER_MAX; budget++)
    {
        ret = linkg_switch_plan_take_result(&result);
        if (ret <= 0)
        {
            _linkg_switch_runtime_log_error("plan result", ret);
            break;
        }

        ret = linkg_switch_policy_operation_on_plan_result(&result);
        _linkg_switch_runtime_log_error("policy plan result", ret);
    }

    ret = linkg_switch_policy_operation_process(now_us);
    _linkg_switch_runtime_log_error("policy operation", ret);
}

/**
 * @brief 执行当前到期的Maintenance重试和保护超时处理。
 */
static void _linkg_switch_runtime_process_maintenance(uint64_t now_us)
{
    uint64_t deadline_us;
    bool     due;
    int      ret;

    pthread_mutex_lock(&g_switch.lock);

    due = false;

    if (g_switch.initialized &&
        g_switch.running)
    {
        deadline_us = linkg_switch_maintenance_next_deadline_locked();
        due         = deadline_us <= now_us;
    }

    pthread_mutex_unlock(&g_switch.lock);

    if (!due)
    {
        return;
    }

    ret = linkg_switch_maintenance_process(now_us);
    _linkg_switch_runtime_log_error("maintenance", ret);
}

/**
 * @brief 执行AP/STA到期或外部请求的一轮本地发送计划资源校准。
 *
 * 主动请求不修改500ms周期的下一次截止时间。
 * pending在开始处理之前消费；执行期间产生的新请求仍能唤醒下一轮。
 */
static void _linkg_switch_runtime_process_reconcile(uint64_t now_us)
{
    bool periodic_due;
    bool due;
    int  ret;

    pthread_mutex_lock(&g_switch.lock);

    if (!g_switch.initialized || !g_switch.running)
    {
        pthread_mutex_unlock(&g_switch.lock);
        return;
    }

    periodic_due = g_switch.next_reconcile_us == 0U || now_us >= g_switch.next_reconcile_us;
    due          = periodic_due || g_switch.reconcile_pending;

    if (due)
    {
        // 先消费当前请求，避免执行期间新通知被本轮结束时清除。
        g_switch.reconcile_pending = false;

        if (periodic_due)
        {
            // 仅周期到期才更新下一截止时间；不补跑错过的历史周期。
            g_switch.next_reconcile_us = now_us + LINKG_SWITCH_PLAN_RECONCILE_INTERVAL_US;
        }
    }

    pthread_mutex_unlock(&g_switch.lock);

    if (!due)
    {
        return;
    }

    ret = linkg_switch_plan_reconcile_process(now_us);
    _linkg_switch_runtime_log_error("plan reconcile", ret);
}

/**
 * @brief 判断是否存在原有周期任务、控制事务或待消费的PlanSync结果。
 *
 * 不包含250ms LOAD Fast截止时间；调用方必须持有g_switch.lock。
 * 只用于隔离纯Fast唤醒，不修改各模块自身的截止时间和状态机。
 */
static bool _linkg_switch_runtime_regular_due_locked(uint64_t now_us)
{
    const linkg_switch_peer_runtime_t   *peer;
    const linkg_switch_policy_runtime_t *policy;
    uint64_t                             operation_deadline_us;
    uint32_t                             index;

    if (!g_switch.initialized || !g_switch.running)
    {
        return false;
    }

    if (g_switch.role == LINKG_DEVICE_ROLE_STA)
    {
        if (g_switch.next_observation_us == 0U ||
            now_us >= g_switch.next_observation_us ||
            linkg_switch_plan_next_deadline_locked() <= now_us ||
            linkg_switch_policy_operation_next_deadline_locked() <= now_us)
        {
            return true;
        }

        // PlanSync完成会单独唤醒Worker；不能只依赖超时或控制事件。
        for (index = 0U; index < LINKG_SWITCH_PEER_MAX; index++)
        {
            peer = &g_switch.peers[index];
            if (!peer->used)
            {
                continue;
            }

            if (peer->role.sta.plan_sync.result_pending)
            {
                return true;
            }

            policy = &peer->role.sta.policy;
            operation_deadline_us = 0U;

            // Operation的NextDeadline会将已过期截止时间向后推迟重试；
            // 这里必须检查真实截止时间，避免纯Fast分支跳过刚到期的Verify。
            if (policy->group_mask != 0U)
            {
                if (policy->group_phase == LINKG_SWITCH_POLICY_PHASE_WAIT_VERIFY &&
                    (!peer->role.sta.verify.result_pending || !peer->role.sta.verify.active))
                {
                    operation_deadline_us = peer->role.sta.verify.active ?
                                            peer->role.sta.verify.deadline_us : policy->next_action_us;
                }
            }
            else if (policy->sync_repair_pending && policy->sync_repair_after_us != 0U &&
                     peer->role.sta.plan_sync.state != LINKG_SWITCH_PLAN_SYNC_WAIT_ACK &&
                     peer->role.sta.plan_sync.state != LINKG_SWITCH_PLAN_SYNC_RETRY_WAIT)
            {
                operation_deadline_us = policy->sync_repair_after_us;
            }

            if (operation_deadline_us != 0U && now_us >= operation_deadline_us)
            {
                return true;
            }
        }
    }
    else if (g_switch.role == LINKG_DEVICE_ROLE_AP &&
             linkg_switch_report_next_deadline_locked() <= now_us)
    {
        return true;
    }

    return linkg_switch_maintenance_next_deadline_locked() <= now_us ||
           g_switch.next_reconcile_us == 0U ||
           now_us >= g_switch.next_reconcile_us ||
           g_switch.reconcile_pending ||
           g_switch.event_queue.count != 0U;
}

/**
 * @brief 区分250ms快速探测与原有任务唤醒，保持Operation和Observation的原有时序。
 *
 * 控制事件、PlanSync结果、Observation和原有事务截止时间仍进入完整处理链。
 * 纯250ms Fast唤醒不能额外调用Operation/Verify消费异步ACK。
 */
static void _linkg_switch_runtime_process_due(uint64_t now_us, bool control_processed)
{
    bool regular_due;

    pthread_mutex_lock(&g_switch.lock);
    regular_due = _linkg_switch_runtime_regular_due_locked(now_us);
    pthread_mutex_unlock(&g_switch.lock);

    /****************************** 一、独立250ms快速检测 ******************************/

    if (!regular_due && !control_processed)
    {
        // 同一Worker仅执行已到期的Fast，不推进250ms Observation和Recovery Verify。
        _linkg_switch_runtime_process_quality_fast(now_us);
        return;
    }

    /****************************** 二、原有完整策略与事务处理 ******************************/

    // 质量策略先于Reconcile处理，以免Wi-Fi断线时仅修改本地Plan而漏发AP同步。
    _linkg_switch_runtime_process_plan(now_us);
    _linkg_switch_runtime_process_sta(now_us);

    // 250ms Observation先更新HCC/OVF，再处理同一时刻到期的250ms Probe。
    _linkg_switch_runtime_process_quality_fast(linkg_time_monotonic_us());

    // 避免Operation/Verify使用Observation刷新之前的时间。
    now_us = linkg_time_monotonic_us();

    _linkg_switch_runtime_process_operation(now_us);
    _linkg_switch_runtime_process_reconcile(now_us);
    _linkg_switch_runtime_process_report(now_us);
    _linkg_switch_runtime_process_maintenance(now_us);
}

/**
 * @brief 将最近Switch截止时间转换为poll毫秒超时。
 *
 * 返回-1表示没有定时任务，可以无限等待eventfd。
 */
static int _linkg_switch_runtime_poll_timeout_locked(uint64_t now_us)
{
    uint64_t deadline_us;
    uint64_t candidate_us;
    uint64_t delta_us;
    uint64_t timeout_ms;

    if (!g_switch.initialized || !g_switch.running)
    {
        return 0;
    }

    if (g_switch.event_queue.count != 0U)
    {
        return 0;
    }

    deadline_us = UINT64_MAX;

    if (g_switch.role == LINKG_DEVICE_ROLE_STA)
    {
        if (g_switch.next_quality_fast_us != 0U &&
            g_switch.next_quality_fast_us < deadline_us)
        {
            deadline_us = g_switch.next_quality_fast_us;
        }

        if (g_switch.next_observation_us != 0U &&
            g_switch.next_observation_us < deadline_us)
        {
            deadline_us = g_switch.next_observation_us;
        }

        candidate_us = linkg_switch_plan_next_deadline_locked();
        if (candidate_us < deadline_us)
        {
            deadline_us = candidate_us;
        }

        candidate_us = linkg_switch_policy_operation_next_deadline_locked();
        if (candidate_us < deadline_us)
        {
            deadline_us = candidate_us;
        }
    }
    else if (g_switch.role == LINKG_DEVICE_ROLE_AP)
    {
        candidate_us = linkg_switch_report_next_deadline_locked();
        if (candidate_us < deadline_us)
        {
            deadline_us = candidate_us;
        }
    }

    candidate_us = g_switch.next_member_us;
    if (candidate_us < deadline_us)
    {
        deadline_us = candidate_us;
    }

    candidate_us = linkg_switch_maintenance_next_deadline_locked();
    if (candidate_us < deadline_us)
    {
        deadline_us = candidate_us;
    }

    // AP/STA统一的500ms发送计划校准任务。
    if (g_switch.next_reconcile_us == 0U)
    {
        return 0;
    }

    if (g_switch.next_reconcile_us < deadline_us)
    {
        deadline_us = g_switch.next_reconcile_us;
    }

    if (deadline_us == UINT64_MAX)
    {
        return -1;
    }

    if (deadline_us <= now_us)
    {
        return 0;
    }

    delta_us = deadline_us - now_us;

    timeout_ms = delta_us / 1000ULL;
    if (delta_us % 1000ULL != 0U)
    {
        timeout_ms++;
    }

    return timeout_ms > INT_MAX ? INT_MAX : (int)timeout_ms;
}

/****************************** 工作线程 ******************************/

/**
 * @brief 调度Switch内部事件、STA观测与策略、AP质量上报、计划同步及Maintenance事务。
 */
void linkg_switch_worker(linkg_thread_t *thread, void *user_data)
{
    struct pollfd descriptor;
    uint64_t      now_us;
    bool          running;
    bool          control_processed;
    int           timeout_ms;
    int           failure;
    int           ret;

    (void)user_data;

    pthread_mutex_lock(&g_switch.lock);

    g_switch.worker_tid       = pthread_self();
    g_switch.worker_tid_valid = true;

    pthread_mutex_unlock(&g_switch.lock);

    descriptor.fd      = linkg_thread_get_wakeup_fd(thread);
    descriptor.events  = POLLIN;
    descriptor.revents = 0;

    failure = 0;

    if (descriptor.fd < 0)
    {
        failure = -ENODEV;
    }

    while (failure == 0 && linkg_thread_is_running(thread))
    {
        pthread_mutex_lock(&g_switch.lock);
        running = g_switch.initialized && g_switch.running;
        pthread_mutex_unlock(&g_switch.lock);

        if (!running)
        {
            break;
        }

        now_us = linkg_time_monotonic_us();

        // 控制事务优先于周期质量任务处理；已处理事件仍需及时消费PlanSync终态。
        control_processed = _linkg_switch_runtime_process_events(now_us);

        now_us = linkg_time_monotonic_us();
        _linkg_switch_runtime_process_due(now_us, control_processed);

        // 展示任务独立到期，纯展示唤醒不推进Policy或Verify，也不会遗留过期poll截止时间。
        (void)linkg_switch_member_status_process(linkg_time_monotonic_us());

        pthread_mutex_lock(&g_switch.lock);

        if (!g_switch.initialized || !g_switch.running)
        {
            pthread_mutex_unlock(&g_switch.lock);
            break;
        }

        timeout_ms = _linkg_switch_runtime_poll_timeout_locked(linkg_time_monotonic_us());

        pthread_mutex_unlock(&g_switch.lock);

        descriptor.revents = 0;

        ret = poll(&descriptor, 1U, timeout_ms);
        if (ret < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }

            failure = -errno;
            break;
        }

        if ((descriptor.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
        {
            failure = -EIO;
            break;
        }

        if ((descriptor.revents & POLLIN) != 0)
        {
            ret = linkg_thread_clear_wakeup(thread);
            if (ret != 0)
            {
                failure = ret;
            }
        }
    }

    // Worker退出前释放其私有快速Probe句柄。
    linkg_switch_policy_quality_fast_reset();

    pthread_mutex_lock(&g_switch.lock);

    g_switch.running          = false;
    g_switch.worker_tid_valid = false;

    pthread_mutex_unlock(&g_switch.lock);

    if (failure != 0)
    {
        LINKG_LOG_ERROR("SWITCH: worker failed, error=%d", failure);
    }
}
