/**
 * @file switch_member_status.c
 * @brief LinkG成员展示统计、双向回报及缓存生命周期
 */

#include "switch_member_status.h"

#include <errno.h>
#include <limits.h>
#include <string.h>

#include "linkg_cellular.h"
#include "linkg_cellular_link.h"
#include "linkg_config.h"
#include "linkg_discovery.h"
#include "linkg_link_manager.h"
#include "linkg_node.h"
#include "linkg_path.h"
#include "linkg_path_probe.h"
#include "linkg_time.h"
#include "linkg_wifi.h"
#include "linkg_wifi_link.h"

#include "switch_internal.h"
#include "switch_tx.h"

/****************************** 只读采集 ******************************/

typedef struct
{
    uint32_t           link_id;     // 当前Link运行实例
    bool               available;   // 当前Peer Path存在且Link运行
    bool               stats_valid; // Path累计统计读取成功
    bool               rx_valid;    // 接收端累计统计读取成功
    uint64_t           received;    // 当前累计成功接收帧数
    uint64_t           lost;        // 当前累计确认丢失帧数
    linkg_path_stats_t stats;       // 当前Path累计收发统计
} linkg_switch_member_raw_t;

/**
 * @brief 只读取已有Path和RX累计计数，不触发驱动采样或新的Probe。
 */
static void _linkg_switch_member_collect(uint8_t node_id, uint32_t index, linkg_switch_member_raw_t *raw)
{
    linkg_path_endpoint_t endpoint;
    linkg_path_t         *path = NULL;
    linkg_link_t         *link;

    memset(raw, 0, sizeof(*raw));
    raw->link_id = linkg_link_manager_get_id(index == 0U ? LINKG_LINK_ACCESS_WIFI : LINKG_LINK_ACCESS_CELLULAR);
    if (raw->link_id == LINKG_LINK_ID_INVALID)
    {
        return;
    }
    if (linkg_link_manager_acquire(raw->link_id, &link) != 0)
    {
        return;
    }

    if (linkg_node_acquire_path(node_id, raw->link_id, &path, &endpoint) != 0)
    {
        linkg_link_manager_release(link);
        return;
    }
    raw->available = true;
    raw->stats_valid = linkg_path_get_stats(path, &raw->stats) == 0;
    linkg_path_release(path);
    if (index == 0U)
    {
        linkg_wifi_rx_stats_t rx;

        if (linkg_wifi_link_get_rx_stats(link, node_id, &rx) == 0)
        {
            raw->rx_valid = true;
            raw->received = rx.received_packets;
            raw->lost = rx.confirmed_lost_packets;
        }
    }
    else
    {
        linkg_cellular_rx_stats_t rx;

        if (linkg_cellular_link_get_rx_stats(link, node_id, &rx) == 0)
        {
            raw->rx_valid = true;
            raw->received = rx.received_packets;
            raw->lost = rx.confirmed_lost_packets;
        }
    }

    linkg_link_manager_release(link);
}

/****************************** 独立差分 ******************************/

/**
 * @brief 安全缩放计数，避免64位中间乘法溢出。
 */
static uint64_t _linkg_switch_member_scale(uint64_t value, uint64_t scale, uint64_t divisor)
{
    long double result;

    if (divisor == 0U)
    {
        return 0U;
    }
    result = (long double)value * (long double)scale / (long double)divisor;
    return result >= (long double)UINT64_MAX ? UINT64_MAX : (uint64_t)result;
}

static bool _linkg_switch_member_fresh(uint64_t now_us, uint64_t updated_us)
{
    return updated_us != 0U && updated_us <= now_us && now_us - updated_us <= LINKG_SWITCH_MEMBER_MAX_AGE_US;
}

/**
 * @brief 接收端累计计数差分，仅推进展示基线，不接触Policy采样器。
 */
