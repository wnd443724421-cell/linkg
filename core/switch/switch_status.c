/**
 * @file switch_status.c
 * @brief LinkG链路切换运行状态快照实现
 * @author Dawn
 * @version 1.1.0
 * @date 2026-09-19
 */

#include "linkg_switch_status.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>

#include "linkg_link.h"
#include "linkg_time.h"

#include "switch_internal.h"
#include "switch_maintenance.h"
#include "switch_observation.h"

/****************************** 内部辅助 ******************************/

/**
 * @brief 将内部Link Access转换为公共Switch状态Access。
 */
static linkg_switch_status_access_t _linkg_switch_status_convert_access(linkg_link_access_t access)
{
    if (access == LINKG_LINK_ACCESS_WIFI)
    {
        return LINKG_SWITCH_STATUS_ACCESS_WIFI;
    }

    if (access == LINKG_LINK_ACCESS_CELLULAR)
    {
        return LINKG_SWITCH_STATUS_ACCESS_CELLULAR;
    }

    return LINKG_SWITCH_STATUS_ACCESS_NONE;
}

/**
 * @brief 复制单个Path Probe观测状态。
 */
static void _linkg_switch_status_copy_probe(linkg_switch_status_probe_t *destination, const linkg_switch_probe_observation_t *source)
{
    destination->valid      = source->valid;
    destination->reachable  = source->reachable;
    destination->rtt_us     = source->rtt_us;
    destination->updated_us = source->updated_us;
}

/**
 * @brief 复制Path业务流量观测状态。
 */
static void _linkg_switch_status_copy_traffic(linkg_switch_status_traffic_t *destination, const linkg_switch_traffic_observation_t *source)
{
    destination->valid      = source->valid;
    destination->tx_pps     = source->tx_pps;
    destination->rx_pps     = source->rx_pps;
    destination->tx_bps     = source->tx_bps;
    destination->rx_bps     = source->rx_bps;
    destination->updated_us = source->updated_us;
}

/**
 * @brief 将内部精确丢包观测复制为对外状态。
 *
 * 保留精确丢包数量，仅在状态展示边界计算千分比。
 * Policy判决不使用该千分比。
 */
static void _linkg_switch_status_copy_loss(linkg_switch_status_loss_t *destination, const linkg_switch_loss_observation_t *source)
{
    destination->valid          = source->valid;
    destination->lost_packets   = source->lost_packets;
    destination->sample_packets = source->sample_packets;
    destination->loss_permille  = 0U;
    destination->updated_us     = source->updated_us;

    if (!source->valid ||
        source->sample_packets == 0U ||
        source->lost_packets > source->sample_packets)
    {
        return;
    }

    destination->loss_permille = (uint32_t)(((uint64_t)source->lost_packets * 1000ULL) / source->sample_packets);
}

/**
 * @brief 复制当前本机Maintenance公共状态。
 */
static void _linkg_switch_status_copy_local_maintenance(linkg_switch_maintenance_status_t *destination, const linkg_switch_maintenance_local_runtime_t *source)
{
    memset(destination, 0, sizeof(*destination));

    if (!source->active)
    {
        return;
    }

    destination->active     = true;
    destination->access     = _linkg_switch_status_convert_access(source->access);
    destination->message_id = source->message_id;
    destination->started_us = source->started_us;
}

/**
 * @brief 复制指定Peer当前远端Maintenance公共状态。
 */
static void _linkg_switch_status_copy_remote_maintenance(linkg_switch_maintenance_status_t *destination, const linkg_switch_maintenance_remote_runtime_t *source)
{
    memset(destination, 0, sizeof(*destination));

    if (!source->active)
    {
        return;
    }

    destination->active     = true;
    destination->access     = _linkg_switch_status_convert_access(source->access);
    destination->message_id = source->last_message_id;
    destination->started_us = source->started_us;
}

/**
 * @brief 复制STA当前Wi-Fi完整观测状态。
 */
