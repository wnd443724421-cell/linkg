/**
 * @file web_address.c
 * @brief LinkG Web节点地址查询实现
 * @author Dawn
 * @version 1.0.0
 * @date 2026-12-05
 */

#include "web_address.h"

#include <errno.h>

#include "linkg_discovery.h"

/****************************** 状态查询 ******************************/

/**
 * @brief 读取同一个开放Discovery会话内的直接Peer信息。
 */
int _linkg_web_get_online_peer(uint8_t node_id, linkg_node_peer_snapshot_t *peer)
{
    linkg_discovery_session_snapshot_t before;
    linkg_discovery_session_snapshot_t after;
    int                                ret;

    ret = linkg_discovery_get_session_snapshot(node_id, &before);
    if (ret != 0)
    {
        return ret;
    }

    ret = linkg_node_get_peer_snapshot(node_id, peer);
    if (ret != 0)
    {
        return ret;
    }

    ret = linkg_discovery_get_session_snapshot(node_id, &after);
    if (ret != 0)
    {
        return ret;
    }

    if (before.local_session_id != after.local_session_id || before.peer_session_id != after.peer_session_id)
    {
        return -EAGAIN;
    }

    return 0;
}

/**
 * @brief 按直接Peer或当前AP拓扑中的主机编号解析远端组网地址。
 */
int _linkg_web_get_peer_virtual_address(const linkg_network_config_t *network, uint8_t node_id, struct in_addr *address)
{
    const linkg_node_info_t            *local;
    linkg_node_peer_snapshot_t          peer;
    linkg_discovery_topology_snapshot_t topology;
    uint32_t                            index;
    int                                 ret;

    if (network == NULL || address == NULL || node_id < LINKG_RESOURCE_NODE_ID_MIN || node_id > LINKG_RESOURCE_NODE_ID_MAX || node_id == network->node_id)
    {
        return -EINVAL;
    }

    local = linkg_node_get_local();
    if (local == NULL)
    {
        return -ENODEV;
    }

    ret = _linkg_web_get_online_peer(node_id, &peer);
    if (ret == 0)
    {
        return linkg_network_config_get_node_address(network, peer.info.node_id, peer.info.host_id, address);
    }

    if (ret != -ENOENT || local->role != LINKG_DEVICE_ROLE_STA)
    {
        return ret;
    }

    ret = linkg_discovery_get_topology_snapshot(&topology);
    if (ret != 0)
    {
        return ret;
    }

    for (index = 0U; index < topology.node_count; index++)
    {
        if (topology.nodes[index].node_id == node_id)
        {
            return linkg_network_config_get_node_address(network, node_id, topology.nodes[index].host_id, address);
        }
    }

    return -ENOENT;
}