static void _linkg_switch_member_loss(linkg_switch_member_rx_base_t *base, const linkg_switch_wire_member_rx_t *sample, uint64_t now_us, linkg_switch_member_loss_t *loss)
{
    uint64_t received;
    uint64_t lost;
    bool     ready;

    memset(loss, 0, sizeof(*loss));
    loss->updated_us = now_us;
    if (sample->flags == 0U || sample->sample_age_ms > LINKG_SWITCH_MEMBER_MAX_AGE_US / 1000U)
    {
        base->initialized = false;
        loss->state = LINKG_SWITCH_MEMBER_LOSS_UNAVAILABLE;
        return;
    }
    ready = base->initialized && base->previous.counter_epoch == sample->counter_epoch && _linkg_switch_member_fresh(now_us, base->updated_us);
    ready = ready && sample->received_packets >= base->previous.received_packets && sample->lost_packets >= base->previous.lost_packets;
    if (ready)
    {
        received = sample->received_packets - base->previous.received_packets;
        lost = sample->lost_packets - base->previous.lost_packets;
        if (received == 0U && lost == 0U)
        {
            loss->state = LINKG_SWITCH_MEMBER_LOSS_IDLE;
        }
        else
        {
            long double total = (long double)received + (long double)lost;

            loss->state = LINKG_SWITCH_MEMBER_LOSS_SAMPLED;
            loss->loss_permille = (uint32_t)((long double)lost * 1000.0L / total);
        }
    }
    base->previous = *sample;
    base->updated_us = now_us;
    base->initialized = true;
}

static uint32_t _linkg_switch_member_epoch_locked(void)
{
    uint32_t epoch = ++g_switch.next_member_epoch;

    return epoch != 0U ? epoch : ++g_switch.next_member_epoch;
}

/**
 * @brief 更新单条本机Path展示统计，并生成同一实例的接收计数回报。
 */
static void _linkg_switch_member_local_locked(linkg_switch_member_path_runtime_t *state, const linkg_switch_member_raw_t *raw, bool enabled, uint64_t now_us, linkg_switch_wire_member_rx_t *wire)
{
    linkg_switch_member_link_t *view = &state->view;
    bool                       same_instance;

    memset(wire, 0, sizeof(*wire));
    wire->sample_age_ms = UINT32_MAX;
    same_instance = state->link_id == raw->link_id && state->raw_valid && raw->rx_valid;
    same_instance = same_instance && raw->received >= state->received && raw->lost >= state->lost;
    if (!same_instance || state->counter_epoch == 0U)
    {
        state->counter_epoch = _linkg_switch_member_epoch_locked();
        state->local_base.initialized = false;
    }
    view->enabled = enabled;
    view->observed = true;
    view->available = enabled && raw->available;
    view->traffic_valid = raw->stats_valid && state->traffic_valid && state->link_id == raw->link_id;
    view->traffic_valid = view->traffic_valid && _linkg_switch_member_fresh(now_us, state->updated_us) && now_us > state->updated_us;
    view->traffic_valid = view->traffic_valid && raw->stats.tx_bytes >= state->tx_bytes && raw->stats.rx_bytes >= state->rx_bytes && view->available;
    if (view->traffic_valid)
    {
        view->tx_bps = _linkg_switch_member_scale(raw->stats.tx_bytes - state->tx_bytes, 8000000ULL, now_us - state->updated_us);
        view->rx_bps = _linkg_switch_member_scale(raw->stats.rx_bytes - state->rx_bytes, 8000000ULL, now_us - state->updated_us);
    }
    else
    {
        view->tx_bps = 0U;
        view->rx_bps = 0U;
    }
    state->link_id = raw->link_id;
    state->received = raw->received;
    state->lost = raw->lost;
    state->raw_valid = raw->rx_valid && view->available;
    state->traffic_valid = raw->stats_valid && view->available;
    state->tx_bytes = raw->stats.tx_bytes;
    state->rx_bytes = raw->stats.rx_bytes;
    state->updated_us = now_us;
    view->updated_us = now_us;
    if (state->raw_valid)
    {
        wire->flags = LINKG_SWITCH_WIRE_MEMBER_VALID;
        wire->counter_epoch = state->counter_epoch;
        wire->sample_age_ms = 0U;
        wire->received_packets = raw->received;
        wire->lost_packets = raw->lost;
    }
    _linkg_switch_member_loss(&state->local_base, wire, now_us, &state->local_loss);
}