static void _linkg_switch_status_copy_sta_wifi(linkg_switch_sta_wifi_status_t *destination, const linkg_switch_wifi_observation_t *source)
{
    uint32_t index;

    destination->available             = source->state == LINKG_SWITCH_OBSERVATION_USABLE;
    destination->radio_valid           = source->radio.valid;
    destination->connected             = source->radio.connected;
    destination->statistics_valid      = source->radio.statistics_valid;
    destination->rssi_dbm              = source->radio.rssi_dbm;
    destination->noise_valid           = source->radio.noise_valid;
    destination->noise_dbm             = source->radio.noise_dbm;
    destination->tx_phy_kbps           = source->radio.tx_phy_kbps;
    destination->rx_phy_kbps           = source->radio.rx_phy_kbps;
    destination->inactive_ms           = source->radio.inactive_ms;
    destination->work_mode             = source->radio.work_mode;
    destination->bandwidth_mhz         = source->radio.bandwidth_mhz;
    destination->narrow_mode           = source->radio.narrow_mode;
    destination->rate_level_valid      = source->radio.rate_level_valid;
    destination->rate_level            = source->radio.rate_level;
    destination->temperature_valid     = source->radio.temperature_valid;
    destination->temperature_c         = source->radio.temperature_c;
    destination->status_updated_us     = source->radio.status_updated_us;
    destination->statistics_updated_us = source->radio.statistics_updated_us;

    for (index = 0U; index < LINKG_TRANSPORT_CLASS_COUNT; index++)
    {
        _linkg_switch_status_copy_probe(&destination->probe[index], &source->probe[index]);
    }

    _linkg_switch_status_copy_traffic(&destination->traffic, &source->traffic);
    _linkg_switch_status_copy_loss(&destination->uplink_loss, &source->loss.uplink);
    _linkg_switch_status_copy_loss(&destination->downlink_loss, &source->loss.downlink);
}

/**
 * @brief 复制STA当前Cellular观测状态。
 */
static void _linkg_switch_status_copy_sta_cellular(linkg_switch_sta_cellular_status_t *destination, const linkg_switch_cellular_observation_t *source)
{
    uint32_t index;

    destination->available  = source->state == LINKG_SWITCH_OBSERVATION_USABLE;
    destination->updated_us = source->updated_us;

    for (index = 0U; index < LINKG_TRANSPORT_CLASS_COUNT; index++)
    {
        _linkg_switch_status_copy_probe(&destination->probe[index], &source->probe[index]);
    }

    _linkg_switch_status_copy_traffic(&destination->traffic, &source->traffic);
    _linkg_switch_status_copy_loss(&destination->uplink_loss, &source->loss.uplink);
    _linkg_switch_status_copy_loss(&destination->downlink_loss, &source->loss.downlink);
}

/**
 * @brief 生成当前STA角色运行状态，调用方持有Switch锁。
 */
static void _linkg_switch_status_build_sta_locked(linkg_switch_sta_status_t *status)
{
    const linkg_switch_sta_peer_runtime_t *runtime;
    const linkg_switch_peer_runtime_t     *peer;
    uint32_t                               index;

    memset(status, 0, sizeof(*status));

    /**
     * 本机Maintenance属于设备全局状态，
     * 即使当前尚未建立直接AP Peer也必须正常对外发布。
     */
    _linkg_switch_status_copy_local_maintenance(&status->local_maintenance, &g_switch.local_maintenance);

    for (index = 0U; index < LINKG_SWITCH_PEER_MAX; index++)
    {
        peer = &g_switch.peers[index];

        if (!peer->used)
        {
            continue;
        }

        runtime = &peer->role.sta;

        status->peer_present           = true;
        status->observation_valid      = runtime->observation.valid;
        status->peer_node_id           = peer->peer_node_id;
        status->plan                   = peer->plan;
        status->plan_sync.active       = runtime->plan_sync.state == LINKG_SWITCH_PLAN_SYNC_WAIT_ACK || runtime->plan_sync.state == LINKG_SWITCH_PLAN_SYNC_RETRY_WAIT;
        status->plan_sync.confirmed    = runtime->plan_sync.state == LINKG_SWITCH_PLAN_SYNC_CONFIRMED;
        status->plan_sync.message_id   = runtime->plan_sync.message_id;
        status->plan_sync.last_status  = runtime->plan_sync.last_status;
        status->observation_updated_us = runtime->observation.collected_us;

        _linkg_switch_status_copy_sta_wifi(&status->wifi, &runtime->observation.wifi);
        _linkg_switch_status_copy_sta_cellular(&status->cellular, &runtime->observation.cellular);
        _linkg_switch_status_copy_remote_maintenance(&status->remote_maintenance, &peer->maintenance.remote);

        break;
    }
}