/****************************** 成员与Path生命周期 ******************************/

/**
 * @brief Discovery已改变Path时丢弃展示基线，迟到采样由revision拒绝。
 */
void linkg_switch_status_reset_peer(uint8_t peer_node_id)
{
    linkg_switch_peer_runtime_t *peer;
    uint32_t                    revision;

    pthread_mutex_lock(&g_switch.lock);
    peer = linkg_switch_find_peer_locked(peer_node_id);
    if (peer != NULL)
    {
        revision = peer->member.revision + 1U;
        memset(&peer->member, 0, sizeof(peer->member));
        peer->member.revision = revision;
        g_switch.next_member_us = 0U;
    }
    pthread_mutex_unlock(&g_switch.lock);
}

/****************************** 接收与只读快照 ******************************/

/**
 * @brief 双方Discovery会话均匹配时才接收展示状态，禁止旧会话复活数据。
 */
int linkg_switch_member_status_receive(uint8_t peer_node_id, uint32_t message_id, const linkg_switch_wire_member_status_t *report)
{
    linkg_discovery_session_snapshot_t sessions;
    linkg_switch_peer_runtime_t       *peer;
    linkg_switch_member_runtime_t     *member;
    uint32_t                          generation;
    uint32_t                          revision;
    uint32_t                          delta;
    uint64_t                          now_us;

    if (report == NULL || message_id == 0U)
    {
        return -EINVAL;
    }
    pthread_mutex_lock(&g_switch.lock);
    peer = linkg_switch_find_peer_locked(peer_node_id);
    if (!g_switch.running || peer == NULL)
    {
        pthread_mutex_unlock(&g_switch.lock);
        return -ENOENT;
    }
    generation = peer->generation;
    revision = peer->member.revision;
    pthread_mutex_unlock(&g_switch.lock);
    if (linkg_discovery_get_session_snapshot(peer_node_id, &sessions) != 0 || report->sender_session_id != sessions.peer_session_id || report->receiver_session_id != sessions.local_session_id)
    {
        return -ESTALE;
    }
    now_us = linkg_time_monotonic_us();
    pthread_mutex_lock(&g_switch.lock);
    peer = linkg_switch_find_peer_generation_locked(peer_node_id, generation);
    if (peer == NULL || peer->member.revision != revision || !g_switch.running)
    {
        pthread_mutex_unlock(&g_switch.lock);
        return -ESTALE;
    }
    member = &peer->member;
    if (member->local_session != sessions.local_session_id || member->remote_session != sessions.peer_session_id)
    {
        member->remote_id = 0U;
        member->remote_us = 0U;
        for (uint32_t index = 0U; index < 2U; index++)
        {
            member->paths[index].remote_base.initialized = false;
        }
    }
    delta = message_id - member->remote_id;
    if (member->remote_id != 0U && (delta == 0U || delta >= 0x80000000U))
    {
        pthread_mutex_unlock(&g_switch.lock);
        return 0;
    }
    member->local_session = sessions.local_session_id;
    member->remote_session = sessions.peer_session_id;
    member->remote_id = message_id;
    member->remote_us = now_us;
    member->signal_flags = report->signal_flags;
    member->rsrp_dbm = report->rsrp_dbm;
    member->signal_age_ms = report->signal_age_ms;
    for (uint32_t index = 0U; index < 2U; index++)
    {
        member->paths[index].remote_age_ms = report->rx[index].sample_age_ms;
        _linkg_switch_member_loss(&member->paths[index].remote_base, &report->rx[index], now_us, &member->paths[index].remote_loss);
    }
    pthread_mutex_unlock(&g_switch.lock);
    return 0;
}

/**
 * @brief 按当前角色映射上下行，失效规则在查询时也生效。
 */
void linkg_switch_member_status_copy_locked(linkg_switch_member_status_t *out, const linkg_switch_member_runtime_t *runtime, linkg_device_role_t role, uint64_t now_us)
{
    bool remote_fresh = _linkg_switch_member_fresh(now_us, runtime->remote_us);

    memset(out, 0, sizeof(*out));
    for (uint32_t index = 0U; index < 2U; index++)
    {
        const linkg_switch_member_path_runtime_t *path = &runtime->paths[index];
        linkg_switch_member_link_t               *view = &out->links[index];
        linkg_switch_member_loss_t                remote = path->remote_loss;

        *view = path->view;
        if (!remote_fresh || path->remote_age_ms > LINKG_SWITCH_MEMBER_MAX_AGE_US / 1000U || (remote_fresh && path->remote_age_ms + (now_us - runtime->remote_us) / 1000ULL > LINKG_SWITCH_MEMBER_MAX_AGE_US / 1000U))
        {
            remote.state = runtime->remote_us == 0U ? LINKG_SWITCH_MEMBER_LOSS_PENDING : LINKG_SWITCH_MEMBER_LOSS_STALE;
        }
        view->uplink_loss = role == LINKG_DEVICE_ROLE_AP ? path->local_loss : remote;
        view->downlink_loss = role == LINKG_DEVICE_ROLE_AP ? remote : path->local_loss;
        if (!_linkg_switch_member_fresh(now_us, view->updated_us))
        {
            view->traffic_valid = false;
            view->signal_valid = false;
            view->observed = false;
            if (role == LINKG_DEVICE_ROLE_AP)
            {
                view->uplink_loss.state = LINKG_SWITCH_MEMBER_LOSS_STALE;
            }
            else
            {
                view->downlink_loss.state = LINKG_SWITCH_MEMBER_LOSS_STALE;
            }
        }
        else if (index == 0U)
        {
            view->signal_age_ms += (now_us - view->updated_us) / 1000ULL;
            view->signal_valid = view->signal_valid && view->signal_age_ms <= 2400ULL;
        }
        if (!view->available)
        {
            view->uplink_loss.state = LINKG_SWITCH_MEMBER_LOSS_UNAVAILABLE;
            view->downlink_loss.state = LINKG_SWITCH_MEMBER_LOSS_UNAVAILABLE;
        }
        for (uint32_t traffic_class = 0U; traffic_class < LINKG_TRANSPORT_CLASS_COUNT; traffic_class++)
        {
            view->probe[traffic_class].valid = view->available && view->probe[traffic_class].valid && _linkg_switch_member_fresh(now_us, view->probe[traffic_class].updated_us);
        }
    }
    out->links[1].signal_valid = remote_fresh && runtime->signal_flags != 0U;
    if (remote_fresh)
    {
        out->links[1].signal_age_ms = runtime->signal_age_ms + (now_us - runtime->remote_us) / 1000ULL;
        out->links[1].signal_valid = out->links[1].signal_valid && out->links[1].signal_age_ms <= LINKG_SWITCH_MEMBER_SIGNAL_MS;
    }
    out->links[1].signal_dbm = runtime->rsrp_dbm;
}

/****************************** Worker周期处理 ******************************/

static void _linkg_switch_member_probes(linkg_switch_member_link_t *view, const linkg_path_probe_path_snapshot_t *path)
{
    for (uint32_t index = 0U; index < LINKG_TRANSPORT_CLASS_COUNT; index++)
    {
        view->probe[index].valid = path->active && path->classes[index].valid;
        view->probe[index].reachable = path->classes[index].reachable;
        view->probe[index].rtt_us = path->classes[index].rtt_us;
        view->probe[index].updated_us = path->classes[index].updated_us;
    }
}