/**
 * @brief 生成单个AP直接STA状态，调用方持有Switch锁。
 */
static void _linkg_switch_status_build_ap_peer_locked(linkg_switch_ap_peer_status_t *status, const linkg_switch_peer_runtime_t *peer)
{
    const linkg_switch_ap_peer_runtime_t *runtime;

    memset(status, 0, sizeof(*status));

    runtime = &peer->role.ap;

    status->peer_node_id            = peer->peer_node_id;
    status->plan                    = peer->plan;
    status->wifi_path_available     = runtime->wifi_path_available;
    status->cellular_path_available = runtime->cellular_path_available;
    status->path_updated_us         = runtime->path_updated_us;

    _linkg_switch_status_copy_loss(&status->wifi_uplink_loss, &runtime->wifi_uplink_loss);
    _linkg_switch_status_copy_remote_maintenance(&status->remote_maintenance, &peer->maintenance.remote);
}

/**
 * @brief 生成当前AP角色运行状态，调用方持有Switch锁。
 */
static void _linkg_switch_status_build_ap_locked(linkg_switch_ap_status_t *status)
{
    const linkg_switch_peer_runtime_t *peer;
    uint32_t                           index;
    uint32_t                           peer_count;

    memset(status, 0, sizeof(*status));

    _linkg_switch_status_copy_local_maintenance(&status->local_maintenance, &g_switch.local_maintenance);

    peer_count = 0U;

    for (index = 0U; index < LINKG_SWITCH_PEER_MAX; index++)
    {
        peer = &g_switch.peers[index];

        if (!peer->used)
        {
            continue;
        }

        if (peer_count >= LINKG_RESOURCE_NETWORK_STA_MAX)
        {
            break;
        }

        _linkg_switch_status_build_ap_peer_locked(&status->peers[peer_count], peer);

        peer_count++;
    }

    status->peer_count = peer_count;
}

/****************************** 状态查询 ******************************/

/**
 * @brief 获取当前Switch模块只读运行状态快照。
 *
 * 本接口只复制Switch已经缓存的运行状态，不主动访问Wi-Fi、Cellular、
 * Path Probe、Node或Link模块，也不会触发新的质量采样。
 */
int linkg_switch_get_status(linkg_switch_status_t *status)
{
    uint64_t now_us;
    int      ret;

    if (status == NULL)
    {
        return -EINVAL;
    }

    memset(status, 0, sizeof(*status));

    pthread_mutex_lock(&g_switch.lock);

    if (!g_switch.initialized)
    {
        pthread_mutex_unlock(&g_switch.lock);
        return -ENODEV;
    }

    status->role = g_switch.role;
    status->local_node_id = g_switch.local_node_id;
    for (uint32_t index = 0U; index < LINKG_SWITCH_PEER_MAX; index++)
    {
        const linkg_switch_peer_runtime_t *peer = &g_switch.peers[index];

        if (!peer->used)
        {
            continue;
        }
        linkg_switch_member_status_t *member = &status->members[status->member_count++];
        linkg_switch_member_status_copy_locked(member, &peer->member, g_switch.role, linkg_time_monotonic_us());
        member->node_id = peer->peer_node_id;
        member->plan = peer->plan;
    }

    if (g_switch.role == LINKG_DEVICE_ROLE_STA)
    {
        _linkg_switch_status_build_sta_locked(&status->data.sta);
        ret = 0;
    }
    else if (g_switch.role == LINKG_DEVICE_ROLE_AP)
    {
        _linkg_switch_status_build_ap_locked(&status->data.ap);
        ret = 0;
    }
    else
    {
        ret = -EINVAL;
    }

    pthread_mutex_unlock(&g_switch.lock);

    if (ret != 0)
    {
        memset(status, 0, sizeof(*status));
        return ret;
    }

    now_us = linkg_time_monotonic_us();

    status->collected_us = now_us;

    return 0;
}