/**
 * @brief 匹配AP授权MAC或STA当前关联AP；不按节点数组下标串用RSSI。
 */
static const linkg_wifi_peer_status_t *_linkg_switch_member_radio(uint8_t node_id, linkg_device_role_t role, const linkg_wifi_status_snapshot_t *wifi)
{
    uint8_t mac[LINKG_NETWORK_MAC_ADDRESS_LENGTH];
    bool    require_mac;

    if (role == LINKG_DEVICE_ROLE_STA)
    {
        return &wifi->role.sta.peer;
    }
    if (linkg_discovery_wifi_rx_get_authorized_mac(node_id, mac, &require_mac) != 0 || !require_mac)
    {
        return NULL;
    }
    for (uint32_t index = 0U; index < wifi->role.ap.peer_count && index < LINKG_WIFI_AP_PEER_MAX; index++)
    {
        if (memcmp(wifi->role.ap.peers[index].mac, mac, sizeof(mac)) == 0)
        {
            return &wifi->role.ap.peers[index];
        }
    }
    return NULL;
}

/**
 * @brief 执行一轮展示采集；所有跨模块读取和发送均在Switch锁外。
 */
int linkg_switch_member_status_process(uint64_t now_us)
{
    linkg_cellular_status_snapshot_t cellular;
    linkg_wifi_status_snapshot_t     wifi;
    linkg_links_config_t             links;
    linkg_paths_config_t             paths;
    uint8_t                          node_ids[LINKG_SWITCH_PEER_MAX];
    uint32_t                         generations[LINKG_SWITCH_PEER_MAX];
    uint32_t                         count = 0U;
    linkg_device_role_t              role;
    bool                             wifi_valid;
    bool                             cellular_valid;
    bool                             cellular_ready = false;

    pthread_mutex_lock(&g_switch.lock);
    if (!g_switch.running || (g_switch.next_member_us != 0U && now_us < g_switch.next_member_us))
    {
        pthread_mutex_unlock(&g_switch.lock);
        return 0;
    }
    g_switch.next_member_us = now_us + LINKG_SWITCH_MEMBER_INTERVAL_US;
    role = g_switch.role;
    for (uint32_t index = 0U; index < LINKG_SWITCH_PEER_MAX; index++)
    {
        if (g_switch.peers[index].used)
        {
            node_ids[count] = g_switch.peers[index].peer_node_id;
            generations[count++] = g_switch.peers[index].generation;
        }
    }
    pthread_mutex_unlock(&g_switch.lock);
    memset(&links, 0, sizeof(links));
    memset(&paths, 0, sizeof(paths));
    if (linkg_config_get_links(&links) != 0 || linkg_config_get_paths(&paths) != 0)
    {
        return -EAGAIN;
    }
    wifi_valid = linkg_wifi_get_status(&wifi) == 0;
    cellular_valid = linkg_cellular_get_status(&cellular) == 0;
    (void)linkg_cellular_get_internet_available(LINKG_CELLULAR_AVAILABLE_DATA, &cellular_ready);
    for (uint32_t index = 0U; index < count; index++)
    {
        linkg_discovery_session_snapshot_t sessions;
        linkg_switch_member_raw_t         raw[2];
        linkg_path_probe_peer_snapshot_t   probes;
        linkg_switch_wire_member_status_t report;
        linkg_switch_peer_runtime_t       *peer;
        const linkg_wifi_peer_status_t    *radio = NULL;
        linkg_packet_pool_t               *pool;
        uint32_t                          revision;
        uint32_t                          message_id;
        uint64_t                          elapsed_ms;
        bool                              probes_valid;

        pthread_mutex_lock(&g_switch.lock);
        peer = linkg_switch_find_peer_generation_locked(node_ids[index], generations[index]);
        revision = peer != NULL ? peer->member.revision : 0U;
        pthread_mutex_unlock(&g_switch.lock);
        if (peer == NULL || linkg_discovery_get_session_snapshot(node_ids[index], &sessions) != 0)
        {
            continue;
        }
        _linkg_switch_member_collect(node_ids[index], 0U, &raw[0]);
        _linkg_switch_member_collect(node_ids[index], 1U, &raw[1]);
        raw[1].available = raw[1].available && cellular_ready;
        probes_valid = linkg_path_probe_get_peer_snapshot(node_ids[index], &probes) == 0;
        if (wifi_valid)
        {
            radio = _linkg_switch_member_radio(node_ids[index], role, &wifi);
        }
        elapsed_ms = linkg_time_elapsed_ms();
        now_us = linkg_time_monotonic_us();
        memset(&report, 0, sizeof(report));
        report.sender_session_id = sessions.local_session_id;
        report.receiver_session_id = sessions.peer_session_id;
        report.signal_age_ms = UINT32_MAX;
        if (cellular_valid && links.cellular.enabled && cellular.network.serving_cell.rsrp_valid && cellular.network.serving_cell.updated_ms <= elapsed_ms)
        {
            uint64_t age = elapsed_ms - cellular.network.serving_cell.updated_ms;

            if (age <= LINKG_SWITCH_MEMBER_SIGNAL_MS && cellular.network.serving_cell.rsrp_dbm >= -200 && cellular.network.serving_cell.rsrp_dbm <= 0)
            {
                report.signal_flags = LINKG_SWITCH_WIRE_MEMBER_VALID;
                report.rsrp_dbm = cellular.network.serving_cell.rsrp_dbm;
                report.signal_age_ms = (uint32_t)age;
            }
        }
        pthread_mutex_lock(&g_switch.lock);
        peer = linkg_switch_find_peer_generation_locked(node_ids[index], generations[index]);
        if (peer == NULL || peer->member.revision != revision || !g_switch.running)
        {
            pthread_mutex_unlock(&g_switch.lock);
            continue;
        }
        for (uint32_t access = 0U; access < 2U; access++)
        {
            linkg_switch_member_path_runtime_t *path = &peer->member.paths[access];
            bool enabled = access == 0U ? links.wifi.enabled && paths.wifi.enabled : links.cellular.enabled && paths.cellular.enabled;

            _linkg_switch_member_local_locked(path, &raw[access], enabled, now_us, &report.rx[access]);
            memset(path->view.probe, 0, sizeof(path->view.probe));
            if (probes_valid)
            {
                _linkg_switch_member_probes(&path->view, access == 0U ? &probes.wifi : &probes.cellular);
            }
        }
        peer->member.paths[0].view.signal_valid = radio != NULL && radio->valid && radio->statistics_valid && radio->state == LINKG_WIFI_PEER_STATE_CONNECTED;
        if (peer->member.paths[0].view.signal_valid)
        {
            uint64_t age = radio->statistics_updated_ms <= elapsed_ms ? elapsed_ms - radio->statistics_updated_ms : UINT64_MAX;

            peer->member.paths[0].view.signal_valid = age <= 2400ULL;
            peer->member.paths[0].view.signal_age_ms = age;
            peer->member.paths[0].view.signal_dbm = radio->rssi_dbm;
        }
        message_id = ++g_switch.next_member_message_id;
        if (message_id == 0U)
        {
            message_id = ++g_switch.next_member_message_id;
        }
        pool = g_switch.packet_pool;
        pthread_mutex_unlock(&g_switch.lock);
        if (linkg_switch_peer_generation_current(node_ids[index], generations[index]))
        {
            (void)linkg_switch_tx_send_member_status(pool, node_ids[index], message_id, &report);
        }
    }
    return 0;
}
